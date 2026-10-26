# 第10章：Warp Scoreboard与延迟隐藏实现

配套程序：U09；运行时使用 `UNIT=09`。

U08 已让最多四个 warp 在一个 CTA 内共享数据并经过屏障，U09 解决 Load 响应未到时的寄存器依赖问题。设备在 issue 时保存目的寄存器、lane mask 与写回值，记分牌阻止依赖指令越过响应，其他就绪 warp 则可继续 issue。实现落在 `device/tu_scoreboard.h/.c` 与 `tu_simt.h/.c`、`tu_device.c`，固定 `scoreboard_*.S` 和 `tests/units/u09.c` 通过真实 DMA→DISPATCH→D2H 路径核对数值、等待与进度。

## 前驱与新增状态

先把“在途访问”和“当前指令实际使用哪些寄存器”写成两个不同结构。pending 槽保存一个 warp 的一个 LW issue group，而 `TuInstructionUse` 是每次从真实指令字译码出的临时结果。两者分离才能在不改旧 RV32 寄存器阵列布局的前提下判断 RAW/WAW、容量与 drain；若把所有停顿都塞进一个布尔位，P1/P2 的计数边界无法定义。

<!-- tu-source unit=09 path=device/tu_scoreboard.h mode=replace part=1/1 -->
```c
#ifndef TU_SCOREBOARD_H
#define TU_SCOREBOARD_H

#include <stdbool.h>
#include <stdint.h>

#define TU_SCOREBOARD_LANES 32U
#define TU_SCOREBOARD_REGS 32U
#define TU_LOAD_LATENCY 16U

typedef struct TuPendingLoad {
    bool valid;
    uint32_t mask;
    uint32_t rd;
    uint32_t ready_cycle;
    uint32_t values[TU_SCOREBOARD_LANES];
} TuPendingLoad;

typedef struct TuInstructionUse {
    bool reads_rs1;
    bool reads_rs2;
    bool writes_rd;
    bool starts_load;
    bool drains_load;
    uint32_t rs1;
    uint32_t rs2;
    uint32_t rd;
} TuInstructionUse;

typedef enum TuScoreboardBlock {
    TU_SCOREBOARD_READY,
    TU_SCOREBOARD_DEPENDENCY,
    TU_SCOREBOARD_CAPACITY,
    TU_SCOREBOARD_DRAIN,
} TuScoreboardBlock;

TuScoreboardBlock tu_scoreboard_block(const TuPendingLoad *pending,
                                     uint32_t issue_mask,
                                     const TuInstructionUse *use);
bool tu_scoreboard_complete(TuPendingLoad *pending,
                            uint32_t regs[TU_SCOREBOARD_LANES]
                                         [TU_SCOREBOARD_REGS],
                            uint32_t cycle, uint32_t *responses);
void tu_scoreboard_issue(TuPendingLoad *pending, uint32_t issue_mask,
                         uint32_t rd, const uint32_t values[TU_SCOREBOARD_LANES],
                         uint32_t cycle);

#endif
```
<!-- /tu-source -->

`values[32]` 是 LW issue 时已经从 BAR2 取到的快照，之后即便 BAR2 内容变化也不能改变这次响应。`mask` 让同 warp 的另一条分歧路径不被错误地一概阻塞。`rd=x0` 不形成 GPR 依赖，但 pending 仍必须保留地址检查、响应和容量占用。`ready_cycle` 属于本解释器的模型时钟，不是宿主墙钟，也不会直接出现在外部 MMIO API 中。

完整实现只需三个函数，但每个都有不可省的条件顺序：先查真实依赖，才查容量/drain；到期只写回原 mask 中的非 x0 目的；issue 时保存值而非计划日后重读 BAR2。下面的 replace 块可直接写成 `device/tu_scoreboard.c`，不需链接生产内核的任务调度器。

这一段即完整的 `examples/tutorial/development/device/tu_scoreboard.c`。

<!-- tu-source unit=09 path=device/tu_scoreboard.c mode=replace part=1/1 -->
```c
#include "qemu/osdep.h"
#include "tu_scoreboard.h"

TuScoreboardBlock tu_scoreboard_block(const TuPendingLoad *pending,
                                     uint32_t issue_mask,
                                     const TuInstructionUse *use)
{
    if (!pending->valid)
        return TU_SCOREBOARD_READY;
    if ((pending->mask & issue_mask) && pending->rd &&
        ((use->reads_rs1 && use->rs1 == pending->rd) ||
         (use->reads_rs2 && use->rs2 == pending->rd) ||
         (use->writes_rd && use->rd == pending->rd)))
        return TU_SCOREBOARD_DEPENDENCY;
    if (use->starts_load)
        return TU_SCOREBOARD_CAPACITY;
    if (use->drains_load)
        return TU_SCOREBOARD_DRAIN;
    return TU_SCOREBOARD_READY;
}

bool tu_scoreboard_complete(TuPendingLoad *pending,
                            uint32_t regs[TU_SCOREBOARD_LANES]
                                         [TU_SCOREBOARD_REGS],
                            uint32_t cycle, uint32_t *responses)
{
    if (!pending->valid || pending->ready_cycle > cycle)
        return false;
    for (uint32_t lane = 0; lane < TU_SCOREBOARD_LANES; ++lane) {
        if (!(pending->mask & (1U << lane)))
            continue;
        if (pending->rd)
            regs[lane][pending->rd] = pending->values[lane];
        ++*responses;
    }
    pending->valid = false;
    return true;
}

void tu_scoreboard_issue(TuPendingLoad *pending, uint32_t issue_mask,
                         uint32_t rd, const uint32_t values[TU_SCOREBOARD_LANES],
                         uint32_t cycle)
{
    pending->valid = true;
    pending->mask = issue_mask;
    pending->rd = rd;
    pending->ready_cycle = cycle + TU_LOAD_LATENCY;
    memcpy(pending->values, values, sizeof(pending->values));
}
```
<!-- /tu-source -->

`tu_scoreboard_block` 只有在 pending 的参与 mask 与当前 mask 相交、且读写的是同一个非零目的寄存器时才报依赖。若只是新 LW 想占已满槽，返回容量而不增加 RAW/WAW 统计；BAR/EBREAK 则需要 drain。`tu_scoreboard_complete` 对 x0 仍逐 lane 增加响应数，但不写回不可变的 x0。此实现的 16 周期是显式常量，数值测试只检查状态因果，不把它当物理访存延迟。

现在给上一单元的 `TuSimtStats` 增加四个观察字段；该结构仍随每张卡当前 DISPATCH 的解释器状态清零，不是跨命令累加账本。完整头文件还修正文档注释，使它描述 U06、U07、U08 已引入的各层状态，不把旧的单公共 PC 写成整个源文件永远不变的能力。这里没有给 `GPGPUCommand` 增字段，64 字节描述符与 ring 继续沿用。

这一段即完整的 `examples/tutorial/development/device/tu_simt.h`。

<!-- tu-source unit=09 path=device/tu_simt.h mode=replace part=1/1 -->
```c
#ifndef TU_SIMT_H
#define TU_SIMT_H

#include <stdbool.h>
#include <stdint.h>
#include "../../../shared/gpgpu_abi.h"

typedef struct TuSimtStats {
    uint32_t splits;
    uint32_t full_mask_after_split;
    uint32_t issues;
    uint32_t load_completions;
    uint32_t scoreboard_waits;
    uint32_t other_warp_progress;
    uint32_t model_cycles;
} TuSimtStats;

/* U06 uses a uniform PC, U07 groups lanes by PC, and U08 schedules up to
 * four independent warps with CTA-local shared state. Stores before a fault
 * may be visible, but a failed dispatch has no success fence. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats);

#endif
```
<!-- /tu-source -->

`TuSimtStats` 保留 U07 的 split/issue 字段，并增加完成的 lane 响应数、依赖等待次数、其它 warp 前进次数和模型周期。执行入口继续把这一状态对象交给解释器，设备每次 DISPATCH 清零后才填入本次观测。`load_completions` 即使目的寄存器是 x0 也计响应，但不会凭此写回 x0。完整头文件的声明与后续 `tu_device.c` BAR0 只读映射必须一致。

四个 `u32` 都由解释器实际事件更新；`LOAD_COMPLETIONS` 的单位是 lane 响应，`MODEL_CYCLES` 是本模型的逻辑时钟。上一单元的 `splits/full_mask/issues` 没被重新命名或混成新计数，U07 的控制流断言仍可在累计镜像运行。device BAR0 的只读窗口只是公开这些字段，不能用寄存器读函数临时算一个与真实执行状态无关的数。下一节会把读取路径接到当前 QOM 卡对象。

## 解释器延迟响应

下面十段按编号拼接为完整的 `examples/tutorial/development/device/tu_simt.c`，覆盖 U08 同名文件。源码包括前驱的取指、分歧、shared、barrier 路径，也把 pending 类型、到期完成、候选选择与 LW 延迟写回放在同一解释器里。它不带入未来 FP32 逻辑，原有故障语义仍允许早期 VRAM store 局部可见。失败的 DISPATCH 仍不能发布成功 fence。

<!-- tu-source unit=09 path=device/tu_simt.c mode=replace part=1/10 -->
```c
#include "qemu/osdep.h"
#include "tu_simt.h"
#include "tu_cta.h"
#include "tu_device_abi.h"
#include "tu_scoreboard.h"

#define TU_LANES 32U
#define TU_REGS 32U
#define TU_MAX_INSTRUCTIONS 128U
#define TU_MAX_ISSUES_U05 4096U
#define TU_CSR_MHARTID 0xf14U
#define TU_WARPS (TU_STAGE >= 6 ? 4U : 1U)

typedef struct TuWarp {
    uint32_t regs[TU_LANES][TU_REGS];
    uint32_t pc[TU_LANES];
    uint32_t live_mask;
    TuPendingLoad pending;
} TuWarp;

static uint32_t tu_read_word(const uint8_t *vram, uint32_t at)
{
    return (uint32_t)vram[at] | ((uint32_t)vram[at + 1U] << 8) |
           ((uint32_t)vram[at + 2U] << 16) |
           ((uint32_t)vram[at + 3U] << 24);
}

static void tu_write_word(uint8_t *vram, uint32_t at, uint32_t word)
{
    vram[at] = (uint8_t)word;
    vram[at + 1U] = (uint8_t)(word >> 8);
    vram[at + 2U] = (uint8_t)(word >> 16);
    vram[at + 3U] = (uint8_t)(word >> 24);
}

static uint32_t tu_sext(uint32_t value, uint32_t bits)
{
    uint32_t sign = 1U << (bits - 1U);

    return (value ^ sign) - sign;
}

static bool tu_word_in_vram(uint64_t vram_size, uint32_t at)
{
    return !(at & 3U) && at <= vram_size && 4U <= vram_size - at;
}
```
<!-- /tu-source -->

`TuWarp` 增加一个 `TuPendingLoad`，将一个 warp 尚未退休的 LW 与它的寄存器/PC 状态绑在一起。小端 VRAM 字读写及取指边界函数仍保留，pending 响应不另占全卡共享数组。最多四个 warp 各有自己的槽，不能把另一个 warp 的等待误记到当前 warp。十段 `tu_simt.c` 拼接后构成完整解释器，包括前驱 CTA 和分支逻辑。

<!-- tu-source unit=09 path=device/tu_simt.c mode=replace part=2/10 -->
```c

static void tu_issue_group(const TuWarp *warp, uint32_t ready,
                           uint32_t *pc, uint32_t *mask)
{
    *pc = UINT32_MAX;
    *mask = 0;
    for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
        if ((ready & (1U << lane)) && warp->pc[lane] < *pc)
            *pc = warp->pc[lane];
    }
    for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
        if ((ready & (1U << lane)) && warp->pc[lane] == *pc)
            *mask |= 1U << lane;
    }
}

static TuInstructionUse tu_instruction_use(uint32_t ins)
{
    uint32_t opcode = ins & 0x7fU;
    uint32_t funct3 = (ins >> 12) & 7U;
    TuInstructionUse use = {
        .rs1 = (ins >> 15) & 31U,
        .rs2 = (ins >> 20) & 31U,
        .rd = (ins >> 7) & 31U,
    };
```
<!-- /tu-source -->

`tu_issue_group` 只从 ready lane 中取最小 PC，并把同 PC 的 lane 合为本次 mask，保持分歧路径调度。`tu_instruction_use` 从真实指令字抽出 rs1、rs2、rd 与 opcode/funct3，后续再标明哪些寄存器确实被读写。仅靠位段数值相同不能产生 RAW/WAW 依赖，必须结合指令用途。此函数不提交 DMA 或改变架构寄存器。

先为每个软件 warp 增添一个 pending 槽，并引入真正译码后才使用的寄存器描述。`tu_issue_group` 仍按活跃 lane 的最小 PC 选本次指令组，U07 的分歧语义不会因延迟 LW 退化成整 lane 完整串行。新的结构字段与上一节 `TuPendingLoad` 定义一一对应，没有在设备卡上放跨 dispatch 的 pending 全局数组。若从这里漏掉头文件或槽位，即便 MMIO 计数已接线，也没有可保存的响应所有权。

<!-- tu-source unit=09 path=device/tu_simt.c mode=replace part=3/10 -->
```c

    if (ins == 0x00100073U) {
        use.drains_load = true;
        return use;
    }
    switch (opcode) {
    case 0x03U: /* LW */
        use.reads_rs1 = true;
        use.writes_rd = true;
        use.starts_load = true;
        break;
    case 0x23U: /* SW */
    case 0x63U: /* branch */
        use.reads_rs1 = true;
        use.reads_rs2 = true;
        break;
    case 0x13U: /* immediate integer operation */
        use.reads_rs1 = true;
        use.writes_rd = true;
        break;
    case 0x33U: /* register integer operation */
        use.reads_rs1 = true;
        use.reads_rs2 = true;
        use.writes_rd = true;
        break;
    case 0x2bU:
        if (funct3 == TU_GPU_FUNCT3_BARRIER) {
            use.drains_load = true;
        } else if (funct3 == TU_GPU_FUNCT3_LDS_W) {
            use.reads_rs1 = true;
            use.writes_rd = true;
        } else if (funct3 == TU_GPU_FUNCT3_STS_W) {
            use.reads_rs1 = true;
            use.reads_rs2 = true;
        }
        break;
    case 0x6fU: /* JAL */
    case 0x73U: /* CSRRS */
        use.writes_rd = true;
        break;
    }
    return use;
}
```
<!-- /tu-source -->

`EBREAK` 要等同 warp 的 pending load 排空，LW 则声明读 rs1、未来写 rd 并占 pending 槽。SW 与 branch 真正读两个源；立即数运算只读 rs1，R 型运算读两个源。BAR 同样是 drain 点，LDS.W/STS.W 则按共享指令的真实寄存器用途标记。该用途描述供 scoreboard 阻塞判断，不会把非法 opcode 自动变为可执行指令。

<!-- tu-source unit=09 path=device/tu_simt.c mode=replace part=4/10 -->
```c

/* Issue the minimum active PC group once, with private registers per lane.
 * A bad lane may leave earlier stores visible, but never a done fence. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats)
{
    TuWarp warps[TU_WARPS] = {0};
    TuCta cta;
    bool split_seen[TU_WARPS] = {false};
    uint32_t budget = TU_STAGE >= 5 ? TU_MAX_ISSUES_U05 : TU_MAX_INSTRUCTIONS;
    uint32_t warp_count, next_warp = 0;

    if (!vram || !command || !stats ||
        command->version != GPGPU_CMD_VERSION ||
        command->opcode != GPGPU_CMD_DISPATCH || command->flags ||
        command->grid_dim[0] != 1U || command->grid_dim[1] != 1U ||
        command->grid_dim[2] != 1U ||
        command->block_dim[1] != 1U || command->block_dim[2] != 1U ||
        command->kernel_addr > UINT32_MAX ||
        command->kernel_args > UINT32_MAX ||
        (command->kernel_addr & 3U) || (command->kernel_args & 3U))
        return false;
    if (command->block_dim[0] < TU_LANES ||
        command->block_dim[0] > TU_LANES * TU_WARPS ||
        (command->block_dim[0] % TU_LANES) ||
        command->shared_mem_size > TU_CTA_SHARED_BYTES)
        return false;
    warp_count = command->block_dim[0] / TU_LANES;
    tu_cta_init(&cta, command->shared_mem_size, warp_count);
    for (uint32_t warp = 0; warp < warp_count; ++warp) {
        warps[warp].live_mask = UINT32_MAX;
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            warps[warp].pc[lane] = (uint32_t)command->kernel_addr;
            warps[warp].regs[lane][10] = (uint32_t)command->kernel_args;
        }
    }

    for (uint32_t step = 0; step < budget; ) {
        uint32_t ins, opcode, rd, rs1, rs2, funct3, funct7, next_pc;
        uint32_t pc = UINT32_MAX, issue_mask = 0;
        uint32_t imm = 0;
        uint32_t selected = warp_count, ready_mask = 0;
        TuWarp *warp;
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
```
<!-- /tu-source -->

`tu_simt_execute` 仍验证 grid1、block32..128、shared≤4096，并为本次 CTA 初始化 warp 与共享数组。每轮先让所有到期 pending 响应完成，依据 `model_cycles` 决定写回时机，再找下一次可 issue 的组。最早的 `ready_cycle` 用于没有可运行 warp 时推进模型时间。响应完成先于依赖检查，保证刚到期的值可用于本轮指令。

第一段译码规则把 EBREAK 标为 drain，把 LW 标为读取地址寄存器、将来写目的寄存器。SW 和分支读取两个真实源；I 型运算只读取 rs1，不把立即数高位误当 rs2。此处只描述整数 GPR 依赖，尚未加入 U10 的浮点寄存器与搬运指令。因而记分牌比较的是指令用途，而不是机械比较三个碰巧重合的位段。

<!-- tu-source unit=09 path=device/tu_simt.c mode=replace part=5/10 -->
```c

        for (uint32_t attempt = 0; attempt < warp_count; ++attempt) {
            uint32_t candidate = (next_warp + attempt) % warp_count;
            uint32_t ready = warps[candidate].live_mask;
            ready &= ~cta.arrived[candidate];
            if (!ready)
                continue;
            uint32_t candidate_pc, candidate_mask;
            TuScoreboardBlock block = TU_SCOREBOARD_READY;

            tu_issue_group(&warps[candidate], ready,
                           &candidate_pc, &candidate_mask);
            if (tu_word_in_vram(vram_size, candidate_pc)) {
                uint32_t candidate_ins = tu_read_word(vram, candidate_pc);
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
        }
        if (selected == warp_count) {
            if (next_ready_cycle != UINT32_MAX) {
                stats->model_cycles = next_ready_cycle;
                continue;
            }
            for (uint32_t peer = 0; peer < warp_count; ++peer) {
                if (warps[peer].live_mask)
                    return false;
            }
            if (tu_cta_has_waiters(&cta))
                return false;
            return true;
        }
        warp = &warps[selected];
        next_warp = (selected + 1U) % warp_count;
        for (uint32_t peer = 0; peer < warp_count; ++peer) {
            if (peer != selected && blocked_dependency[peer]) {
                ++stats->other_warp_progress;
                break;
            }
        }
        ++stats->model_cycles;
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            if ((ready_mask & (1U << lane)) && warp->pc[lane] < pc)
                pc = warp->pc[lane];
        }
```
<!-- /tu-source -->

调度器遍历可运行 warp，先用最小 PC group 与用途表询问该 warp 的 pending 槽。只有真实寄存器依赖阻塞才增加 `scoreboard_waits`；其它 warp 可被选择并使 `other_warp_progress` 增长。若没有可 issue 组但有 pending 响应，就直接前进到最早 ready cycle，而非误报死锁。无 pending 时仍有 live lane 或屏障等待则返回故障，全部清空才成功。

<!-- tu-source unit=09 path=device/tu_simt.c mode=replace part=6/10 -->
```c
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            if ((ready_mask & (1U << lane)) && warp->pc[lane] == pc)
                issue_mask |= 1U << lane;
        }
        if (!tu_word_in_vram(vram_size, pc))
            return false;
        ++step;
        stats->issues++;
        if (split_seen[selected] && issue_mask == UINT32_MAX)
            stats->full_mask_after_split++;
        ins = tu_read_word(vram, pc);
        opcode = ins & 0x7fU;
        rd = (ins >> 7) & 31U;
        funct3 = (ins >> 12) & 7U;
        rs1 = (ins >> 15) & 31U;
        rs2 = (ins >> 20) & 31U;
        funct7 = ins >> 25;
        next_pc = pc + 4U;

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
<!-- /tu-source -->

选中的 warp 仍按当前最小 PC 形成 issue mask，取指地址有效后才增加指令 issue 与逻辑周期。`EBREAK` 仅清本组活跃位，随后继续选择其它 warp。LW/SW、立即数与 custom shared 编码沿用 U06–U08 的合法子集。scoreboard 只改变何时使用已读结果，不放宽坏编码或越界访问。

第二段译码规则继续列出 R 型、自定义 shared、JAL 和 CSRRS 的读写集合。BAR 需要先 drain 同 warp 的 pending LW，LDS.W/STS.W 仍由 U08 的同位置 CTA 规则执行。`TuInstructionUse` 只在当前译码后短暂存在，不是复制一份架构寄存器文件。未列入子集的编码仍走原解释器非法路径，不能让这张用途表把非法指令变合法。

<!-- tu-source unit=09 path=device/tu_simt.c mode=replace part=7/10 -->
```c
            break;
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
        if (opcode == 0x03U) {
            uint32_t values[TU_LANES] = {0};

            /* Check each lane before sampling its local value; only a fully
             * valid group publishes pending architectural load state. */
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                uint32_t at;
```
<!-- /tu-source -->

B-type 与 JAL 保留偏移恢复和目标对齐检查，CSRRS 仍只允许模型的 `mhartid`。BAR 在该组 PC 后移后登记 CTA 到达，等待者不能再被选中。LW 进入专用路径，先逐 lane 验证地址并暂存数值，再决定是否发布 pending 状态。这个顺序防止前几 lane 的有效读使一个含越界 lane 的组部分占用槽。

<!-- tu-source unit=09 path=device/tu_simt.c mode=replace part=8/10 -->
```c

                if (!(issue_mask & (1U << lane)))
                    continue;
                at = warp->regs[lane][rs1] + imm;
                if (!tu_word_in_vram(vram_size, at))
                    return false;
                values[lane] = tu_read_word(vram, at);
            }
            tu_scoreboard_issue(&warp->pending, issue_mask, rd, values,
                                stats->model_cycles);
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                if (issue_mask & (1U << lane))
                    warp->pc[lane] = next_pc;
            }
            continue;
        }

        bool taken_seen = false, not_taken_seen = false;
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            uint32_t *r;
            uint32_t value = 0;
            bool taken = false;

            if (!(issue_mask & (1U << lane)))
                continue;
            r = warp->regs[lane];

            switch (opcode) {
            case 0x03U: { /* LW */
                uint32_t at = r[rs1] + imm;

                if (!tu_word_in_vram(vram_size, at))
                    return false;
                value = tu_read_word(vram, at);
                break;
            }
            case 0x23U: { /* SW */
                uint32_t at = r[rs1] + imm;

                if (!tu_word_in_vram(vram_size, at))
                    return false;
                tu_write_word(vram, at, r[rs2]);
                break;
            }
            case TU_GPU_OPCODE_CUSTOM1: {
                uint32_t at = r[rs1] + imm;

                if (funct3 == TU_GPU_FUNCT3_LDS_W) {
                    if (!tu_cta_load(&cta, at, &value))
                        return false;
                } else if (!tu_cta_store(&cta, at, r[rs2])) {
                    return false;
                }
                break;
            }
```
<!-- /tu-source -->

全部参与 lane 的 LW 地址有效后，`tu_scoreboard_issue` 一次性安装 mask、目的寄存器和各 lane 的读值。各 lane PC 先前进，但寄存器值要等到模型周期到期才写回。普通 SW 和 shared 指令仍在当前 issue 执行并作各自范围检查。错误返回允许较早存储已可见，却不发布本次 DISPATCH 的成功 fence。

调度循环先在当前模型周期退休所有到期响应，再扫描每个有 ready lane 的 warp。真正因 RAW/WAW 阻塞的 warp 才增加 `scoreboard_waits`；容量和 drain 有待完成响应却不是该统计的同义词。若本轮没有可 issue 的 warp，但仍有在途响应，时钟跳到最早 `ready_cycle` 后重试，而非让 QEMU 忙等十六次空循环。其它 warp 真正 issue 时，才可根据同轮被依赖挡住的 peer 记一次前进。

<!-- tu-source unit=09 path=device/tu_simt.c mode=replace part=9/10 -->
```c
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
                value = (selected << TU_GPU_CTA_WARP_SHIFT) | lane;
                break;
            }
            if (opcode != 0x23U && opcode != 0x63U &&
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
    }
    for (uint32_t warp = 0; warp < warp_count; ++warp) {
        if (warps[warp].live_mask)
            return false;
    }
```
<!-- /tu-source -->

非 LW 的整数、分支及 `mhartid` 结果仍按当前 issue mask 写每 lane 寄存器，x0 永远保持零。分支 taken/not-taken 只更新本 lane 的 PC，两种结果同轮出现才计 split。循环预算耗尽或仍有 live warp 时返回失败。pending 响应虽延迟，不能以一个 warp 先退出替代整个 CTA 的完成条件。

<!-- tu-source unit=09 path=device/tu_simt.c mode=replace part=10/10 -->
```c
    if (tu_cta_has_waiters(&cta))
        return false;
    for (uint32_t peer = 0; peer < warp_count; ++peer) {
        if (warps[peer].pending.valid)
            return false;
    }
    return true;
}
```
<!-- /tu-source -->

解释器最后同时检查 CTA barrier 等待位和各 Warp 的 pending 槽。即使所有 lane 已退出，只要 load 仍待完成就不能返回成功。到期完成函数在实际退休时更新 lane 响应数；全部 pending 清空且程序结束后返回 `true`，设备 ring 才更新 seqno 与 IRQ。这里的延迟单位是 U09 的软件模型周期，由固定参数和事件次序定义。

最后两处分别把 LW 改为逐 lane 校验地址并暂存读值，整组有效后才安装 pending，再把成功条件收紧到所有 pending 清空。这样迟到响应无法覆盖后来 WAW 的写入，BAR/EBREAK 也须等所属 warp 的在途 Load 完成。到期响应包含 `rd=x0` 的 lane 数，但保持 x0 零值；故障时返回 false 且旧成功 fence 保持。16 周期是解释器对每次 LW 响应使用的确定性模型延迟。

内核侧仍通过 本页链的 `development/kernel/dispatch.c` 构造 64 字节 `GPGPUCommand`，用 U03 ring 的 64 位 seqno 提交。参数、代码和输入先经 PCI DMA 写入 BAR2；解释器中的 LW 则读取 BAR2 中的 GPU 程序数据，这两种“读”不共用同一个完成统计。U09 新增 pending LW 和记分牌后，设备只有在所有 warp 退出且 pending 响应均完成时才更新 `COMPLETED_SEQ` 与 KERNEL_DONE。若解码、地址或执行过程失败，保留已经发生的局部写入可能性，但不能误发布成功 fence。

| 对象 | 何时建立 | 谁拥有、何时清理 |
|---|---|---|
| `TuRing` | 本卡初始化时 | 内核持有；测试结束逐卡 reset |
| DMA staging 页 | 正向/负例开始前 | RVOS 内核；所有 ring reset 确认后释放 |
| `TuWarp` 寄存器/PC | 每次 DISPATCH | 设备解释器；本次执行结束即失效 |
| pending LW 快照 | LW 真正 issue 时 | 当前 warp；完成或 fault/reset 时消失 |
| register scoreboard | LW 尚未写回时 | 当前 warp 的目标寄存器/lane mask |
| BAR0 四个 U09 计数 | 每次 DISPATCH 清零 | 设备公开只读，reset 也清零 |

每 warp 最多一组 pending LW，所以“再来一条 LW”即使不读前一条目的寄存器，也可能因容量限制暂缓。这个容量等待不算 RAW/WAW，不能混进 `SCOREBOARD_WAITS`。一个待完成响应要保存本次 issue 的 lane mask、目的寄存器、每个 lane 已读取的 32 位值和 ready_cycle；否则等十六个模型周期后重读 BAR2，会把其间的写入错当成原 LW 的结果。`LW x0` 仍检查有效地址并产生真实响应，只是不把返回值写入寄存器，也不占 GPR 依赖位。

## 只读统计与事件

现有 `device/tu_device.c` 已在每次 DISPATCH 前清空 `simt_stats`，reset 也会清掉该对象；同环 DMA 不触发这一步。只需把四个已定义的私有 BAR0 偏移接到读寄存器分支，避免实现一套与解释器字段脱节的第二计数器。写这些地址仍不构成可配置 API，能力位继续为零。

下面十段仅展示 U09 设备观察口接线；旧片段缺 U04/U05 IOMMU 继承，不能拼接覆盖累计 `tu_device.c`。可重放的完整文件见章末下载。

> **旧版设备接线示意 1/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c
/* Cumulative endpoint: only the stage-selected subset is implemented. */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_ids.h"
#include "qom/object.h"
#include "../../../shared/gpgpu_abi.h"
#include "tu_simt.h"
#include "tu_device_abi.h"


#define TYPE_TU_DEVICE "tu-device"
#define TU_BAR0_SIZE (1U << 20)
#define TU_BAR2_SIZE (4ULL << 30)
#define TU_BAR4_SIZE (1U << 16)
#define TU_STAGE_VERSION (0x54550000U | TU_STAGE)
#define TU_GUEST_RAM_BASE 0x80200000ULL
#define TU_GUEST_RAM_END (TU_GUEST_RAM_BASE + 128ULL * 1024 * 1024)
#define TU_DMA_PAGE 4096U

OBJECT_DECLARE_SIMPLE_TYPE(TuDeviceState, TU_DEVICE)

struct TuDeviceState {
    PCIDevice parent_obj;
    MemoryRegion control;
    MemoryRegion vram;
    MemoryRegion doorbell;
    uint32_t unsupported_writes;
    QEMUBH *ring_bh;
    uint8_t *vram_ptr;
    uint64_t ring_base;
    uint64_t completed_seq;
    uint64_t fault_seq;
    uint64_t last_seq;
    uint32_t ring_size;
    uint32_t ring_head;
    uint32_t ring_tail;
    uint32_t ring_ctrl;
    uint32_t irq_enable;
    uint32_t irq_status;
    uint32_t error_status;
    uint32_t reset_generation;
    bool ring_faulted;
    uint8_t dma_page[TU_DMA_PAGE];
    TuSimtStats simt_stats;
};
```

`TuDeviceState` 每卡保存一份 `TuSimtStats`，现在包含 U09 的四个观察字段，仍和 ring/IRQ/VRAM 状态同属该 PCI 实例。BAR0、BAR2、BAR4 分别提供控制、显存与 doorbell；单页 DMA 缓冲属于设备传输暂存。新增统计来自真正的解释器运行，不由 MMIO 读函数临时推算。不同卡不会共用同一 pending 槽或计数。

> **旧版设备接线示意 2/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c

static void tu_update_intx(TuDeviceState *card)
{
    if (card->irq_status & card->irq_enable) {
        pci_irq_assert(PCI_DEVICE(card));
    } else {
        pci_irq_deassert(PCI_DEVICE(card));
    }
}

static void tu_fault(TuDeviceState *card, uint32_t error, uint64_t seqno)
{
    card->error_status |= error;
    card->fault_seq = seqno;
    card->ring_faulted = true;
    card->irq_status |= GPGPU_IRQ_ERROR;
    tu_update_intx(card);
}

static bool tu_ring_configured(const TuDeviceState *card)
{
    uint64_t bytes = (uint64_t)card->ring_size * GPGPU_CMD_SIZE;

    return (card->ring_ctrl & GPGPU_RING_ENABLE) &&
           card->ring_size >= GPGPU_RING_MIN_ENTRIES &&
           card->ring_size <= GPGPU_RING_MAX_ENTRIES &&
           !(card->ring_size & (card->ring_size - 1U)) &&
           !(card->ring_base & (GPGPU_CMD_SIZE - 1U)) &&
           card->ring_base <= TU_BAR2_SIZE &&
           bytes <= TU_BAR2_SIZE - card->ring_base;
}
```

`tu_update_intx` 依据锁存 IRQ 与使能位交集更新 PCI 电平，ACK 后可撤销中断。`tu_fault` 累积错误、写故障序号并停止 ring；该阶段不保证第一故障元数据不被后来非法写覆盖。`tu_ring_configured` 拒未启用、非幂二、未对齐或超出 BAR2 的 ring。scoreboard 逻辑只有在合法 DISPATCH 命令进入解释器后才运行。

> **旧版设备接线示意 3/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c

static bool tu_dma_command(TuDeviceState *card, const GPGPUCommand *command)
{
    uint64_t guest = command->kernel_addr;
    uint64_t offset = command->kernel_args;
    uint32_t bytes = command->grid_dim[0];
    uint32_t flags = command->flags;
    MemTxResult result;

    if (command->version != GPGPU_CMD_VERSION ||
        command->opcode != GPGPU_CMD_DMA ||
        command->seqno <= card->last_seq ||
        (flags & ~GPGPU_CMD_FLAG_DMA_FROM_VRAM) ||
        command->grid_dim[1] || command->grid_dim[2] ||
        command->block_dim[0] || command->block_dim[1] ||
        command->block_dim[2] || command->shared_mem_size ||
        !bytes || bytes > TU_DMA_PAGE ||
        guest < TU_GUEST_RAM_BASE || guest >= TU_GUEST_RAM_END ||
        bytes > TU_GUEST_RAM_END - guest ||
        bytes > TU_DMA_PAGE - (guest & (TU_DMA_PAGE - 1U)) ||
        offset > TU_BAR2_SIZE || bytes > TU_BAR2_SIZE - offset ||
        (offset < card->ring_base +
                  (uint64_t)card->ring_size * GPGPU_CMD_SIZE &&
         offset + bytes > card->ring_base) ||
        !(pci_get_word(PCI_DEVICE(card)->config + PCI_COMMAND) &
          PCI_COMMAND_MASTER)) {
        return false;
    }
    if (flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM) {
        memcpy(card->dma_page, card->vram_ptr + offset, bytes);
        result = pci_dma_write(PCI_DEVICE(card), guest, card->dma_page, bytes);
    } else {
        result = pci_dma_read(PCI_DEVICE(card), guest, card->dma_page, bytes);
        if (result == MEMTX_OK) {
            memcpy(card->vram_ptr + offset, card->dma_page, bytes);
        }
    }
    return result == MEMTX_OK;
}

static void tu_ring_tick(void *opaque)
{
    TuDeviceState *card = opaque;

    if (card->ring_faulted || !tu_ring_configured(card) ||
        (uint32_t)(card->ring_tail - card->ring_head) >
            card->ring_size) {
        if (!card->ring_faulted) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
        }
        return;
    }
```

`tu_dma_command` 仍检查 descriptor 版本/序号、单页 guest RAM、VRAM offset 与 PCI bus-master 许可。H2D/D2H 经 4 KiB 暂存页调用真实 `pci_dma_read/write`，总线失败返回 false。随后的 ring 入口在错误锁存或配置失效时不继续读 descriptor。U09 延迟的是解释器内的 LW 寄存器响应，不是 PCI DMA 描述符的完成。

> **旧版设备接线示意 4/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c
    while (card->ring_head != card->ring_tail) {
        GPGPUCommand command;
        uint64_t at = card->ring_base +
                      (card->ring_head & (card->ring_size - 1U)) *
                      GPGPU_CMD_SIZE;

        memcpy(&command, card->vram_ptr + at, sizeof(command));
        card->ring_head++;
        if (command.version != GPGPU_CMD_VERSION ||
            command.seqno <= card->last_seq) {
            tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
            return;
        }
        if (command.opcode == GPGPU_CMD_DISPATCH) {
            memset(&card->simt_stats, 0, sizeof(card->simt_stats));
            if (!tu_simt_execute(card->vram_ptr, TU_BAR2_SIZE, &command,
                                 &card->simt_stats)) {
                tu_fault(card, GPGPU_ERR_KERNEL_FAULT, command.seqno);
                return;
            }
            card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
        } else
        if (command.opcode == GPGPU_CMD_DMA) {
            if (!tu_dma_command(card, &command)) {
                tu_fault(card, GPGPU_ERR_DMA_FAULT, command.seqno);
                return;
            }
            card->irq_status |= GPGPU_IRQ_DMA_DONE;
        } else {
            tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
            return;
        }
        card->last_seq = command.seqno;
        card->completed_seq = command.seqno;
        tu_update_intx(card);
    }
}
```

`tu_ring_tick` 从本卡 BAR2 ring 取下一描述符，先核版本与递增 seqno。DISPATCH 前清整块 `simt_stats`，解释器成功才锁存 KERNEL_DONE；失败记 KERNEL_FAULT 并停止。DMA 路径继续用 PCI 总线事务，未知 opcode 记 INVALID_CMD。只有成功命令更新 completed_seq，因此固定测试可把只读统计与对应 fence 关联。

> **旧版设备接线示意 5/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c

static void tu_reset(TuDeviceState *card)
{
    qemu_bh_cancel(card->ring_bh);
    card->ring_base = 0;
    card->ring_size = 0;
    card->ring_head = 0;
    card->ring_tail = 0;
    card->ring_ctrl = 0;
    card->completed_seq = 0;
    card->fault_seq = 0;
    card->last_seq = 0;
    card->irq_status = 0;
    card->irq_enable = 0;
    card->error_status = 0;
    card->ring_faulted = false;
    memset(&card->simt_stats, 0, sizeof(card->simt_stats));
    card->reset_generation++;
    tu_update_intx(card);
}
```

`tu_reset` 取消已排队 bottom half，清 ring、IRQ、错误、序号及全部 SIMT 计数，再把 reset_generation 前进一步。重新计算 INTx 后，旧 IRQ 不能冒作新设备代的完成通知。VRAM 并未由此逐字清空，固定测试仍需明确上传代码/输入。pending LW 属于单次解释器栈状态，不能跨本次 DISPATCH 保存。

> **旧版设备接线示意 6/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c

static uint64_t tu_control_read(void *opaque, hwaddr address, unsigned size)
{
    TuDeviceState *card = opaque;

    (void)size;
    switch (address) {
    case GPGPU_REG_DEV_ID:
        return GPGPU_DEV_ID_VALUE;
    case GPGPU_REG_DEV_VERSION:
        return TU_STAGE_VERSION;
    case GPGPU_REG_DEV_CAPS:
        return 0; /* No extension capability bits are defined for these stages. */
    case GPGPU_REG_VRAM_SIZE_LO:
        return (uint32_t)TU_BAR2_SIZE;
    case GPGPU_REG_VRAM_SIZE_HI:
        return (uint32_t)(TU_BAR2_SIZE >> 32);
    case GPGPU_REG_ERROR_STATUS:
        return card->error_status;
    case GPGPU_REG_GLOBAL_STATUS:
        return card->ring_faulted ? GPGPU_STATUS_ERROR : GPGPU_STATUS_READY;
    case GPGPU_REG_IRQ_ENABLE:
        return card->irq_enable;
    case GPGPU_REG_IRQ_STATUS:
        return card->irq_status;
    case GPGPU_REG_RING_BASE_LO:
        return (uint32_t)card->ring_base;
    case GPGPU_REG_RING_BASE_HI:
        return (uint32_t)(card->ring_base >> 32);
    case GPGPU_REG_RING_SIZE:
        return card->ring_size;
    case GPGPU_REG_RING_HEAD:
        return card->ring_head;
    case GPGPU_REG_RING_TAIL:
        return card->ring_tail;
    case GPGPU_REG_RING_CTRL:
        return card->ring_ctrl;
    case GPGPU_REG_COMPLETED_SEQ_LO:
        return (uint32_t)card->completed_seq;
    case GPGPU_REG_COMPLETED_SEQ_HI:
        return (uint32_t)(card->completed_seq >> 32);
    case GPGPU_REG_FAULT_SEQ_LO:
        return (uint32_t)card->fault_seq;
    case GPGPU_REG_FAULT_SEQ_HI:
        return (uint32_t)(card->fault_seq >> 32);
    case GPGPU_REG_RESET_GENERATION:
        return card->reset_generation;
    case TU_REG_SIMT_SPLITS:
        return card->simt_stats.splits;
    case TU_REG_SIMT_FULL_MASK_AFTER_SPLIT:
        return card->simt_stats.full_mask_after_split;
    case TU_REG_SIMT_ISSUES:
        return card->simt_stats.issues;
    case TU_REG_LOAD_COMPLETIONS:
        return card->simt_stats.load_completions;
```

`tu_control_read` 返回设备身份、ring、IRQ、错误及完成/故障序号，并保留 U07 的三个 SIMT 统计口。U09 的 `LOAD_COMPLETIONS` 等地址从本卡 `simt_stats` 读取，而不是让 guest 根据等待时间猜测。读寄存器不能推动 pending load；解释器已经在对应 DISPATCH 中处理它。未知地址仍返回零，完成判断应另看 seqno 与错误位。

> **旧版设备接线示意 7/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c
    case TU_REG_SCOREBOARD_WAITS:
        return card->simt_stats.scoreboard_waits;
    case TU_REG_OTHER_WARP_PROGRESS:
        return card->simt_stats.other_warp_progress;
    case TU_REG_MODEL_CYCLES:
        return card->simt_stats.model_cycles;
    default:
        return 0;
    }
}

static void tu_control_write(void *opaque, hwaddr address,
                             uint64_t value, unsigned size)
{
    TuDeviceState *card = opaque;
    uint32_t word = value;

    (void)size;
    switch (address) {
    case GPGPU_REG_GLOBAL_CTRL:
        if (word & GPGPU_CTRL_RESET) {
            tu_reset(card);
        }
        break;
    case GPGPU_REG_IRQ_ENABLE:
        card->irq_enable = word & (GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_ERROR
                                   | GPGPU_IRQ_KERNEL_DONE
                                   );
        tu_update_intx(card);
        break;
    case GPGPU_REG_IRQ_ACK:
        card->irq_status &= ~word;
        tu_update_intx(card);
        break;
    case GPGPU_REG_RING_BASE_LO:
        if ((card->ring_ctrl & GPGPU_RING_ENABLE) &&
            (uint32_t)card->ring_base != word) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
        card->ring_base = (card->ring_base & 0xffffffff00000000ULL) | word;
        break;
    case GPGPU_REG_RING_BASE_HI:
        if ((card->ring_ctrl & GPGPU_RING_ENABLE) &&
            (uint32_t)(card->ring_base >> 32) != word) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
```

BAR0 增加 `SCOREBOARD_WAITS`、`OTHER_WARP_PROGRESS` 和 `MODEL_CYCLES` 的只读返回值，与前段 LOAD_COMPLETIONS 拼成四个观测点。写分支仍只处理 RESET、IRQ_ENABLE/ACK 和 ring 配置，guest 不能把等待计数直接写大。若 ring base 在启用后被改动，写路径记 RING_FAULT。统计值属于当前命令，固定测试需在其 fence 后、下一次 DISPATCH 前读取。

> **旧版设备接线示意 8/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c
        card->ring_base = (card->ring_base & 0xffffffffULL) |
                          ((uint64_t)word << 32);
        break;
    case GPGPU_REG_RING_SIZE:
        if ((card->ring_ctrl & GPGPU_RING_ENABLE) &&
            card->ring_size != word) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
        card->ring_size = word;
        break;
    case GPGPU_REG_RING_TAIL:
        if (!tu_ring_configured(card) ||
            (uint32_t)(card->ring_tail - card->ring_head) >
                card->ring_size ||
            (uint32_t)(word - card->ring_tail) > 0x7fffffffU ||
            (uint32_t)(word - card->ring_tail) >
                card->ring_size -
                (uint32_t)(card->ring_tail - card->ring_head)) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
        card->ring_tail = word;
        break;
    case GPGPU_REG_RING_CTRL:
        if ((card->ring_ctrl & GPGPU_RING_ENABLE) &&
            word != card->ring_ctrl) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
        card->ring_ctrl = word & GPGPU_RING_ENABLE;
        break;
    default:
        tu_fault(card, GPGPU_ERR_INVALID_CMD, 0);
        break;
    }
}

static void tu_doorbell_write(void *opaque, hwaddr address,
                              uint64_t value, unsigned size)
{
    TuDeviceState *card = opaque;

    if (address || size != 4 || value != 1 ||
        !tu_ring_configured(card) || card->ring_faulted ||
        (uint32_t)(card->ring_tail - card->ring_head) > card->ring_size) {
        tu_fault(card, GPGPU_ERR_RING_FAULT | GPGPU_ERR_INVALID_CMD, 0);
        return;
    }
    qemu_bh_schedule(card->ring_bh);
}
```

`RING_TAIL` 写入要同时满足已配置 ring、现有队列长度与新增数不超过容量；不合法写入记 RING_FAULT。BAR4 doorbell 仅接受 offset0 的 32 位1，且 ring 未 fault，才安排 bottom half。BAR0 的 `MemoryRegionOps` 把访问宽度固定为四字节。新增只读统计未给原本写通道开例外。

> **旧版设备接线示意 9/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c


static const MemoryRegionOps tu_control_ops = {
    .read = tu_control_read,
    .write = tu_control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t tu_unbacked_read(void *opaque, hwaddr address, unsigned size)
{
    (void)opaque;
    (void)address;
    (void)size;
    return 0;
}

static const MemoryRegionOps tu_doorbell_ops = {
    .read = tu_unbacked_read,
    .write = tu_doorbell_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void tu_device_realize(PCIDevice *pdev, Error **errp)
{
    TuDeviceState *card = TU_DEVICE(pdev);

    memory_region_init_io(&card->control, OBJECT(card), &tu_control_ops,
                          card, "tu-control", TU_BAR0_SIZE);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &card->control);

    /* QEMU allocates sparse/lazy RAM; do not memset the 4 GiB BAR. */
    if (!memory_region_init_ram(&card->vram, OBJECT(card), "tu-vram",
                                TU_BAR2_SIZE, errp)) {
        return;
    }
    card->vram_ptr = memory_region_get_ram_ptr(&card->vram);
    card->ring_bh = qemu_bh_new(tu_ring_tick, card);
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH, &card->vram);

    memory_region_init_io(&card->doorbell, OBJECT(card), &tu_doorbell_ops,
                          card, "tu-doorbell", TU_BAR4_SIZE);
    pci_register_bar(pdev, 4, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &card->doorbell);
    pdev->config[PCI_INTERRUPT_PIN] = 1;
}
```

`tu_device_realize` 注册 BAR0 控制区、稀疏 BAR2 RAM 和 BAR4 doorbell，并在 VRAM 初始化后创建 ring bottom half。空读 doorbell 返回零；设备退出取消/删除 BH 并撤销 PCI INTx。若 BAR2 RAM 初始化失败，realize 返回错误而不继续发布无后备显存的设备。scoreboard 状态随每次命令在解释器创建，不需要这里另外分配全卡响应队列。

> **旧版设备接线示意 10/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c

static void tu_device_exit(PCIDevice *pdev)
{
    TuDeviceState *card = TU_DEVICE(pdev);

    qemu_bh_cancel(card->ring_bh);
    qemu_bh_delete(card->ring_bh);
    card->ring_bh = NULL;
    pci_irq_deassert(pdev);
}

static void tu_device_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *pci = PCI_DEVICE_CLASS(klass);
    DeviceClass *device = DEVICE_CLASS(klass);

    (void)data;
    pci->realize = tu_device_realize;
    pci->exit = tu_device_exit;
    pci->vendor_id = GPGPU_VENDOR_ID;
    pci->device_id = GPGPU_DEVICE_ID;
    pci->revision = 1;
    pci->class_id = PCI_CLASS_DISPLAY_3D;
    device->desc = "RVOS staged development GPGPU endpoint";
}

static const TypeInfo tu_device_type = {
    .name = TYPE_TU_DEVICE,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(TuDeviceState),
    .class_init = tu_device_class_init,
    .interfaces = (InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void tu_device_register(void)
{
    type_register_static(&tu_device_type);
}

type_init(tu_device_register)
```

PCI 设备类把 realize/exit、vendor/device ID 和 3D 显示类别绑定到 `tu-device` QOM 类型。`type_init` 完成设备类型注册，多个实例各自拥有先前的 MMIO、VRAM 与统计状态。U09 的计数口因此是每卡私有观察点，不是六卡共用的主机静态值；包含 IOMMU 继承的完整文件在章末侧车中。

QEMU 读 BAR0 返回的是本卡 `TuDeviceState` 的当前字段，六卡不会共享一个静态全局计数。固定测试在成功 fence 后、D2H 前读这些寄存器；因为复制命令不清 SIMT 统计，D2H 后理论上也应保持，但读在前面更容易确定归属。若解释器失败，fault seq 和完成水位仍按 U03 规则区分，不允许“某计数大于零”就把失败当 PASS。下面的统计表与固定数值一起检查事件口径。

`support/tu_device_abi.h` 将四个 U09 私有 BAR0 地址放在现有 1 MiB 控制窗口内，和 U07 计数相邻但不改生产 ABI capability 位。每次 DISPATCH 开始与 reset 都将它们清零；同 ring 的 H2D/D2H DMA 保留本次 SIMT 统计，使固定测试在 D2H 后仍可读取这次 GPU 执行状态。统计通过 MMIO 读取，先用 `mmio_acquire()`，取得 fence 成功后的当前状态。测试联合检查逐 lane 数值、完成计数与延迟路径计数。

| BAR0 偏移 | 名称 | 计数口径与适用范围 |
|---:|---|---|
| `0xF000C` | `LOAD_COMPLETIONS` | 已完成的 lane 级 LW 响应，含 rd=x0；不是指令数 |
| `0xF0010` | `SCOREBOARD_WAITS` | 实际观察到 RAW/WAW 的模型周期、每 warp 每周期最多加一；不是所有空闲周期 |
| `0xF0014` | `OTHER_WARP_PROGRESS` | 至少另一 warp 真因 RAW/WAW 等待时，本 warp 的真实 issue 数 |
| `0xF0018` | `MODEL_CYCLES` | issue +1；全无 ready 且有 pending 时跳至最早完成周期 |

如果一个周期没有可运行 warp，但仍有 pending，解释器应直接跳到最早 `ready_cycle`，先处理到期响应再继续选择 warp。跳过的空闲周期计入 `MODEL_CYCLES` 的时间推进，却不凭空补算 `SCOREBOARD_WAITS`；后者只记录确实观察过的依赖等待。`OTHER_WARP_PROGRESS>0` 只说明存在按本模型定义的跨 warp 有效前进，不能换算物理 GPU 的 latency hiding 倍率或吞吐。固定测试只要求 `MODEL_CYCLES>=ISSUES` 且有界，不硬编码某一调度实现的精确周期数。

### DISPATCH计数时点

设备在收到下一条 DISPATCH 时清空 U07/U09 的本次解释器统计，然后在指令 issue、依赖观察或 Load 完成的实际事件上递增相应字段。命令环里的 DMA 仍会推进 ring seqno，却不属于 SIMT 解释器，所以不应把 `LOAD_COMPLETIONS` 当成 H2D/D2H 的拷贝字节数。成功完成后，`tu_ring_tick` 先置 KERNEL_DONE 原因，再写成功水位并更新 INTx；CPU 取得 fence 后读取计数时，看到的是该 DISPATCH 的终态。reset 清空 sticky fault、pending 与计数，确保坏程序不会把旧响应带到恢复运行。

| 事件 | 变化的 U09 字段 | 不应顺带改变 |
|---|---|---|
| 第一条 LW issue | `MODEL_CYCLES` 增一 | `LOAD_COMPLETIONS` 尚未增加 |
| 独立 ADDI 真 issue | `MODEL_CYCLES` 增一 | 当前 pending 仍在途 |
| RAW/WAW 被实际观察 | `SCOREBOARD_WAITS` 对该 warp 本周期至多增一 | 不计容量或纯轮转未选中 |
| 其它 warp 在 RAW/WAW 期间 issue | `OTHER_WARP_PROGRESS` 增一 | 记录软件调度中的独立发射 |
| 到期响应写回 | `LOAD_COMPLETIONS` 加 mask 中 lane 数 | 不把未参与 lane 算入 |
| 无 ready 但有 pending | 时间跳到最早 ready_cycle | 不为跳过的周期补等待次数 |

这张表是代码审查和固定测试的共同口径，不是手算某次运行一定得到的寄存器原值。P1/P2 对完成数可给精确值，因为每条 LW 和每个 lane 都可静态数出；对等待次数只给方向性断言，因为执行顺序仍受当前 round-robin 与分支路径影响。`MODEL_CYCLES>=ISSUES` 保证真实 issue 不可能凭空没有周期成本，有限上界防止错误循环让 QEMU 持续占用宿主。若把每个 idle cycle 都补成 scoreboard wait，就会把“没有 ready warp”误当成每 warp 的真实依赖观察。

[NVIDIA Nsight Compute 官方计数说明](https://docs.nvidia.com/nsight-compute/ProfilingGuide/index.html)按设备架构区分周期、管线和等待原因。本章借鉴依赖等待与其它原因分账的思路，并将 16-cycle 延迟、四个 BAR0 统计和 round-robin Warp 调度定义为 QEMU 模型参数。分析记录须同时包含 `UNIT`、设备数、GPU blob、source fingerprint 和这些参数，才能复现相同口径的模型计数。

## 固定程序与恢复

P1 的每个 lane 执行参数头两条与主体六条 LW，因此 `LOAD_COMPLETIONS=8*block`；它用独立 ADDI、RAW 的 ADD、WAW 的覆写、`LW x0` 后的容量等待，以及 BAR/EBREAK drain 检查记分牌。预期输出为 `2*x+tid+19`，迟到的 LW 不能覆盖写给 t4 的 11。P2 的每 lane 共三条 LW，输出为 `x+tid+3`；warp0 等 RAW 时其它 warp 的独立循环应继续 issue。block=32 的 `OTHER_WARP_PROGRESS` 为零，64/128 时大于零，才能把其它 warp 前进与普通等待区分。

固定测试对每卡的 32、64、128 线程几何各跑两轮，输入按 card、round、tid 变化；结果必须经 DMA D2H 逐项比较。四个只读计数在相应 DISPATCH 成功 fence 后、下一条 DISPATCH 前读取：P1/P2 的完成数分别为 `8*block` 与 `3*block`，`SCOREBOARD_WAITS` 应观察到真实 RAW/WAW，`MODEL_CYCLES>=ISSUES`。这些是模型计数而非物理 GPU 性能。

card0 的四个坏程序分别触发未对齐 LW、末尾跨界 LW、未支持的 LD，以及有效 LW 后的非法指令。每项要求 KERNEL_FAULT、对应 fault_seq 和不前进的成功 fence；最后一项 fault 前 `LOAD_COMPLETIONS=0`。逐例 reset 后检查计数清零，再用不同输入重跑 P1 的 32-thread 路径，防止旧 pending 响应写入新代寄存器。固定测试 staging 页只在所有已用 ring 静止确认后释放。

## 编译与测试

完成开发版 pending LW、按 lane-mask 相交的 RAW/WAW、周期写回和设备计数后，运行单卡与六卡：

```bash
make -C examples/tutorial run UNIT=09 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=09 PROFILE=development DEVICES=6
```

预期有 `TU U09 CHECK cards=N pending LW, register dependencies and warp progress`、`TU UNIT PASS unit=09`，以及 `TU RUN PASS unit=09 profile=development devices=N`。

## 可重放的完整源码增量

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u09/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=09 path=device/tu_device.c source=examples/tutorial/chapter_sources/u09/device/tu_device.c mode=replace -->
