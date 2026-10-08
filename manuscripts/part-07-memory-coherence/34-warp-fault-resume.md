# U34：Warp 缺页等待、恢复与指令重试

[U33](33-managed-gpu-fault.md) 已固定第一条 Managed GPU fault 的地址、权限、原因与代际；U34 把它交给可恢复的 Warp 执行。设备在 64 KiB Managed-invalid leaf 上遇到 R/W fault 时保存 CTA/Warp 的 PC、寄存器、scoreboard、shared、barrier 和轮转游标，其他 RUNNABLE Warp 仍可前进。全部 Warp 等待时，worker 发布带 token 的 mailbox；匹配的 RESUME 重试原指令，ABORT 或普通 invalid/permission/NX 则终结命令。

## 私有 ABI 与状态机

`TU_REG_VM_WAIT_*` 是本项目 BAR0 fault 等待寄存器。mailbox 绑定 reset generation、dispatch seqno、Context、fault VA、64 KiB page、访问类型和一次性 token；完整匹配才允许 fault-owned invalidate/RESUME。Reset 增代并唤醒睡眠 Worker，旧 token 无法命中新一代。U34 fixture 预先在 VRAM 放置数值，验证原 Warp 状态恢复和重试；[U35](35-managed-ownership-transfer.md) 再执行 H2D 迁移。

> **示意片段**：标出 Warp fault 寄存器原因字段与 resume 路径的连接。

```c
#define TU_REG_VM_FAULT_REASON            0xF012C
#define TU_REG_VM_TLB_HITS                0xF0130
#define TU_REG_VM_TLB_MISSES              0xF0134
#if TU_UNIT >= 34 || TU_STAGE >= 19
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

## SIMT：在同一 CTA 栈帧保留执行状态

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
#if TU_STAGE >= 19
    bool waiting_fault;
    TuVmFault parked_fault;
#endif
#if TU_STAGE >= 7
    TuPendingLoad pending;
#endif
} TuWarp;

#if TU_STAGE >= 19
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

#if TU_STAGE >= 17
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

`TU_SCOREBOARD_READY` 是当前片段的收束点，后续 `tu_issue_group` 仍共享本次调用的对象。页失效和 token 核对发生在恢复信号之前。已经取得的引用须按原对象寿命释放。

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

`TU_STAGE` 选择 U34 的等待协议后，设备仍先验证 dispatch 几何、Context 与 reset generation。Reset 使旧代 CTA 进入失败终态并唤醒 worker，旧命令不能借新代寄存器状态发布成功 Fence。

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
        case 0x2bU: /* U06 CTA-local custom-1 subset. */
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
        case 0x63U: /* U05 conditional branch. */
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

#if TU_STAGE >= 19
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
#if TU_STAGE < 19
                uint32_t at;
#endif

                if (!(issue_mask & (1U << lane)))
                    continue;
#if TU_STAGE >= 19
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
                              r[rs2]
#endif
                              TU_MEMORY_ARG);
                break;
            }
#if TU_STAGE >= 8
            case 0x07U: { /* FLW: synchronous raw-bit FP load. */
#if TU_STAGE < 19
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
#if TU_STAGE >= 19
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

这里先读 `TU_MEMORY_ARG` 的结果，再沿后段的 `TU_STAGE` 追踪状态变化。Warp 停放时保留其 PC、寄存器与 pending 状态。只有满足后续条件才能发布完成状态。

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

`TU_GPU_OPCODE_CUSTOM1` 是当前片段的收束点，后续 `TU_GPU_FUNCT3_LDS_W` 仍共享本次调用的对象。页失效和 token 核对发生在恢复信号之前。已经取得的引用须按原对象寿命释放。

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
#if TU_STAGE >= 19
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

## Worker mailbox 与 KMD fault-owned 发布

worker 用 mutex/condition 保持 mailbox 的发布和睡眠。RESUME 先核对 token、generation 与新 leaf，且必须见到 fault-owned invalidate；ABORT 不要求新 leaf，但把该 dispatch 标成终止一次。Reset 广播 condition 并等待 worker 退出，避免释放 shared state 后留下悬挂等待。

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

`tu_worker_wait_read` 从设备 mailbox 读 fault VA、access、Context、seqno 和 token，逐项与当前 dispatch 对照。页粒度由 `TU_VM_PAGE_SHIFT` 固定为 64 KiB；若代际或页地址不符，RESUME 返回错误并保持旧 Warp 停放。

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
                             .memory = pool->memory,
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

KMD 的查询把 Context handle 解析为目标 PCI 卡，验证 mailbox 的 context slot、seqno 高 32 位和 reset generation；控制操作重新查询，拒绝 stale/foreign token。它只写 WAIT 专用寄存器，不放宽 U14–U16 普通 VM 配置必须全局 quiet 的规则。

```c
#if TU_UNIT >= 34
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

单页发布还要验证原 leaf 确实是该 Managed mapping 的 backing 和 owner。写 BAR2 leaf 后读取确认，再用 token 发出页级 invalidate；如果写回不可信，Space 标为 poisoned。U34 测试预填 VRAM，因此无需 fault DMA，U35 才接入真正迁移。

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

## 固定 RV32 程序与单/六卡门禁

```asm
/* U34: one Warp parks on Managed LW; its peer and prior SW run once. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* Managed target GPUVA */
    lw      a2, 4(a0)       /* writable output GPUVA */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 5
    andi    t1, t1, 3       /* Warp within CTA */
    andi    t2, t0, 31      /* lane */
    slli    t3, t2, 2
    add     t4, a2, t3
    bne     t1, x0, .Lpeer
    addi    t5, x0, 1
    sw      t5, 0(t4)       /* committed before the fault */
    add     t6, a1, t3
    lw      t5, 0(t6)       /* all lanes fault together */
    sw      t5, 256(t4)
    ebreak
.Lpeer:
    addi    t5, x0, 85
    sw      t5, 128(t4)     /* must run while Warp 0 waits */
    ebreak
```

```c
#include "gpu_vm.h"
#include "tu_contract.h"
#include "tu_test_support.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_warp_resume_start[], tu_gpu_warp_resume_end[];

enum { U34_CODE, U34_ARGS, U34_TARGET, U34_OUTPUT, U34_OBJECTS };
#define U34_PAGE (1ULL << TU_VM_PAGE_SHIFT)

typedef struct TuU34Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 context;
    u64 bo[U34_OBJECTS];
    u64 va[U34_OBJECTS];
    u32 card;
} TuU34Fixture;

static TuU34Fixture fixture;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U34 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int transfer(u32 object, const void *source, u32 bytes)
{
    TuBoTransfer work = {0};
    int status;

    if (object >= U34_OBJECTS || !source || !bytes ||
        bytes > TU_DMA_PAGE_BYTES)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < bytes; ++i)
        ((u8 *)fixture.bounce.cpu_addr)[i] = ((const u8 *)source)[i];
    status = tu_bo_transfer_begin(&fixture.owner, fixture.context,
                                  fixture.bo[object], 0,
                                  fixture.bounce.phys_addr, bytes,
                                  false, &work);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_transfer_wait(&work);
    if (work.quiet)
        tu_bo_transfer_end(&work);
    return status;
}

```

`tu_bo_transfer_end` 归还本次 BO 在途引用，`tu_gpu_warp_resume_end` 再确认 mailbox 已离开等待态。Reset 后旧 token 不能命中新代命令；释放顺序以真实设备 quiet 和原 seqno 终态为界。

```c
static int setup(u32 card)
{
    static const u64 addresses[U34_OBJECTS] = {
        0x10000ULL, 0x20000ULL, 0x30000ULL, 0x40000ULL,
    };
    u32 program_bytes = (u32)(tu_gpu_warp_resume_end -
                              tu_gpu_warp_resume_start);
    u32 args[2];
    u32 target[32];
    u32 empty[96] = {0};
    int status;

    fixture.card = card;
    fixture.owner.slot = 0U;
    fixture.owner.generation = 0x3400U + card;
    fixture.foreign.slot = 1U;
    fixture.foreign.generation = 0x34f0U + card;
    if (!program_bytes || program_bytes > TU_DMA_PAGE_BYTES ||
        (program_bytes & 3U))
        return TU_UAPI_INVALID;
    status = tu_context_create(&fixture.owner, card, &fixture.context);
    if (status != TU_UAPI_OK)
        return status;
    if (dma_alloc_pages(0, &fixture.bounce) != 0)
        return TU_UAPI_NO_MEMORY;
    for (u32 i = 0; i < U34_OBJECTS; ++i) {
        u32 permissions = i == U34_CODE ? TU_VM_ACCESS_X :
                          i == U34_ARGS || i == U34_TARGET ?
                          TU_VM_ACCESS_R : TU_VM_ACCESS_W;

        status = tu_bo_create(&fixture.owner, fixture.context,
                              U34_PAGE, &fixture.bo[i]);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_gpuva_reserve(&fixture.owner, fixture.context,
                                  addresses[i], U34_PAGE,
                                  &fixture.va[i]);
        if (status != TU_UAPI_OK || fixture.va[i] != addresses[i])
            return status == TU_UAPI_OK ? TU_UAPI_EXECUTION : status;
        status = tu_gpu_vm_map(&fixture.owner, fixture.context,
                               fixture.va[i], fixture.bo[i], 0,
                               U34_PAGE, permissions);
        if (status != TU_UAPI_OK)
            return status;
    }
    args[0] = (u32)fixture.va[U34_TARGET];
    args[1] = (u32)fixture.va[U34_OUTPUT];
    for (u32 lane = 0; lane < 32U; ++lane)
        target[lane] = 0x3400U + lane * 7U;
    if (transfer(U34_CODE, tu_gpu_warp_resume_start,
                 program_bytes) != TU_UAPI_OK ||
        transfer(U34_ARGS, args, sizeof(args)) != TU_UAPI_OK ||
        transfer(U34_TARGET, target, sizeof(target)) != TU_UAPI_OK ||
        transfer(U34_OUTPUT, empty, sizeof(empty)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return tu_gpu_vm_managed_set_gpu(&fixture.owner, fixture.context,
                                     fixture.va[U34_TARGET], U34_PAGE,
                                     false);
}

```

`tu_gpu_vm_managed_set_gpu` 发布可访问 leaf 前要完成本次页和代际检查，失败则由 `tu_gpu_vm_drop_owner` 处理原 owner 对象。U34 fixture 的数据已预置 VRAM，此处只验证重试控制；U35 才把真实迁移加入这一发布点。

```c
static int cleanup(void)
{
    int result = 0;

    if (tu_gpu_vm_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (tu_gpuva_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (tu_bo_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (fixture.context &&
        tu_context_destroy(&fixture.owner, fixture.context) != TU_UAPI_OK)
        result = -1;
    if (!result && fixture.bounce.cpu_addr)
        dma_free_pages(&fixture.bounce);
    tu_task_release(&fixture.owner);
    return result;
}

static int run_card(u32 card)
{
    TuGpuWaitInfo wait = {0}, again = {0};
    TuRing *ring;
    TuBo *mapped = NULL;
    volatile u32 *regs;
    volatile u32 *output;
    u64 output_offset = 0, seqno = 0, completed;
    int status, result = -1;

```

这里先读 `tu_task_release` 的结果，再沿后段的 `TU_UAPI_OK` 追踪状态变化。Warp 停放时保留其 PC、寄存器与 pending 状态。只有满足后续条件才能发布完成状态。

```c
    fixture = (TuU34Fixture){0};
    status = setup(card);
    if (status != TU_UAPI_OK) {
        fail("setup", card, status);
        goto done;
    }
    ring = tu_bo_device_ring(card);
    regs = (volatile u32 *)ring->card->bar[0].addr;
    if (tu_gpu_vm_wait_query(&fixture.owner, fixture.context, &wait) !=
        TU_UAPI_NOT_READY ||
        tu_gpu_vm_wait_query(&fixture.foreign, fixture.context, &wait) !=
            TU_UAPI_STALE) {
        fail("premature-or-foreign", card, -1);
        goto done;
    }
    completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                               GPGPU_REG_COMPLETED_SEQ_HI);
    status = tu_gpu_vm_submit(&fixture.owner, fixture.context,
                              fixture.va[U34_CODE], fixture.va[U34_ARGS],
                              1U, 64U, 0U, &seqno);
    if (status != TU_UAPI_OK) {
        fail("submit", card, status);
        goto done;
    }
    status = TU_UAPI_NOT_READY;
    for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
        status = tu_gpu_vm_wait_query(&fixture.owner, fixture.context,
                                       &wait);
        if (status == TU_UAPI_OK)
            break;
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK || !wait.token || wait.seqno != seqno ||
        wait.reset_generation != ring->generation ||
        wait.page != (u32)fixture.va[U34_TARGET] ||
        wait.address < wait.page ||
        wait.address - wait.page >= U34_PAGE ||
        wait.access != TU_VM_ACCESS_R ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] ||
        tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                       GPGPU_REG_COMPLETED_SEQ_HI) != completed ||
        tu_ring_poll(ring, seqno) != TU_UAPI_NOT_READY) {
        fail("waiting-record", card, status);
        goto done;
    }
```

`TU_UAPI_NOT_READY` 是当前片段的收束点，后续 `tu_bo_map_acquire` 仍共享本次调用的对象。页失效和 token 核对发生在恢复信号之前。已经取得的引用须按原对象寿命释放。

```c
    if (tu_bo_map_acquire(&fixture.owner, fixture.context,
                          fixture.bo[U34_OUTPUT], 0, U34_PAGE,
                          &mapped, &output_offset) != TU_UAPI_OK) {
        fail("output-map", card, -1);
        goto done;
    }
    output = (volatile u32 *)(ring->card->bar[2].addr + output_offset);
    mmio_acquire();
    for (u32 lane = 0; lane < 32U; ++lane)
        if (output[lane] != 1U || output[32U + lane] != 85U ||
            output[64U + lane] != 0U) {
            fail("warp-progress", card, (int)lane);
            goto done;
        }
    regs[TU_REG_VM_WAIT_RESUME / sizeof(u32)] = wait.token + 1U;
    regs[TU_REG_VM_WAIT_ABORT / sizeof(u32)] = wait.token + 1U;
    if (tu_gpu_vm_wait_query(&fixture.owner, fixture.context,
                              &again) != TU_UAPI_OK ||
        again.token != wait.token ||
        tu_ring_poll(ring, seqno) != TU_UAPI_NOT_READY) {
        fail("wrong-token", card, -1);
        goto done;
    }
    status = tu_gpu_vm_fault_publish_page(&fixture.owner,
                                           fixture.context,
                                           fixture.va[U34_TARGET],
                                           U34_PAGE, &wait);
    if (status != TU_UAPI_OK ||
        tu_gpu_vm_wait_resume(&fixture.owner, fixture.context,
                              &wait) != TU_UAPI_OK ||
        tu_ring_wait(ring, seqno) != 0) {
        fail("resume", card, status);
        goto done;
    }
    mmio_acquire();
    for (u32 lane = 0; lane < 32U; ++lane)
        if (output[lane] != 1U || output[32U + lane] != 85U ||
            output[64U + lane] != 0x3400U + lane * 7U) {
            fail("replay-value", card, (int)lane);
            goto done;
        }
    if (regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)]) {
        fail("resume-terminal", card, -1);
        goto done;
    }
```

`TU_REG_VM_WAIT_STATE` 只暴露本次 mailbox 的 WAIT/RESUME/ABORT 状态，不能作为 BO backing 可释放的唯一证据。`tu_bo_map_release` 仍需确认 fault 命令 quiet 且映射引用退出；错误 token 或 Reset 旧代保持拒绝结果。

```c
    result = 0;
done:
    if (mapped)
        tu_bo_map_release(mapped);
    ring = tu_bo_device_ring(card);
    if (ring && tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                             TU_RING_ENTRIES) != 0)
        result = -1;
    if (ring) {
        regs = (volatile u32 *)ring->card->bar[0].addr;
        regs[TU_REG_VM_WAIT_RESUME / sizeof(u32)] = wait.token;
        if (regs[TU_REG_VM_WAIT_STATE / sizeof(u32)])
            result = -1;
    }
    if (cleanup() != 0)
        result = -1;
    return result;
}

int tu_test_unit34(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (run_card(card) != 0)
            return -1;
    tu_puts("TU U34 CHECK waiting=1 peer-progress=1 replay-once=1 token=1 reset=1 cards=");
    tu_print_dec(tu_device_count);
    tu_puts("\n");
    return 0;
}
```

固定用例逐卡创建 Code/Args/Target/Output 映射，Target 初始 Managed-invalid 但 VRAM 已预填。它等真实 mailbox，确认 peer Warp 已写而 fault Warp 的后续输出未写、全局前缀未完成；错误 token 的 RESUME/ABORT 不起效。随后只经受限 leaf 发布和正确 token 恢复，逐 lane 核对值、顺序与终态，Reset 后再次写旧 token 必须无效。U33 在 level 19 的 Managed 分支则 WAITING 后 ABORT，权限/invalid/NX 不可恢复。

U34 的单/六卡运行分别核对 mailbox 身份、peer Warp 进度、正确 token 的重试结果及 Reset 后旧 token 无效。fixture 预先在 VRAM 放置数值，只验证停放与重试；数据迁移尚未参与该次恢复。[U35](35-managed-ownership-transfer.md) 在同一 token、代际和 64 KiB leaf 合同上加入真实 H2D/D2H 搬运与排他所有权交接。
