# 第23章：Warp缺页恢复与重试实现

配套程序：U22；运行时使用 `UNIT=22`。

[U21](22-managed-gpu-fault.md) 已固定第一条 Managed GPU fault 的地址、权限、原因与代际；U22 把它交给可恢复的 Warp 执行。设备在 64 KiB Managed-invalid leaf 上遇到 R/W fault 时保存 CTA/Warp 的 PC、寄存器、scoreboard、shared、barrier 和轮转游标，其他 RUNNABLE Warp 仍可前进。全部 Warp 等待时，worker 发布带 token 的 mailbox；匹配的 RESUME 重试原指令，ABORT 或普通 invalid/permission/NX 则终结命令。

## 私有 ABI 与状态机

`TU_REG_VM_WAIT_*` 是本项目 BAR0 fault 等待寄存器。mailbox 绑定 reset generation、dispatch seqno、Context、fault VA、64 KiB page、访问类型和一次性 token；完整匹配才允许 fault-owned invalidate/RESUME。Reset 增代并唤醒睡眠 Worker，旧 token 无法命中新一代。U22 fixture 预先在 VRAM 放置数值，验证原 Warp 状态恢复和重试；[U23](24-managed-ownership-transfer.md) 再执行 H2D 迁移。

> **示意片段**：标出 Warp fault 寄存器原因字段与 resume 路径的连接。

```c
#define TU_REG_VM_FAULT_REASON            0xF012C
#define TU_REG_VM_TLB_HITS                0xF0130
#define TU_REG_VM_TLB_MISSES              0xF0134
#if TU_UNIT >= 36 || TU_STAGE >= 19
/* One reset/dispatch-scoped replay mailbox; writes require its token. */
#define TU_REG_VM_WAIT_STATE               0xF0140
#define TU_REG_VM_WAIT_TOKEN               0xF0144
#define TU_REG_VM_WAIT_SEQ_LO              0xF0148
#define TU_REG_VM_WAIT_SEQ_HI              0xF014C
#define TU_REG_VM_WAIT_GENERATION          0xF0150
#define TU_REG_VM_WAIT_CONTEXT             0xF0154
#define TU_REG_VM_WAIT_VA                  0xF0158
#define TU_REG_VM_WAIT_PAGE                0xF015C
#define TU_REG_VM_WAIT_ACCESS              0xF0160
#define TU_REG_VM_WAIT_RESUME              0xF0164
#define TU_REG_VM_WAIT_ABORT               0xF0168
#define TU_REG_VM_WAIT_INVALIDATE          0xF016C
#define TU_REG_VM_WAIT_DMA_GUEST_LO         0xF0170
#define TU_REG_VM_WAIT_DMA_GUEST_HI         0xF0174
#define TU_REG_VM_WAIT_DMA_OFFSET_LO        0xF0178
#define TU_REG_VM_WAIT_DMA_OFFSET_HI        0xF017C
#define TU_REG_VM_WAIT_DMA_BYTES            0xF0180
#define TU_REG_VM_WAIT_DMA_EXEC             0xF0184
#define TU_REG_VM_WAIT_DMA_STATUS           0xF0188
#define TU_VM_WAITING                      1U
#define TU_VM_WAIT_DMA_OK                  1U
#define TU_VM_WAIT_DMA_FAILED              2U
#endif
```

状态可读作 `RUNNABLE → WAITING_FAULT → RUNNABLE`；ABORT/Reset/致命故障走终止边，绝不进入成功完成。WAITING 不退休 fence 或全局完成前缀，也不释放 VM 执行引用。mailbox 读取采取 token 前后双读，避免 KMD 接受跨事件撕裂的多字记录。

## SIMT栈帧保留

以下是当前 `reference/device/tu_simt.c` 的真实实现。函数本身在 worker 线程栈上保持到等待结束，不会在 WAITING 时返回上层并重建 CTA。先给出 Warp 状态与 Managed fault 的停泊条件，再连续列出完整 `tu_simt_execute`；中间分段仅为阅读，代码顺序未改。

```c
#include "qemu/osdep.h"
#if TU_STAGE >= 9
#include "qemu/atomic.h"
#endif
#include "tu_simt.h"
#if TU_STAGE >= 6
#include "tu_cta.h"
#include "tu_device_abi.h"
#endif
#if TU_STAGE >= 7
#include "tu_scoreboard.h"
#endif
#if TU_STAGE >= 8
#include "tu_fp.h"
#endif

#define TU_LANES 32U
#define TU_REGS 32U
#define TU_MAX_INSTRUCTIONS 128U
#define TU_MAX_ISSUES_U05 4096U
#define TU_CSR_MHARTID 0xf14U
#define TU_WARPS (TU_STAGE >= 6 ? 4U : 1U)

typedef struct TuWarp {
    uint32_t regs[TU_LANES][TU_REGS];
#if TU_STAGE >= 8
    uint32_t fp_regs[TU_LANES][TU_REGS];
#endif
    uint32_t pc[TU_LANES];
    uint32_t live_mask;
#if TU_HAS_UNIT_22
    bool waiting_fault;
    TuVmFault parked_fault;
#endif
#if TU_STAGE >= 7
    TuPendingLoad pending;
#endif
} TuWarp;

#if TU_HAS_UNIT_22
static bool tu_warp_park_fault(TuVmRun *vm, TuWarp *warp)
{
    if (!vm || !vm->fault || !vm->fault->valid ||
        vm->fault->reason != TU_VM_REASON_MANAGED ||
        (vm->fault->access != TU_VM_ACCESS_R &&
         vm->fault->access != TU_VM_ACCESS_W) || !vm->wait_fault)
        return false;
    warp->parked_fault = *vm->fault;
    warp->waiting_fault = true;
    *vm->fault = (TuVmFault){0};
    return true;
}
#endif

#if TU_HAS_LOCKED_VRAM
#define TU_MEMORY_ARG , memory
#else
#define TU_MEMORY_ARG
#endif
```

`tu_warp_park_fault` 只接受 Walker 判出的 Managed R/W fault。它标记当前 Warp，而不将命令置为 terminal fault；其他 Warp 的 ready PC 仍由既有 RR/scoreboard 选择。以下第一段建立 CTA 私有 shared/barrier、每 Warp 寄存器和预算。

> **示意片段**：说明 fault 时保留同一 CTA 的 Warp PC、掩码和 scoreboard 状态，供 resume 重试。

```c
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats
#if TU_STAGE >= 9
                     , uint32_t cta_id, const uint32_t *work_generation,
                     uint32_t expected_generation, bool *cancelled_inside
#endif
#if TU_STAGE >= 14
                     , TuVmRun *vm
#endif
                     )
{
    TuWarp warps[TU_WARPS] = {0};
#if TU_STAGE >= 6
    TuCta cta;
#endif
    bool split_seen[TU_WARPS] = {false};
    uint32_t budget = TU_STAGE >= 5 ? TU_MAX_ISSUES_U05 : TU_MAX_INSTRUCTIONS;
    uint32_t warp_count, next_warp = 0;
#if TU_STAGE >= 17
    TuMemory *memory = vm ? vm->memory : NULL;
#endif

#if TU_STAGE >= 9
    if (!work_generation || !cancelled_inside)
        return false;
    *cancelled_inside = false;
#endif

```

入口先建立每个 Warp 的局部状态，并在支持 Reset 取消的阶段检查工作代际参数。`cancelled_inside` 从 false 开始，只有真正进入执行循环后观察到撤代才会改写。下一段继续核对描述符版本、VM 身份与派发几何，任何无效输入都在占用 CTA 资源前返回失败。

```c
    if (!vram || !command || !stats ||
        command->version != GPGPU_CMD_VERSION ||
        command->opcode != GPGPU_CMD_DISPATCH ||
#if TU_STAGE >= 14
        !vm || !vm->snapshot ||
        (command->flags && !(command->flags & GPGPU_CMD_FLAG_VM)) ||
        (command->flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
        (!!(command->flags & GPGPU_CMD_FLAG_VM) !=
         vm->snapshot->translated) ||
        (vm->snapshot->translated &&
         (command->flags & 0xffU) != vm->snapshot->context) ||
#else
        command->flags ||
#endif
#if TU_STAGE >= 9
        command->grid_dim[0] < 1U || command->grid_dim[0] > 16U ||
        cta_id >= command->grid_dim[0] ||
#else
        command->grid_dim[0] != 1U ||
#endif
        command->grid_dim[1] != 1U ||
        command->grid_dim[2] != 1U ||
        command->block_dim[1] != 1U || command->block_dim[2] != 1U ||
        command->kernel_addr > UINT32_MAX ||
        command->kernel_args > UINT32_MAX ||
        (command->kernel_addr & 3U) || (command->kernel_args & 3U))
        return false;
#if TU_STAGE >= 6
    if (command->block_dim[0] < TU_LANES ||
        command->block_dim[0] > TU_LANES * TU_WARPS ||
        (command->block_dim[0] % TU_LANES) ||
        command->shared_mem_size > TU_CTA_SHARED_BYTES)
        return false;
    warp_count = command->block_dim[0] / TU_LANES;
    tu_cta_init(&cta, command->shared_mem_size, warp_count);
#else
    if (command->block_dim[0] != TU_LANES || command->shared_mem_size)
        return false;
    warp_count = 1;
#endif
    for (uint32_t warp = 0; warp < warp_count; ++warp) {
        warps[warp].live_mask = UINT32_MAX;
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            warps[warp].pc[lane] = (uint32_t)command->kernel_addr;
            warps[warp].regs[lane][10] = (uint32_t)command->kernel_args;
        }
    }

```

几何验证完成后，`tu_cta_init` 为本次 CTA 建立共享状态，每个 Warp 再获得独立的 live mask、初始 PC 与参数寄存器。此时还没有执行任何指令，也没有可发布的成功 Fence。后续循环按预算选择可运行 Warp，并在每轮先检查 Reset 代际与 pending 响应。

> **示意片段**：说明 fault 时保留同一 CTA 的 Warp PC、掩码和 scoreboard 状态，供 resume 重试。

```c
    for (uint32_t step = 0; step < budget; ) {
        uint32_t ins, opcode, rd, rs1, rs2, funct3, funct7, next_pc;
        uint32_t pc = UINT32_MAX, issue_mask = 0;
        uint32_t imm = 0;
        uint32_t selected = warp_count, ready_mask = 0;
        TuWarp *warp;
#if TU_STAGE >= 19
        uint32_t memory_at[TU_LANES] = {0};
        uint32_t memory_value[TU_LANES] = {0};
#endif
#if TU_STAGE >= 9
        /* Reset changes this generation without taking the BQL. A worker
         * only reports a real abort after it entered the issue loop. */
        if (qatomic_read(work_generation) != expected_generation) {
            *cancelled_inside = step != 0U;
            return false;
        }
#endif
#if TU_STAGE >= 7
        bool blocked_dependency[TU_WARPS] = {false};
        uint32_t next_ready_cycle = UINT32_MAX;

        /* Retire every response due at this model cycle before testing GPR
         * readiness. A response to x0 still counts but never changes x0. */
        for (uint32_t peer = 0; peer < warp_count; ++peer) {
            tu_scoreboard_complete(&warps[peer].pending, warps[peer].regs,
                                   stats->model_cycles,
                                   &stats->load_completions);
            if (warps[peer].pending.valid &&
                warps[peer].pending.ready_cycle < next_ready_cycle)
                next_ready_cycle = warps[peer].pending.ready_cycle;
        }
#endif

        for (uint32_t attempt = 0; attempt < warp_count; ++attempt) {
            uint32_t candidate = (next_warp + attempt) % warp_count;
            uint32_t ready = warps[candidate].live_mask;
#if TU_STAGE >= 19
            if (warps[candidate].waiting_fault)
                continue;
#endif
#if TU_STAGE >= 6
            ready &= ~cta.arrived[candidate];
#endif
            if (!ready)
                continue;
#if TU_STAGE >= 7
            uint32_t candidate_pc, candidate_mask;
            TuScoreboardBlock block = TU_SCOREBOARD_READY;

```

调度循环先从当前 Warp 的 live lane 中排除正在等待屏障的 lane；若没有 ready lane，就继续找其他 Warp。对剩余 lane，`TU_SCOREBOARD_READY` 是初始依赖判断，下一段用 `tu_issue_group` 选出同 PC 的一组，再检查取指地址和在途 LW 的寄存器依赖。Managed 缺页若在这组执行时出现，保存的是本组原来的 PC、掩码和 scoreboard 状态，RESUME 后才能重试同一指令。把“没有 ready lane”直接当成功会丢失屏障或 fault 等待者。

> **示意片段**：说明 fault 时保留同一 CTA 的 Warp PC、掩码和 scoreboard 状态，供 resume 重试。

```c
            tu_issue_group(&warps[candidate], ready,
                           &candidate_pc, &candidate_mask);
            uint32_t candidate_physical;
#if TU_STAGE >= 14
            bool candidate_valid = tu_word_address(vm, candidate_pc,
                TU_VM_ACCESS_X, false, &candidate_physical);
#else
            bool candidate_valid = tu_word_in_vram(vram_size, candidate_pc);

            candidate_physical = candidate_pc;
#endif
            if (candidate_valid) {
                uint32_t candidate_ins =
                    tu_read_word(vram, candidate_physical TU_MEMORY_ARG);
                TuInstructionUse use = tu_instruction_use(candidate_ins);

                block = tu_scoreboard_block(&warps[candidate].pending,
                                            candidate_mask, &use);
            }
            if (block == TU_SCOREBOARD_DEPENDENCY) {
                blocked_dependency[candidate] = true;
                ++stats->scoreboard_waits;
            }
            if (block == TU_SCOREBOARD_READY && selected == warp_count) {
                selected = candidate;
                ready_mask = ready;
            }
#else
            {
                selected = candidate;
                ready_mask = ready;
                break;
            }
#endif
        }
        if (selected == warp_count) {
#if TU_STAGE >= 7
            if (next_ready_cycle != UINT32_MAX) {
                stats->model_cycles = next_ready_cycle;
                continue;
            }
#endif
#if TU_STAGE >= 19
            for (uint32_t peer = 0; peer < warp_count; ++peer) {
                TuVmFault parked;

```

`TU_STAGE` 选择 U22 的等待协议后，设备仍先验证 dispatch 几何、Context 与 reset generation。Reset 使旧代 CTA 进入失败终态并唤醒 worker，旧命令不能借新代寄存器状态发布成功 Fence。

```c
                if (!warps[peer].waiting_fault)
                    continue;
                parked = warps[peer].parked_fault;
                if (!vm->wait_fault(vm->wait_opaque, &parked))
                    return false;
                for (uint32_t retry = 0; retry < warp_count; ++retry)
                    if (warps[retry].waiting_fault &&
                        warps[retry].parked_fault.context == parked.context &&
                        (warps[retry].parked_fault.va >> TU_VM_PAGE_SHIFT) ==
                            (parked.va >> TU_VM_PAGE_SHIFT))
                        warps[retry].waiting_fault = false;
                goto issue_done;
            }
#endif
            for (uint32_t peer = 0; peer < warp_count; ++peer) {
                if (warps[peer].live_mask)
                    return false;
            }
#if TU_STAGE >= 6
            if (tu_cta_has_waiters(&cta))
                return false;
#endif
            return true;
        }
        warp = &warps[selected];
        next_warp = (selected + 1U) % warp_count;
#if TU_STAGE >= 7
        for (uint32_t peer = 0; peer < warp_count; ++peer) {
            if (peer != selected && blocked_dependency[peer]) {
                ++stats->other_warp_progress;
                break;
            }
        }
        ++stats->model_cycles;
#endif
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            if ((ready_mask & (1U << lane)) && warp->pc[lane] < pc)
                pc = warp->pc[lane];
        }
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
```

遇到 load/store 前必须先为所有活动 lane 做地址、权限与边界预检，并快照将提交的数据。若任一 lane fault，本条指令没有任何 lane 的新写入，PC、issue 计数和 scoreboard 状态仍可重试；此前已完成的指令不回放。对 shared memory 的 LSU 同样先检查各 lane 的地址。

> **示意片段**：说明 fault 时保留同一 CTA 的 Warp PC、掩码和 scoreboard 状态，供 resume 重试。

```c
            if ((ready_mask & (1U << lane)) && warp->pc[lane] == pc)
                issue_mask |= 1U << lane;
        }
        uint32_t physical_pc;
#if TU_STAGE >= 14
        if (!tu_word_address(vm, pc, TU_VM_ACCESS_X, true, &physical_pc)) {
#if TU_STAGE >= 19
            if (tu_warp_park_fault(vm, warp))
                continue;
#endif
            return false;
        }
#else
        if (!tu_word_in_vram(vram_size, pc))
            return false;
        physical_pc = pc;
#endif
        ++step;
        stats->issues++;
        if (split_seen[selected] && issue_mask == UINT32_MAX)
            stats->full_mask_after_split++;
        ins = tu_read_word(vram, physical_pc TU_MEMORY_ARG);
        opcode = ins & 0x7fU;
        rd = (ins >> 7) & 31U;
        funct3 = (ins >> 12) & 7U;
        rs1 = (ins >> 15) & 31U;
        rs2 = (ins >> 20) & 31U;
        funct7 = ins >> 25;
        next_pc = pc + 4U;

```

`tu_sext` 等整数辅助运算只作用于当前活跃 lane；Managed fault 发生时须先保存 PC、寄存器与 pending LW，再停止 fault Warp。入口的几何和代际检查挡住旧命令，错误路径把原 seqno 留在失败终态。

> **示意片段**：说明 fault 时保留同一 CTA 的 Warp PC、掩码和 scoreboard 状态，供 resume 重试。

```c
        if (ins == 0x00100073U) {
            warp->live_mask &= ~issue_mask;
            continue;
        }
        switch (opcode) {
        case 0x03U: /* LW */
        case 0x23U: /* SW */
            if (funct3 != 2U)
                return false;
            imm = opcode == 0x03U ? tu_sext(ins >> 20, 12U) :
                tu_sext(((ins >> 25) << 5) | ((ins >> 7) & 31U), 12U);
            break;
#if TU_STAGE >= 8
        case 0x07U: /* FLW */
        case 0x27U: /* FSW */
            if (funct3 != 2U)
                return false;
            imm = opcode == 0x07U ? tu_sext(ins >> 20, 12U) :
                tu_sext(((ins >> 25) << 5) | ((ins >> 7) & 31U), 12U);
            break;
        case 0x53U: /* RNE-only FADD/FSUB/FMUL and raw FP/GPR moves. */
            if (funct3 != 0U ||
                (funct7 != 0x00U && funct7 != 0x04U &&
                 funct7 != 0x08U && funct7 != 0x70U &&
                 funct7 != 0x78U) ||
                ((funct7 == 0x70U || funct7 == 0x78U) && rs2 != 0U))
                return false;
            break;
#endif
        case 0x13U: /* ADDI, XORI, ANDI, SLLI, SRLI */
            if (funct3 != 0U && funct3 != 4U && funct3 != 7U &&
                funct3 != 1U && funct3 != 5U)
                return false;
            if ((funct3 == 1U || funct3 == 5U) && funct7 != 0U)
                return false;
            imm = tu_sext(ins >> 20, 12U);
            break;
        case 0x33U: /* ADD or SUB */
            if (funct3 != 0U || (funct7 != 0U && funct7 != 0x20U))
                return false;
            break;
        case 0x2bU: /* U08 CTA-local custom-1 subset. */
#if TU_STAGE >= 6
            if (funct3 == TU_GPU_FUNCT3_BARRIER) {
                if (ins != TU_GPU_OPCODE_CUSTOM1)
                    return false;
            } else if (funct3 == TU_GPU_FUNCT3_LDS_W) {
                imm = tu_sext(ins >> 20, 12U);
            } else if (funct3 == TU_GPU_FUNCT3_STS_W) {
                imm = tu_sext(((ins >> 25) << 5) |
                              ((ins >> 7) & 31U), 12U);
            } else {
                return false;
            }
```

`TU_STAGE` 后续分支继续使用同一 dispatch 的 CTA 与 warp 状态；停放时 PC、寄存器、scoreboard pending 和 shared/barrier 都保持原值。RESUME 只有在 mailbox token、Context、页地址与 reset generation 匹配后才重新 issue 故障指令。

```c
            break;
#else
            return false;
#endif
        case 0x63U: /* U07 conditional branch. */
            if (TU_STAGE < 5 || (funct3 != 0U && funct3 != 1U &&
                                  funct3 != 4U && funct3 != 5U &&
                                  funct3 != 6U && funct3 != 7U))
                return false;
            imm = tu_sext(((ins >> 31) << 12) |
                          (((ins >> 7) & 1U) << 11) |
                          (((ins >> 25) & 0x3fU) << 5) |
                          (((ins >> 8) & 0xfU) << 1), 13U);
            break;
        case 0x6fU: { /* JAL writes each participating lane's link register. */
            uint32_t raw = ((ins >> 31) << 20) |
                (((ins >> 12) & 0xffU) << 12) |
                (((ins >> 20) & 1U) << 11) |
                (((ins >> 21) & 0x3ffU) << 1);

            next_pc = pc + tu_sext(raw, 21U);
            if (next_pc & 3U)
                return false;
            break;
        }
        case 0x73U: /* CSRRS rd,mhartid,x0 only. */
            if (funct3 != 2U || rs1 != 0U ||
                (ins >> 20) != TU_CSR_MHARTID)
                return false;
            break;
        default:
            return false;
        }

#if TU_HAS_UNIT_22
        if (opcode == TU_GPU_OPCODE_CUSTOM1 &&
            (funct3 == TU_GPU_FUNCT3_LDS_W ||
             funct3 == TU_GPU_FUNCT3_STS_W)) {
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                uint32_t at;

                if (!(issue_mask & (1U << lane)))
                    continue;
                at = warp->regs[lane][rs1] + imm;
                if ((at & 3U) || cta.shared_size < 4U ||
                    at > cta.shared_size - 4U)
                    return false;
            }
        }
        if (opcode == 0x03U || opcode == 0x23U ||
            opcode == 0x07U || opcode == 0x27U) {
            uint32_t access = opcode == 0x03U || opcode == 0x07U ?
                              TU_VM_ACCESS_R : TU_VM_ACCESS_W;

```

`TU_VM_ACCESS_W` 记录实际写访问，fault-owned leaf 发布前仍不可让该 Warp 写目标。KMD 先失效旧翻译、核对 token 和代际，再发送 RESUME；任一检查失败保留 WAITING 或转入 ABORT，不发布成功 Fence。

```c
            /* Speculate all lane addresses before any architectural write.
             * A parked Warp retries this PC with the same source registers. */
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                uint32_t va;

                if (!(issue_mask & (1U << lane)))
                    continue;
                va = warp->regs[lane][rs1] + imm;
                if (tu_word_address(vm, va, access, false,
                                    &memory_at[lane]))
                    continue;
                (void)tu_word_address(vm, va, access, true,
                                      &memory_at[lane]);
                if (!tu_warp_park_fault(vm, warp))
                    return false;
                --step;
                --stats->issues;
                if (split_seen[selected] && issue_mask == UINT32_MAX)
                    --stats->full_mask_after_split;
                goto issue_done;
            }
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                uint32_t va;

                if (!(issue_mask & (1U << lane)))
                    continue;
                va = warp->regs[lane][rs1] + imm;
                if (!tu_word_address(vm, va, access, true,
                                     &memory_at[lane]))
                    return false;
                if (access == TU_VM_ACCESS_R)
                    memory_value[lane] =
                        tu_read_word(vram, memory_at[lane] TU_MEMORY_ARG);
                else if (opcode == 0x23U)
                    memory_value[lane] = warp->regs[lane][rs2];
                else
                    memory_value[lane] = warp->fp_regs[lane][rs2];
            }
        }
#endif

```

`TU_MEMORY_ARG` 的 GPUVA 与当前 Context 绑定，worker 只有通过同代几何和页权限检查才领取命令。Reset 让等待中的 CTA 退出，原 seqno 记录失败；返回码沿本次提交路径交回而不让新代状态覆盖它。

```c
#if TU_STAGE >= 6
        if (opcode == TU_GPU_OPCODE_CUSTOM1 &&
            funct3 == TU_GPU_FUNCT3_BARRIER) {
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                if (issue_mask & (1U << lane))
                    warp->pc[lane] = next_pc;
            }
            if (!tu_cta_arrive(&cta, pc, selected, issue_mask))
                return false;
            tu_cta_release_if_complete(&cta);
            continue;
        }
#endif
#if TU_STAGE >= 7
        if (opcode == 0x03U) {
            uint32_t values[TU_LANES] = {0};

            /* Check each lane before sampling its local value; only a fully
             * valid group publishes pending architectural load state. */
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
#if !TU_HAS_UNIT_22
                uint32_t at;
#endif

                if (!(issue_mask & (1U << lane)))
                    continue;
#if TU_HAS_UNIT_22
                values[lane] = memory_value[lane];
#else
                at = warp->regs[lane][rs1] + imm;
                uint32_t physical;
```

当至少一个 Warp 还能运行，调度器不能因为另一个 Warp WAITING 就停整个 CTA；当全部剩余 Warp 等待，才调用 worker 的等待回调。RESUME 后回到原 PC 重新翻译和执行，ABORT/Reset 则沿同一失败终态退出。下面是本函数余下的提交、barrier 和退休路径。

> **示意片段**：说明 fault 时保留同一 CTA 的 Warp PC、掩码和 scoreboard 状态，供 resume 重试。

```c
#if TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_R, true,
                                     &physical))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
                physical = at;
#endif
                values[lane] = tu_read_word(vram, physical TU_MEMORY_ARG);
#endif
            }
            tu_scoreboard_issue(&warp->pending, issue_mask, rd, values,
                                stats->model_cycles);
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                if (issue_mask & (1U << lane))
                    warp->pc[lane] = next_pc;
            }
            continue;
        }
#endif

        bool taken_seen = false, not_taken_seen = false;
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            uint32_t *r;
            uint32_t value = 0;
            bool taken = false;
            bool writes_integer = true;

            if (!(issue_mask & (1U << lane)))
                continue;
            r = warp->regs[lane];

            switch (opcode) {
            case 0x03U: { /* LW */
                uint32_t at = r[rs1] + imm;

#if TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_R, true, &at))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
#endif
                value = tu_read_word(vram, at TU_MEMORY_ARG);
                break;
            }
            case 0x23U: { /* SW */
                uint32_t at = r[rs1] + imm;

```

`TU_STAGE` 分支在提交前验证 block/warp 数量和 reset generation，随后建立本次 dispatch 的等待状态。旧命令若在该边界失配，不能继续发射 lane，也不能占用新代 mailbox token。

```c
#if TU_HAS_UNIT_22
                at = memory_at[lane];
#elif TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_W, true, &at))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
#endif
                tu_write_word(vram, at,
#if TU_HAS_UNIT_22
                              memory_value[lane]
#else
                              r[rs2]
#endif
                              TU_MEMORY_ARG);
                break;
            }
#if TU_STAGE >= 8
            case 0x07U: { /* FLW: synchronous raw-bit FP load. */
#if !TU_HAS_UNIT_22
                uint32_t at = r[rs1] + imm;

#if TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_R, true, &at))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
#endif
#endif
                warp->fp_regs[lane][rd] =
#if TU_HAS_UNIT_22
                    memory_value[lane];
#else
                    tu_read_word(vram, at TU_MEMORY_ARG);
#endif
                writes_integer = false;
                break;
            }
            case 0x27U: { /* FSW: synchronous raw-bit FP store. */
                uint32_t at = r[rs1] + imm;

```

这段完成 FLW 的每 lane 写回：读取已核对的 `memory_value[lane]`，把原始 32 位写入目标 FP 寄存器，并禁止误写同号整数寄存器。接下来的 FSW 先用整数 rs1 加立即数计算地址，再按阶段选择已预检的物理位置或执行 VM 地址翻译。若写访问的 Managed leaf 无效，访问失败会把本 Warp 停在当前指令；PC、FP 寄存器和 pending LW 不能被后续 lane 的部分执行覆盖。只有恢复后这一组顺利完成，调度循环才可继续推进 PC。

> **示意片段**：说明 fault 时保留同一 CTA 的 Warp PC、掩码和 scoreboard 状态，供 resume 重试。

```c
#if TU_STAGE >= 19
                at = memory_at[lane];
#elif TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_W, true, &at))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
#endif
                tu_write_word(vram, at,
#if TU_STAGE >= 19
                              memory_value[lane]
#else
                              warp->fp_regs[lane][rs2]
#endif
                              TU_MEMORY_ARG);
                writes_integer = false;
                break;
            }
            case 0x53U:
                if (funct7 == 0x78U) {
                    warp->fp_regs[lane][rd] = r[rs1];
                    writes_integer = false;
                } else if (funct7 == 0x70U) {
                    value = warp->fp_regs[lane][rs1];
                } else {
                    uint32_t flags;

                    if (!tu_fp_binary(funct7, warp->fp_regs[lane][rs1],
                                      warp->fp_regs[lane][rs2], &value,
                                      &flags))
                        return false;
                    warp->fp_regs[lane][rd] = value;
                    stats->fp_flags |= flags;
                    writes_integer = false;
                }
                break;
#endif
#if TU_STAGE >= 6
            case TU_GPU_OPCODE_CUSTOM1: {
                uint32_t at = r[rs1] + imm;

```

`TU_GPU_OPCODE_CUSTOM1` 进入 CTA shared memory 指令分支，地址来自当前 lane 的 rs1 与立即数。下一段按 funct3 选择 LDS.W 或 STS.W，在本 CTA 的 shared 数组读写；访问越界时解释器返回失败，不会给当前 DISPATCH 发布成功 fence。这个地址不经过 Managed GPUVA 页表，所以 shared 访问错误不能伪报成 Managed 缺页。发生可恢复页故障的仍是前后真正使用 GPUVA 的取指、load 或 store。

```c
                if (funct3 == TU_GPU_FUNCT3_LDS_W) {
                    if (!tu_cta_load(&cta, at, &value))
                        return false;
                } else if (!tu_cta_store(&cta, at, r[rs2])) {
                    return false;
                }
                break;
            }
#endif
            case 0x13U:
                switch (funct3) {
                case 0U: value = r[rs1] + imm; break;
                case 4U: value = r[rs1] ^ imm; break;
                case 7U: value = r[rs1] & imm; break;
                case 1U: value = r[rs1] << rs2; break;
                case 5U: value = r[rs1] >> rs2; break;
                }
                break;
            case 0x33U:
                value = funct7 == 0U ? r[rs1] + r[rs2] :
                                        r[rs1] - r[rs2];
                break;
            case 0x63U:
                switch (funct3) {
                case 0U: taken = r[rs1] == r[rs2]; break;
                case 1U: taken = r[rs1] != r[rs2]; break;
                case 4U: taken = (int32_t)r[rs1] < (int32_t)r[rs2]; break;
                case 5U: taken = (int32_t)r[rs1] >= (int32_t)r[rs2]; break;
                case 6U: taken = r[rs1] < r[rs2]; break;
                case 7U: taken = r[rs1] >= r[rs2]; break;
                }
                if (taken) {
                    next_pc = pc + imm;
                    if (next_pc & 3U)
                        return false;
                    taken_seen = true;
                } else {
                    not_taken_seen = true;
                }
                warp->pc[lane] = taken ? pc + imm : pc + 4U;
                break;
            case 0x6fU:
                value = pc + 4U;
                break;
            case 0x73U:
#if TU_STAGE >= 6
                value =
#if TU_STAGE >= 9
                    (cta_id << TU_GPU_CTA_BLOCK_SHIFT) |
#endif
                    (selected << TU_GPU_CTA_WARP_SHIFT) | lane;
#else
                value = lane;
#endif
                break;
            }
```

`TU_GPU_CTA_WARP_SHIFT` 决定 CTA 内 Warp 的位置，等待者只保存自己的寄存器与 pending 响应。Reset 广播 ABORT 给本次 CTA，清理依赖命令级 quiet；未完成的 fault Warp 不得写成功输出。

```c
            if (writes_integer && opcode != 0x23U && opcode != 0x63U &&
                !(opcode == 0x2bU && funct3 == 2U) && rd != 0U)
                r[rd] = value;
            r[0] = 0U;
            if (opcode != 0x63U)
                warp->pc[lane] = next_pc;
        }
        if (taken_seen && not_taken_seen) {
            stats->splits++;
            split_seen[selected] = true;
        }
#if TU_HAS_UNIT_22
issue_done:
#endif
        ;
    }
    for (uint32_t warp = 0; warp < warp_count; ++warp) {
        if (warps[warp].live_mask)
            return false;
    }
#if TU_STAGE >= 6
    if (tu_cta_has_waiters(&cta))
        return false;
#endif
#if TU_STAGE >= 7
    for (uint32_t peer = 0; peer < warp_count; ++peer) {
        if (warps[peer].pending.valid)
            return false;
    }
#endif
#if TU_STAGE >= 9
    if (qatomic_read(work_generation) != expected_generation) {
        /* The CTA reached its end without observing Reset at an issue-loop
         * cancellation point. Never count this as an aborted dispatch. */
        return false;
    }
#endif
    return true;
}
```

这里的“重试一次”是副作用语义而非仅运行次数：固定 GPU 程序在 fault 前写 `1`，peer Warp 在等待期间写 `85`，fault 后读取目标值并写输出。若旧指令被错误重放，首个输出或 issue/trace 会发生重复，固定测试会拒绝。

## Worker故障发布

Worker mailbox 通过 mutex/condition 保持发布和睡眠，故障所有权由 KMD 的 fault-owned 状态约束。RESUME 先核对 token、generation 与新 leaf，且必须见到 fault-owned invalidate；ABORT 不要求新 leaf，但把该 dispatch 标成终止一次。Reset 广播 condition 并等待 worker 退出，避免释放 shared state 后留下悬挂等待。

```c
 * stack while the mailbox waits. Only a matching token can wake it. */
static bool tu_worker_wait_fault(void *opaque, const TuVmFault *fault)
{
    TuWorkerWaitContext *context = opaque;
    TuWorkerPool *pool = context->pool;
    uint32_t dispatch = pool->dispatch_generation;
    uint32_t token;
    bool resumed;

    qemu_mutex_lock(&pool->lock);
    while (pool->active && !pool->reset_requested && !pool->faulted &&
           !pool->stopping &&
           dispatch == qatomic_read(&pool->work_generation) &&
           pool->wait_fault.valid)
        qemu_cond_wait(&pool->wake, &pool->lock);
    if (!pool->active || pool->reset_requested || pool->faulted ||
        pool->stopping ||
        dispatch != qatomic_read(&pool->work_generation) ||
        pool->wait_token_serial == UINT32_MAX) {
        qemu_mutex_unlock(&pool->lock);
        return false;
    }
    token = ++pool->wait_token_serial;
    pool->wait_fault = (TuWorkerWaitFault){
        .seqno = pool->command.seqno,
        .reset_generation = pool->reset_generation,
        .token = token,
        .fault = *fault,
        .valid = true,
    };
    pool->wait_resumed = false;
    pool->wait_invalidated = false;
    while (pool->active && !pool->reset_requested && !pool->faulted &&
           !pool->stopping &&
           dispatch == qatomic_read(&pool->work_generation) &&
           !pool->wait_resumed)
        qemu_cond_wait(&pool->wake, &pool->lock);
    resumed = pool->wait_resumed && !pool->reset_requested &&
              !pool->faulted && !pool->stopping &&
              dispatch == qatomic_read(&pool->work_generation);
    if (pool->wait_fault.valid && pool->wait_fault.token == token) {
        pool->wait_fault = (TuWorkerWaitFault){0};
        pool->wait_resumed = false;
        pool->wait_invalidated = false;
        qemu_cond_broadcast(&pool->wake);
    }
    qemu_mutex_unlock(&pool->lock);
    if (resumed)
        tu_vm_tlb_invalidate(&pool->tlb[context->worker], fault->context,
                             fault->va >> TU_VM_PAGE_SHIFT, 1U, false);
    return resumed;
}

```

`tu_worker_wait_read` 从设备 mailbox 读 fault VA、access、Context、seqno 和 token，逐项与当前 dispatch 对照。页粒度由 `TU_VM_PAGE_SHIFT` 固定为 64 KiB；U22 的 Worker 仍以 `run->tlb=NULL` 逐次 walker，所示 `tu_vm_tlb_invalidate` 只是预留的空缓存清理，不可冒充 U24 的 TLB 命中或范围失效。若代际或页地址不符，RESUME 返回错误并保持旧 Warp 停放；有效 token 仍须经过 `WAIT_INVALIDATE` 才能恢复。下方代码超过 60 行，读取、失效确认和恢复共用 token 与代际状态，不能拆开后分别判断。

```c
void tu_worker_wait_read(TuWorkerPool *pool, TuWorkerWaitFault *out)
{
    qemu_mutex_lock(&pool->lock);
    *out = pool->wait_fault;
    qemu_mutex_unlock(&pool->lock);
}

bool tu_worker_wait_invalidate(TuWorkerPool *pool, uint32_t token)
{
    bool accepted = false;

    qemu_mutex_lock(&pool->lock);
    if (pool->active && !pool->reset_requested && !pool->faulted &&
        pool->wait_fault.valid && pool->wait_fault.token == token &&
        pool->wait_fault.reset_generation == pool->reset_generation) {
        pool->wait_invalidated = true;
        accepted = true;
    }
    qemu_mutex_unlock(&pool->lock);
    return accepted;
}

bool tu_worker_wait_resume(TuWorkerPool *pool, uint32_t token, bool abort)
{
    bool accepted = false;

    qemu_mutex_lock(&pool->lock);
    if (pool->active && !pool->reset_requested && !pool->faulted &&
        pool->wait_fault.valid && pool->wait_fault.token == token &&
        pool->wait_fault.reset_generation == pool->reset_generation &&
        (abort || pool->wait_invalidated)) {
        accepted = true;
        if (abort) {
            pool->faulted = true;
            pool->vm_fault = pool->wait_fault.fault;
            pool->next_cta[0] = pool->next_cta[1] =
                pool->command.grid_dim[0];
            qatomic_inc(&pool->work_generation);
        } else {
            TuVmRun probe = {.vram = pool->vram,
                             .vram_size = pool->vram_size,
#if TU_HAS_LOCKED_VRAM
                             .memory = pool->memory,
#endif
                             .snapshot = &pool->vm_snapshot};
            uint64_t physical;

            if (!tu_vm_translate(&probe, pool->wait_fault.fault.va, 4U,
                                 pool->wait_fault.fault.access, false,
                                 &physical))
                accepted = false;
            else
                pool->wait_resumed = true;
        }
        if (accepted)
            qemu_cond_broadcast(&pool->wake);
    }
    qemu_mutex_unlock(&pool->lock);
    return accepted;
}
#endif
```

KMD 的查询把 Context handle 解析为目标 PCI 卡，验证 mailbox 的 context slot、seqno 高 32 位和 reset generation；控制操作重新查询，拒绝 stale/foreign token。它只写 WAIT 专用寄存器，不放宽 U16–U25 普通 VM 配置必须全局 quiet 的规则。

```c
#if TU_HAS_UNIT_22
int tu_gpu_vm_wait_query(TuTask *owner, u64 context_handle,
                         TuGpuWaitInfo *info)
{
    TuContext *context;
    volatile u32 *regs;
    u32 first, last;
    int status;

    if (!info)
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    regs = tu_vm_regs(tu_context_device(context));
    if (!regs) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
    first = regs[TU_REG_VM_WAIT_TOKEN / sizeof(u32)];
    if (!first ||
        regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] != TU_VM_WAITING) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
    mmio_acquire();
    *info = (TuGpuWaitInfo){
        .seqno = tu_vm_reg64(regs, TU_REG_VM_WAIT_SEQ_LO,
                             TU_REG_VM_WAIT_SEQ_HI),
        .reset_generation =
            regs[TU_REG_VM_WAIT_GENERATION / sizeof(u32)],
        .token = first,
        .context = regs[TU_REG_VM_WAIT_CONTEXT / sizeof(u32)],
        .address = regs[TU_REG_VM_WAIT_VA / sizeof(u32)],
        .page = regs[TU_REG_VM_WAIT_PAGE / sizeof(u32)],
        .access = regs[TU_REG_VM_WAIT_ACCESS / sizeof(u32)],
    };
    mmio_acquire();
    last = regs[TU_REG_VM_WAIT_TOKEN / sizeof(u32)];
    if (first != last ||
        regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] != TU_VM_WAITING)
        status = TU_UAPI_NOT_READY;
    else if (info->context != tu_context_slot(context) ||
             info->reset_generation !=
                 regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] ||
             (u32)(info->seqno >> 32) != info->reset_generation ||
             info->page !=
                 (info->address & ~((1U << TU_VM_PAGE_SHIFT) - 1U)) ||
             (info->access != TU_VM_ACCESS_R &&
              info->access != TU_VM_ACCESS_W))
        status = TU_UAPI_STALE;
    else
        status = TU_UAPI_OK;
    tu_context_put(context);
    return status;
}
```

`tu_gpu_vm_wait_control` 发送 RESUME/ABORT 前核对 owner、Context、故障页与不可复用 token。Warp 停放期间 PC、寄存器及 pending 响应保持可重试状态；失败控制请求不改变 mailbox 所属命令。

```c
static int tu_gpu_vm_wait_control(TuTask *owner, u64 context_handle,
                                   const TuGpuWaitInfo *info, bool abort)
{
    TuGpuWaitInfo current;
    TuContext *context;
    volatile u32 *regs;
    int status;

    if (!info || !info->token)
        return TU_UAPI_INVALID;
    status = tu_gpu_vm_wait_query(owner, context_handle, &current);
    if (status != TU_UAPI_OK)
        return status;
    if (current.token != info->token || current.seqno != info->seqno ||
        current.reset_generation != info->reset_generation ||
        current.context != info->context ||
        current.page != info->page || current.address != info->address ||
        current.access != info->access)
        return TU_UAPI_STALE;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    regs = tu_vm_regs(tu_context_device(context));
    if (!regs) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
    if (!abort)
        regs[TU_REG_VM_WAIT_INVALIDATE / sizeof(u32)] = info->token;
    mmio_release();
    regs[(abort ? TU_REG_VM_WAIT_ABORT : TU_REG_VM_WAIT_RESUME) /
         sizeof(u32)] = info->token;
    mmio_mb();
    tu_context_put(context);
    return TU_UAPI_OK;
}

int tu_gpu_vm_wait_resume(TuTask *owner, u64 context_handle,
                          const TuGpuWaitInfo *info)
{
    return tu_gpu_vm_wait_control(owner, context_handle, info, false);
}

int tu_gpu_vm_wait_abort(TuTask *owner, u64 context_handle,
                         const TuGpuWaitInfo *info)
{
    return tu_gpu_vm_wait_control(owner, context_handle, info, true);
}
```

单页发布还要验证原 leaf 确实是该 Managed mapping 的 backing 和 owner。写 BAR2 leaf 后读取确认，再用 token 发出页级 invalidate；如果写回不可信，Space 标为 poisoned。U22 测试预填 VRAM，因此无需 fault DMA，U23 才接入真正迁移。

```c
int tu_gpu_vm_fault_publish_page(TuTask *owner, u64 context_handle,
                                  u64 address, u64 bytes,
                                  const TuGpuWaitInfo *info)
{
    TuGpuWaitInfo current;
    TuContext *context;
    TuVmMapping *mapping;
    TuVmSpace *space;
    volatile u32 *regs;
    volatile u64 *leaf;
    u64 table, at, backing, prior, wanted, observed;
    int status;

    if (!info || bytes != TU_VM_PAGE_BYTES ||
        info->page != address || info->address < address ||
        info->address - address >= bytes ||
        !(info->access & (TU_VM_ACCESS_R | TU_VM_ACCESS_W)))
        return TU_UAPI_INVALID;
    status = tu_gpu_vm_wait_query(owner, context_handle, &current);
    if (status != TU_UAPI_OK)
        return status;
    if (current.token != info->token || current.seqno != info->seqno ||
        current.reset_generation != info->reset_generation ||
        current.context != info->context || current.page != info->page ||
        current.address != info->address || current.access != info->access)
        return TU_UAPI_STALE;
    status = tu_vm_managed_mapping(owner, context_handle, address, bytes,
                                   &context, &mapping);
    if (status != TU_UAPI_OK)
        return status;
    space = &tu_vm_spaces[tu_context_slot(context)];
    regs = tu_vm_regs(tu_context_device(context));
    if (!space->allocated || !space->enabled || space->unsafe ||
        space->poisoned || !regs ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            info->reset_generation ||
        (info->access & mapping->permissions) != info->access) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    table = space->root + TU_VM_TABLE_ALIGN * (1U + (address >> 24));
    at = table + (((address >> TU_VM_PAGE_SHIFT) & 0xffU) * sizeof(u64));
    backing = mapping->physical + address - mapping->address;
    prior = tu_vm_managed_leaf(backing);
    wanted = tu_vm_leaf(backing, mapping->permissions);
    leaf = (volatile u64 *)(tu_devices[space->device].bar[2].addr + at);
    observed = *leaf;
    if (observed != prior && observed != wanted) {
        tu_context_put(context);
        return TU_UAPI_EXECUTION;
    }
```

`TU_UAPI_EXECUTION` 表示这轮恢复不能继续；`tu_context_put` 只归还本次解析取得的 Context 引用。页失效、token 核对和 leaf 发布按顺序完成后才可 RESUME，否则原命令进入失败终态而不改已完成序号。

```c
    *leaf = wanted;
    mmio_release();
    if (*leaf != wanted) {
        space->poisoned = true;
        tu_context_put(context);
        return TU_UAPI_EXECUTION;
    }
    regs[TU_REG_VM_WAIT_INVALIDATE / sizeof(u32)] = info->token;
    mmio_mb();
    tu_context_put(context);
    return TU_UAPI_OK;
}
```

## 恢复与负路径检查

固定 RV32 程序令一个 Warp 在 Managed `LW` 上 park，另一 Warp 继续执行；原 Warp 收到匹配 token 的 invalidate 与 RESUME 后重试同一指令。检查同一 Warp 的栈帧、PC、寄存器、scoreboard、shared 与 barrier 均未因 park 丢失，整 lane 组在副作用前预检，既有 `SW` 不重放。旧 token 的 RESUME 必须拒绝，Reset 后旧代也不得唤醒；当前范围只恢复 Managed 读写 fault，不处理任意取指错误。

| 拓扑 | 核心断言 |
|---|---|
| 单卡 | peer Warp 继续；缺页 Warp 只重试一次，值与副作用匹配 |
| 六卡 | 各卡 fault/token/完成状态隔离 |

单卡和六卡使用同一 Warp 恢复断言，并额外核对各卡 token 隔离。

## Development 复现

`run` 先构建本章 development profile，再启动固定程序；以下两档分别覆盖单卡和六卡。

```bash
make -C examples/tutorial run UNIT=22 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=22 PROFILE=development DEVICES=6
```

单卡检查本章的局部状态、数值与错误边界。六卡沿同一机制逐卡核对对象身份和完成结果。通过与否以本次构建和运行输出为准。

## U22 完整源码增量

本章加入单个等待邮箱、Warp park/retry、token/generation 校验和仅 fault 页的发布与失效。`kernel/ring.c` 在此前完整版本上仅加入一次性完成观察 `tu_ring_poll`，供真正等待中的固定测试判定未提前完成；没有前置后章 D2D 分支。仍保持设备 level 14、Worker TLB 指针为空；WAIT_DMA 属于 U23。

以下文件只在本章确有变化；替换时先核对前一章文件哈希，create 要求目标原本不存在。单卡和六卡固定测试仍须在服务器实际运行，下载记录不等于验收通过。

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u22/kernel/gpu_vm.c>`（替换）。
<!-- tu-source-file unit=22 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u22/kernel/gpu_vm.c mode=replace -->

- {download}`kernel/gpu_vm.h <../../examples/tutorial/chapter_sources/u22/kernel/gpu_vm.h>`（替换）。
<!-- tu-source-file unit=22 path=kernel/gpu_vm.h source=examples/tutorial/chapter_sources/u22/kernel/gpu_vm.h mode=replace -->

- {download}`kernel/ring.c <../../examples/tutorial/chapter_sources/u22/kernel/ring.c>`（替换）。
<!-- tu-source-file unit=22 path=kernel/ring.c source=examples/tutorial/chapter_sources/u22/kernel/ring.c mode=replace -->

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u22/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=22 path=device/tu_device.c source=examples/tutorial/chapter_sources/u22/device/tu_device.c mode=replace -->

- {download}`device/tu_worker.c <../../examples/tutorial/chapter_sources/u22/device/tu_worker.c>`（替换）。
<!-- tu-source-file unit=22 path=device/tu_worker.c source=examples/tutorial/chapter_sources/u22/device/tu_worker.c mode=replace -->

- {download}`device/tu_worker.h <../../examples/tutorial/chapter_sources/u22/device/tu_worker.h>`（替换）。
<!-- tu-source-file unit=22 path=device/tu_worker.h source=examples/tutorial/chapter_sources/u22/device/tu_worker.h mode=replace -->

- {download}`device/tu_simt.c <../../examples/tutorial/chapter_sources/u22/device/tu_simt.c>`（替换）。
<!-- tu-source-file unit=22 path=device/tu_simt.c source=examples/tutorial/chapter_sources/u22/device/tu_simt.c mode=replace -->

- {download}`device/tu_vm.h <../../examples/tutorial/chapter_sources/u22/device/tu_vm.h>`（替换）。
<!-- tu-source-file unit=22 path=device/tu_vm.h source=examples/tutorial/chapter_sources/u22/device/tu_vm.h mode=replace -->
