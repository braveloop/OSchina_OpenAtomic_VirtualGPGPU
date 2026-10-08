# U07：延迟 Load、记分牌与其它 Warp 前进

> 本页 `tu-source mode=replace` 保留 U07 记分牌与延迟 Load 的历史完整文件片段，按 `part` 重放本章程序；现行参考实现以 `examples/tutorial/reference/` 为准。

U06 已让最多四个 warp 在一个 CTA 内共享数据并经过屏障，U07 解决 Load 响应未到时的寄存器依赖问题。设备在 issue 时保存目的寄存器、lane mask 与写回值，记分牌阻止依赖指令越过响应，其他就绪 warp 则可继续 issue。实现落在 `device/tu_scoreboard.h/.c` 与 `tu_simt.h/.c`、`tu_device.c`，固定 `scoreboard_*.S` 和 `tests/units/u07.c` 通过真实 DMA→DISPATCH→D2H 路径核对数值、等待与进度。

```bash
make -C examples/tutorial run UNIT=07 PROFILE=development DEVICES=1
```

这条命令选择 U07 独立的累计固件和 QEMU 设备镜像，单卡先用于定位寄存器依赖与完成水位。待单卡通过后再用 `DEVICES=6` 检查每卡的 pending 槽和只读计数是否隔离。若当前文件仍为显式 TODO，运行应非零失败，不能自动切到 reference。完整设备实现和固定数值都通过后，才可把输出中的 U07 标记当作本章证据。

[U06](06-cta-shared-barrier.md) 已让一个 CTA 的一到四个软件 warp 交换共享数据，但普通 LW 在当时的解释器中仍是立即写入目的寄存器。这样无法表达“Load 已提交，结果尚未回来”这类时间上的依赖：后一条 ADD 在源寄存器未就绪时若继续执行，就会读到旧值。U07 在同一累计程序中为每个 warp 增加最多一组 pending LW，固定为 16 个模型周期后完成；寄存器记分牌只挡住真实 RAW/WAW 冲突，独立指令和其它 warp 可以继续前进。固定测试经 RV32 程序、DMA 上传、DISPATCH、D2H 和逐 lane 数值检验该行为。

这里的“模型周期”是 QEMU 解释器的确定性计数，和 QEMU 宿主纳秒使用不同的时钟口径。一个 issue 表示同一个 warp、同一个 PC 的当前 lane mask 执行一次指令。`LOAD_COMPLETIONS` 计完成响应的 lane 数，LW 指令数与 DMA descriptor 次数分别计量。`MODEL_CYCLES` 与 `ISSUES` 可包含故障前已尝试的 issue，成功退休数仍由 fence 判定。文中的统计范围是本项目当次 DISPATCH。

GPR 是通用整数寄存器，指 `x0..x31`，与 U08 才加入的 FP 寄存器分开。RAW（写后读）在本节指后一条指令想读 `LW` 尚未返回的 GPR 值；若不等，就会读到旧值。WAW（写后写）在这里指后一条指令先写了目的 GPR，但前一条 `LW` 的迟到响应随后覆盖这个新值。记分牌针对当前 active lane 的真实寄存器用途阻止这两类错误，不把“某条指令还没发射”一律算作 RAW/WAW。

## 前驱状态和新增状态分别属于谁

先把“在途访问”和“当前指令实际使用哪些寄存器”写成两个不同结构。pending 槽保存一个 warp 的一个 LW issue group，而 `TuInstructionUse` 是每次从真实指令字译码出的临时结果。两者分离才能在不改旧 RV32 寄存器阵列布局的前提下判断 RAW/WAW、容量与 drain；若把所有停顿都塞进一个布尔位，P1/P2 的计数边界无法定义。

<!-- tu-source unit=07 path=device/tu_scoreboard.h mode=replace part=1/1 -->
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

<!-- tu-source unit=07 path=device/tu_scoreboard.c mode=replace part=1/1 -->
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

现在给上一单元的 `TuSimtStats` 增加四个观察字段；该结构仍随每张卡当前 DISPATCH 的解释器状态清零，不是跨命令累加账本。完整头文件还修正文档注释，使它描述 U04、U05、U06 已引入的各层状态，不把旧的单公共 PC 写成整个源文件永远不变的能力。这里没有给 `GPGPUCommand` 增字段，64 字节描述符与 ring 继续沿用。

这一段即完整的 `examples/tutorial/development/device/tu_simt.h`。

<!-- tu-source unit=07 path=device/tu_simt.h mode=replace part=1/1 -->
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

/* U04 uses a uniform PC, U05 groups lanes by PC, and U06 schedules up to
 * four independent warps with CTA-local shared state. Stores before a fault
 * may be visible, but a failed dispatch has no success fence. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats);

#endif
```
<!-- /tu-source -->

`TuSimtStats` 保留 U05 的 split/issue 字段，并增加完成的 lane 响应数、依赖等待次数、其它 warp 前进次数和模型周期。执行入口继续把这一状态对象交给解释器，设备每次 DISPATCH 清零后才填入本次观测。`load_completions` 即使目的寄存器是 x0 也计响应，但不会凭此写回 x0。完整头文件的声明与后续 `tu_device.c` BAR0 只读映射必须一致。

四个 `u32` 都由解释器实际事件更新；`LOAD_COMPLETIONS` 的单位是 lane 响应，`MODEL_CYCLES` 是本模型的逻辑时钟。上一单元的 `splits/full_mask/issues` 没被重新命名或混成新计数，U05 的控制流断言仍可在累计镜像运行。device BAR0 的只读窗口只是公开这些字段，不能用寄存器读函数临时算一个与真实执行状态无关的数。下一节会把读取路径接到当前 QOM 卡对象。

## 在现有解释器里加入延迟响应

下面十段按编号拼接为完整的 `examples/tutorial/development/device/tu_simt.c`，覆盖 U06 同名文件。源码包括前驱的取指、分歧、shared、barrier 路径，也把 pending 类型、到期完成、候选选择与 LW 延迟写回放在同一解释器里。它不带入未来 FP32 逻辑，原有故障语义仍允许早期 VRAM store 局部可见。失败的 DISPATCH 仍不能发布成功 fence。

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=1/10 -->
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

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=2/10 -->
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

先为每个软件 warp 增添一个 pending 槽，并引入真正译码后才使用的寄存器描述。`tu_issue_group` 仍按活跃 lane 的最小 PC 选本次指令组，U05 的分歧语义不会因延迟 LW 退化成整 lane 完整串行。新的结构字段与上一节 `TuPendingLoad` 定义一一对应，没有在设备卡上放跨 dispatch 的 pending 全局数组。若从这里漏掉头文件或槽位，即便 MMIO 计数已接线，也没有可保存的响应所有权。

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=3/10 -->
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

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=4/10 -->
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

第一段译码规则把 EBREAK 标为 drain，把 LW 标为读取地址寄存器、将来写目的寄存器。SW 和分支读取两个真实源；I 型运算只读取 rs1，不把立即数高位误当 rs2。此处只描述整数 GPR 依赖，尚未加入 U08 的浮点寄存器与搬运指令。因而记分牌比较的是指令用途，而不是机械比较三个碰巧重合的位段。

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=5/10 -->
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

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=6/10 -->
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
        case 0x2bU: /* U06 CTA-local custom-1 subset. */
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

选中的 warp 仍按当前最小 PC 形成 issue mask，取指地址有效后才增加指令 issue 与逻辑周期。`EBREAK` 仅清本组活跃位，随后继续选择其它 warp。LW/SW、立即数与 custom shared 编码沿用 U04–U06 的合法子集。scoreboard 只改变何时使用已读结果，不放宽坏编码或越界访问。

第二段译码规则继续列出 R 型、自定义 shared、JAL 和 CSRRS 的读写集合。BAR 需要先 drain 同 warp 的 pending LW，LDS.W/STS.W 仍由 U06 的同位置 CTA 规则执行。`TuInstructionUse` 只在当前译码后短暂存在，不是复制一份架构寄存器文件。未列入子集的编码仍走原解释器非法路径，不能让这张用途表把非法指令变合法。

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=7/10 -->
```c
            break;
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

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=8/10 -->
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

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=9/10 -->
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

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=10/10 -->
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

解释器最后同时检查 CTA barrier 等待位和各 Warp 的 pending 槽。即使所有 lane 已退出，只要 load 仍待完成就不能返回成功。到期完成函数在实际退休时更新 lane 响应数；全部 pending 清空且程序结束后返回 `true`，设备 ring 才更新 seqno 与 IRQ。这里的延迟单位是 U07 的软件模型周期，由固定参数和事件次序定义。

最后两处分别把 LW 改为逐 lane 校验地址并暂存读值，整组有效后才安装 pending，再把成功条件收紧到所有 pending 清空。这样迟到响应无法覆盖后来 WAW 的写入，BAR/EBREAK 也须等所属 warp 的在途 Load 完成。到期响应包含 `rd=x0` 的 lane 数，但保持 x0 零值；故障时返回 false 且旧成功 fence 保持。16 周期是解释器对每次 LW 响应使用的确定性模型延迟。

内核侧仍通过 本页链的 `development/kernel/dispatch.c` 构造 64 字节 `GPGPUCommand`，用 U03 ring 的 64 位 seqno 提交。参数、代码和输入先经 PCI DMA 写入 BAR2；解释器中的 LW 则读取 BAR2 中的 GPU 程序数据，这两种“读”不共用同一个完成统计。U07 新增 pending LW 和记分牌后，设备只有在所有 warp 退出且 pending 响应均完成时才更新 `COMPLETED_SEQ` 与 KERNEL_DONE。若解码、地址或执行过程失败，保留已经发生的局部写入可能性，但不能误发布成功 fence。

| 对象 | 何时建立 | 谁拥有、何时清理 |
|---|---|---|
| `TuRing` | 本卡初始化时 | 内核持有；测试结束逐卡 reset |
| DMA staging 页 | 正向/负例开始前 | RVOS 内核；所有 ring reset 确认后释放 |
| `TuWarp` 寄存器/PC | 每次 DISPATCH | 设备解释器；本次执行结束即失效 |
| pending LW 快照 | LW 真正 issue 时 | 当前 warp；完成或 fault/reset 时消失 |
| register scoreboard | LW 尚未写回时 | 当前 warp 的目标寄存器/lane mask |
| BAR0 四个 U07 计数 | 每次 DISPATCH 清零 | 设备公开只读，reset 也清零 |

每 warp 最多一组 pending LW，所以“再来一条 LW”即使不读前一条目的寄存器，也可能因容量限制暂缓。这个容量等待不算 RAW/WAW，不能混进 `SCOREBOARD_WAITS`。一个待完成响应要保存本次 issue 的 lane mask、目的寄存器、每个 lane 已读取的 32 位值和 ready_cycle；否则等十六个模型周期后重读 BAR2，会把其间的写入错当成原 LW 的结果。`LW x0` 仍检查有效地址并产生真实响应，只是不把返回值写入寄存器，也不占 GPR 依赖位。

## 先取值、后写回为什么需要两个时点

U07 的 LW 指令在 issue 时对当前 active lane 逐项计算地址、检查四字节对齐与 BAR2 边界，并冻结每个有效读值。此时 PC 可前进，但架构目的寄存器不得先写；只有模型周期达到 `ready_cycle`，且响应仍属于本次 warp/dispatch，才写回并清记分牌。对立即跟随的 `ADD t3,t1,t2`，`t1` 仍未准备好，所以该 warp 的这组 lane 不能发射 ADD；对只读 `t0` 的 `ADDI t2,t0,7`，前一条 LW 不构成依赖，应该正常 issue。如此区分比“LW 后把整卡暂停十六轮”更能显式验证延迟隐藏。

```text
issue LW: 先检查全部活跃 lane 地址，再保存(mask, rd, value[32], ready_cycle)
         标记目标寄存器在这些 lane 上尚未就绪，PC 前进
issue ADDI t2,t0,7: 无 RAW/WAW，可立即执行
issue ADD t3,t1,t2: t1 的对应 lane 未就绪，本 warp 等待
completion: 到期写回 t1 的已冻结值，清对应 lane 的记分牌
```

这条 LW 状态时序要求一次 issue 先完成所有参与 lane 的地址检查，整组有效后才安装 pending。`ready_cycle` 取当前模型周期加 16，因而同一固定程序具有可复现的完成顺序。写回只覆盖原 issue mask 的 lane，未参与 lane 的寄存器保持原值。`x0` 响应不安装目的寄存器依赖；非法地址触发 fault，有效访问仍计入 `LOAD_COMPLETIONS` 的 lane 响应数。

### RAW、WAW 和容量不是同一个原因

RAW 是后一条指令要读取尚未写回的目的寄存器；WAW 是后一条指令要写同一寄存器，若提前写会被迟到的 LW 覆盖。两者必须按“当前指令真实译码出来的源/目的寄存器”与 active lane mask 比较，不能把立即数字段、未参与的 lane 或 x0 当成依赖。第二条 LW 遇到本 warp 已有 pending 时则是容量限制，即使目的寄存器不同也需要等待；这不属于记分牌依赖。BAR 与 EBREAK 还必须先 drain 本 warp 的 pending 响应，不能在数据尚未写回时让屏障或退出把相关状态提前销毁。

| 后继指令 | 前一条 pending LW 的关系 | 预期动作 |
|---|---|---|
| `ADDI t2,t0,7` | 源 t0、目的 t2 均不同 | 真正 issue、PC 前进 |
| `ADD t3,t1,t2` | 读取 pending 的 t1 | RAW 等待；之后再 issue |
| `ADDI t4,x0,11` | 要覆写 pending 的 t4 | WAW 等待；结果保持 11 |
| `LW x0,0(a1)` 后再 LW | 无 x0 GPR 依赖，但 pending 容量为一组 | 第二 LW 等前一响应完成 |
| `BAR` / `EBREAK` | 本 warp 仍有未完成 LW | 先 drain，再到达屏障/退休 |

这张表按原因分列，不能把每个没有 issue 的时刻都报为 scoreboard stall。U07 的固定第二程序专门利用其它 warp 做独立整数运算，证明一个 warp 正因 RAW 等待时，整个 CTA 不必全部停住。一个 warp 的纯自循环或某次未被 round-robin 选中也不应增加 `SCOREBOARD_WAITS`。fault/reset 时应丢弃 pending 快照，不能让旧响应在下一代 ring 中晚到并写回新执行的寄存器。

### lane mask 为什么不能被一个 warp 级 bool 取代

U05 已允许一个 warp 内不同 lane 分支，某次 LW 的当前 issue mask 不一定是全部 32 位。若只有偶数 lane 执行 `LW t1`，这些 lane 的 t1 尚未就绪；奇数 lane 在另一条路径上读自己的 t1 时，并未依赖这次 LW。记分牌需要记录“寄存器号 × lane mask”，在译码后检查当前指令实际读取和写入的寄存器，再与未完成 LW 的目的寄存器和参与 mask 求交。用一个 `warp_waiting=true` 会错误阻断奇数 lane 的独立路径，也让 `OTHER_WARP_PROGRESS` 的归因失去精度。

```text
pending: rd=t1, mask=0x55555555       /* 偶数 lane */
consumer A: read t1, mask=0x55555555  -> RAW，必须等
consumer B: read t1, mask=0xaaaaaaaa  -> 与 pending 无交集
consumer C: write t1,mask=0x55555555  -> WAW，必须等
consumer D: read t2, mask=0xffffffff  -> 无寄存器冲突
```

这个掩码例子是依赖判断的真值表，不表示固定 P1/P2 程序恰好使用了偶数分支。位图交集为空时，当前 instruction group 可以继续；交集非空时，阻塞的仍是该条指令的当前组，不能替未参与的 lane 宣称已 issue。寄存器号来自译码结果而非指令位段的通用解释：I 型立即数占用的高位恰好和 R 型 rs2 位置重合，错误地对所有 opcode 读取 rs2 会制造虚假 RAW。`rd=x0` 不创建依赖位，但地址错误仍不能因为结果被丢弃而跳过检查。

### 一个 pending 组不能被第二个 LW 覆盖

“最多一组 pending/warp”既是容量边界，也是响应快照的所有权边界。若第一条 LW 已保存目的 t1、当前 mask 和 32 个值，第二条 LW 不能直接重用该槽，否则第一条的值与 ready_cycle 会丢失。第二条 LW 可以等待第一条完成后再 issue，计数不能把这段容量等待归为 RAW/WAW；若第二条还要读取 t1，则同一时刻也可能有真实依赖，但统计只应按实际观测的原因分类。固定 P1 的 `LW x0` 后紧跟 `LW t5` 特意把“无 GPR 依赖却容量满”放进执行路径。

```text
warp pending slot = empty
LW x0 issue       -> slot(mask, rd=x0, values, ready_cycle)，不设GPR依赖
LW t5 encountered -> slot仍占用；先等响应完成，不覆盖它
completion        -> LOAD_COMPLETIONS += popcount(mask)，slot清空
LW t5 issue       -> 新 slot(mask, rd=t5, values, ready_cycle)
```

`LW x0` 的值虽不写回寄存器，响应却是完成过的访问，因而计入 lane 级完成数。若 x0 被错误装入记分牌，后续常用 x0 的 ADDI 会被虚假阻断；若 x0 LW 被直接当 NOP，P1 的完成数会少一个 block。slot 清空应在完成该响应之后，不能在 PC 前进时清，否则第二 LW 会越过容量边界。这个示例不要求新增“容量等待计数”寄存器，避免把尚未定义的统计名称伪装成公开 ABI。

## 四个只读统计怎样对应真实事件

现有 `device/tu_device.c` 已在每次 DISPATCH 前清空 `simt_stats`，reset 也会清掉该对象；同环 DMA 不触发这一步。只需把四个已定义的私有 BAR0 偏移接到读寄存器分支，避免实现一套与解释器字段脱节的第二计数器。写这些地址仍不构成可配置 API，能力位继续为零。

这里的 `examples/tutorial/development/device/tu_device.c` 共 10 段，按编号拼接为完整文件。

<!-- tu-source unit=07 path=device/tu_device.c mode=replace part=1/10 -->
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
<!-- /tu-source -->

`TuDeviceState` 每卡保存一份 `TuSimtStats`，现在包含 U07 的四个观察字段，仍和 ring/IRQ/VRAM 状态同属该 PCI 实例。BAR0、BAR2、BAR4 分别提供控制、显存与 doorbell；单页 DMA 缓冲属于设备传输暂存。新增统计来自真正的解释器运行，不由 MMIO 读函数临时推算。不同卡不会共用同一 pending 槽或计数。

<!-- tu-source unit=07 path=device/tu_device.c mode=replace part=2/10 -->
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
<!-- /tu-source -->

`tu_update_intx` 依据锁存 IRQ 与使能位交集更新 PCI 电平，ACK 后可撤销中断。`tu_fault` 累积错误、写故障序号并停止 ring；该阶段不保证第一故障元数据不被后来非法写覆盖。`tu_ring_configured` 拒未启用、非幂二、未对齐或超出 BAR2 的 ring。scoreboard 逻辑只有在合法 DISPATCH 命令进入解释器后才运行。

<!-- tu-source unit=07 path=device/tu_device.c mode=replace part=3/10 -->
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
<!-- /tu-source -->

`tu_dma_command` 仍检查 descriptor 版本/序号、单页 guest RAM、VRAM offset 与 PCI bus-master 许可。H2D/D2H 经 4 KiB 暂存页调用真实 `pci_dma_read/write`，总线失败返回 false。随后的 ring 入口在错误锁存或配置失效时不继续读 descriptor。U07 延迟的是解释器内的 LW 寄存器响应，不是 PCI DMA 描述符的完成。

<!-- tu-source unit=07 path=device/tu_device.c mode=replace part=4/10 -->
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
<!-- /tu-source -->

`tu_ring_tick` 从本卡 BAR2 ring 取下一描述符，先核版本与递增 seqno。DISPATCH 前清整块 `simt_stats`，解释器成功才锁存 KERNEL_DONE；失败记 KERNEL_FAULT 并停止。DMA 路径继续用 PCI 总线事务，未知 opcode 记 INVALID_CMD。只有成功命令更新 completed_seq，因此固定测试可把只读统计与对应 fence 关联。

<!-- tu-source unit=07 path=device/tu_device.c mode=replace part=5/10 -->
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
<!-- /tu-source -->

`tu_reset` 取消已排队 bottom half，清 ring、IRQ、错误、序号及全部 SIMT 计数，再把 reset_generation 前进一步。重新计算 INTx 后，旧 IRQ 不能冒作新设备代的完成通知。VRAM 并未由此逐字清空，固定测试仍需明确上传代码/输入。pending LW 属于单次解释器栈状态，不能跨本次 DISPATCH 保存。

<!-- tu-source unit=07 path=device/tu_device.c mode=replace part=6/10 -->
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
<!-- /tu-source -->

`tu_control_read` 返回设备身份、ring、IRQ、错误及完成/故障序号，并保留 U05 的三个 SIMT 统计口。U07 的 `LOAD_COMPLETIONS` 等地址从本卡 `simt_stats` 读取，而不是让 guest 根据等待时间猜测。读寄存器不能推动 pending load；解释器已经在对应 DISPATCH 中处理它。未知地址仍返回零，完成判断应另看 seqno 与错误位。

<!-- tu-source unit=07 path=device/tu_device.c mode=replace part=7/10 -->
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
<!-- /tu-source -->

BAR0 增加 `SCOREBOARD_WAITS`、`OTHER_WARP_PROGRESS` 和 `MODEL_CYCLES` 的只读返回值，与前段 LOAD_COMPLETIONS 拼成四个观测点。写分支仍只处理 RESET、IRQ_ENABLE/ACK 和 ring 配置，guest 不能把等待计数直接写大。若 ring base 在启用后被改动，写路径记 RING_FAULT。统计值属于当前命令，固定测试需在其 fence 后、下一次 DISPATCH 前读取。

<!-- tu-source unit=07 path=device/tu_device.c mode=replace part=8/10 -->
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
<!-- /tu-source -->

`RING_TAIL` 写入要同时满足已配置 ring、现有队列长度与新增数不超过容量；不合法写入记 RING_FAULT。BAR4 doorbell 仅接受 offset0 的 32 位1，且 ring 未 fault，才安排 bottom half。BAR0 的 `MemoryRegionOps` 把访问宽度固定为四字节。新增只读统计未给原本写通道开例外。

<!-- tu-source unit=07 path=device/tu_device.c mode=replace part=9/10 -->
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
<!-- /tu-source -->

`tu_device_realize` 注册 BAR0 控制区、稀疏 BAR2 RAM 和 BAR4 doorbell，并在 VRAM 初始化后创建 ring bottom half。空读 doorbell 返回零；设备退出取消/删除 BH 并撤销 PCI INTx。若 BAR2 RAM 初始化失败，realize 返回错误而不继续发布无后备显存的设备。scoreboard 状态随每次命令在解释器创建，不需要这里另外分配全卡响应队列。

<!-- tu-source unit=07 path=device/tu_device.c mode=replace part=10/10 -->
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
<!-- /tu-source -->

PCI 设备类把 realize/exit、vendor/device ID 和 3D 显示类别绑定到 `tu-device` QOM 类型。`type_init` 完成设备类型注册，多个实例各自拥有先前的 MMIO、VRAM 与统计状态。十段同路径源码按编号拼接成完整 `tu_device.c`。U07 的计数口因此是每卡私有观察点，不是六卡共用的主机静态值。

QEMU 读 BAR0 返回的是本卡 `TuDeviceState` 的当前字段，六卡不会共享一个静态全局计数。固定测试在成功 fence 后、D2H 前读这些寄存器；因为复制命令不清 SIMT 统计，D2H 后理论上也应保持，但读在前面更容易确定归属。若解释器失败，fault seq 和完成水位仍按 U03 规则区分，不允许“某计数大于零”就把失败当 PASS。下面的统计表与固定数值一起检查事件口径。

`support/tu_device_abi.h` 将四个 U07 私有 BAR0 地址放在现有 1 MiB 控制窗口内，和 U05 计数相邻但不改生产 ABI capability 位。每次 DISPATCH 开始与 reset 都将它们清零；同 ring 的 H2D/D2H DMA 保留本次 SIMT 统计，使固定测试在 D2H 后仍可读取这次 GPU 执行状态。统计通过 MMIO 读取，先用 `mmio_acquire()`，取得 fence 成功后的当前状态。测试联合检查逐 lane 数值、完成计数与延迟路径计数。

| BAR0 偏移 | 名称 | 计数口径与适用范围 |
|---:|---|---|
| `0xF000C` | `LOAD_COMPLETIONS` | 已完成的 lane 级 LW 响应，含 rd=x0；不是指令数 |
| `0xF0010` | `SCOREBOARD_WAITS` | 实际观察到 RAW/WAW 的模型周期、每 warp 每周期最多加一；不是所有空闲周期 |
| `0xF0014` | `OTHER_WARP_PROGRESS` | 至少另一 warp 真因 RAW/WAW 等待时，本 warp 的真实 issue 数 |
| `0xF0018` | `MODEL_CYCLES` | issue +1；全无 ready 且有 pending 时跳至最早完成周期 |

如果一个周期没有可运行 warp，但仍有 pending，解释器应直接跳到最早 `ready_cycle`，先处理到期响应再继续选择 warp。跳过的空闲周期计入 `MODEL_CYCLES` 的时间推进，却不凭空补算 `SCOREBOARD_WAITS`；后者只记录确实观察过的依赖等待。`OTHER_WARP_PROGRESS>0` 只说明存在按本模型定义的跨 warp 有效前进，不能换算物理 GPU 的 latency hiding 倍率或吞吐。固定测试只要求 `MODEL_CYCLES>=ISSUES` 且有界，不硬编码某一调度实现的精确周期数。

### 计数发生在一次 DISPATCH 的哪个边沿

设备在收到下一条 DISPATCH 时清空 U05/U07 的本次解释器统计，然后在指令 issue、依赖观察或 Load 完成的实际事件上递增相应字段。命令环里的 DMA 仍会推进 ring seqno，却不属于 SIMT 解释器，所以不应把 `LOAD_COMPLETIONS` 当成 H2D/D2H 的拷贝字节数。成功完成后，`tu_ring_tick` 先置 KERNEL_DONE 原因，再写成功水位并更新 INTx；CPU 取得 fence 后读取计数时，看到的是该 DISPATCH 的终态。reset 清空 sticky fault、pending 与计数，确保坏程序不会把旧响应带到恢复运行。

| 事件 | 变化的 U07 字段 | 不应顺带改变 |
|---|---|---|
| 第一条 LW issue | `MODEL_CYCLES` 增一 | `LOAD_COMPLETIONS` 尚未增加 |
| 独立 ADDI 真 issue | `MODEL_CYCLES` 增一 | 当前 pending 仍在途 |
| RAW/WAW 被实际观察 | `SCOREBOARD_WAITS` 对该 warp 本周期至多增一 | 不计容量或纯轮转未选中 |
| 其它 warp 在 RAW/WAW 期间 issue | `OTHER_WARP_PROGRESS` 增一 | 记录软件调度中的独立发射 |
| 到期响应写回 | `LOAD_COMPLETIONS` 加 mask 中 lane 数 | 不把未参与 lane 算入 |
| 无 ready 但有 pending | 时间跳到最早 ready_cycle | 不为跳过的周期补等待次数 |

这张表是代码审查和固定测试的共同口径，不是手算某次运行一定得到的寄存器原值。P1/P2 对完成数可给精确值，因为每条 LW 和每个 lane 都可静态数出；对等待次数只给方向性断言，因为执行顺序仍受当前 round-robin 与分支路径影响。`MODEL_CYCLES>=ISSUES` 保证真实 issue 不可能凭空没有周期成本，有限上界防止错误循环让 QEMU 持续占用宿主。若把每个 idle cycle 都补成 scoreboard wait，就会把“没有 ready warp”误当成每 warp 的真实依赖观察。

[NVIDIA Nsight Compute 官方计数说明](https://docs.nvidia.com/nsight-compute/ProfilingGuide/index.html)按设备架构区分周期、管线和等待原因。本章借鉴依赖等待与其它原因分账的思路，并将 16-cycle 延迟、四个 BAR0 统计和 round-robin Warp 调度定义为 QEMU 模型参数。分析记录须同时包含 `UNIT`、设备数、GPU blob、source fingerprint 和这些参数，才能复现相同口径的模型计数。

## 固定程序 P1：依赖、容量、屏障和退出

`tests/gpu/scoreboard_dependency.S` 使用 RV32I+Zicsr 真指令；其参数头有两条 LW，分别读输入/输出 BAR2 偏移。每个 lane 以 `mhartid` 定位自己的 `u32`，再执行六条主体 LW：第一次读 x，经过独立 ADDI 后形成 RAW；第二次读 x 后用 `ADDI t4,x0,11` 构造 WAW；第三次 LW 写 x0，紧接的第四次 LW 触发本 warp pending 容量等待；第五次 LW 的值不参与输出，但 BAR 必须等它完成；第六次 LW 写 x0，EBREAK 必须等它完成。这样完成数应为每 lane 八次，包括两条参数 LW 和两条 x0 LW。

```text
lw      t1, 0(a1)       /* x：主体 LW 1 */
addi    t2, t0, 7      /* 与 pending t1 无关 */
add     t3, t1, t2     /* RAW */
lw      t4, 0(a1)       /* 主体 LW 2 */
addi    t4, x0, 11     /* WAW */
lw      x0, 0(a1)       /* 主体 LW 3 */
lw      t5, 0(a1)       /* 主体 LW 4：容量等待 */
addi    t5, t5, 1      /* RAW */
add     t6, t3, t4
add     t6, t6, t5
sw      t6, 0(a2)
lw      a4, 0(a1)       /* 主体 LW 5：BAR drain */
.word   0x0000002b    /* 同一位置 CTA BAR */
lw      x0, 0(a1)       /* 主体 LW 6：EBREAK drain */
ebreak
```

这是程序主体节选，完整 `_start` 还从参数头读取两个偏移、计算 thread 字节下标。正确输出为 `2*x+tid+19`：`t3=x+tid+7`，`t4` 在 WAW 等待后稳定为 11，`t5=x+1`。若晚到的第二次 LW 错误覆盖 t4，输出会把 11 换成 x；若第一次 RAW 不阻塞，可能读到未完成值。后两条 LW 虽未进入算术式，仍经地址检查与响应完成；最终数值、`8*block` 完成计数和成功 fence 联合约束这些分支。

以 block=32、`card=0,round=1,lane=7` 为具体输入，`x=0*10000+1*111+7*3=132`，所以 P1 预期 `2*132+7+19=290`。若把 WAW 的 `t4=11` 错换成第二条 LW 读到的 x，则同一 lane 会变成 411；若跳过一条 `LW x0`，数值可能仍是 290，但 `LOAD_COMPLETIONS` 会从 256 变成 224，两条都当 NOP 则变成 192。两层证据抓的不是同一类错误：输出针对计算和写回先后，完成数针对被丢弃目的寄存器和 drain。更高 block 与六卡输入将 `tid`、card、round 都变化，使硬编码 290 不可能通过整个矩阵。

## 固定程序 P2：一个 Warp 等待时其它 Warp 做什么

`tests/gpu/scoreboard_progress.S` 的 warp0 在读取 x 后立即执行依赖 ADD，触发 RAW 等待。其它 warp 先执行 32 次整数循环，每次只更新与 pending 目的无关的计数寄存器，然后才读取自己的 x 并生成输出。这样在 block=64/128 时，调度器有实际可 issue 的其它 warp 指令；block=32 只有 warp0，`OTHER_WARP_PROGRESS` 必须为零。每 lane 的参数头两次 LW 加主体一次 LW，共三次响应；固定测试据此要求 `LOAD_COMPLETIONS=3*block`。

```text
srli    t2, t0, 5
beq     t2, x0, .Lload
addi    t4, x0, 32
.Lindependent:
addi    t5, t5, 1
addi    t4, t4, -1
bne     t4, x0, .Lindependent
.Lload:
lw      t1, 0(a1)
add     t3, t1, t0
addi    t3, t3, 3
sw      t3, 0(a2)
ebreak
```

warp1..3 的循环不是无界 workload：计数从 32 递减至零，且不依赖 LW 返回值。程序输出必须逐 lane 等于 `x+tid+3`，并在同一镜像的 32/64/128-thread 几何中成立。`OTHER_WARP_PROGRESS` 在 64/128 时应大于零，才能证明等待时确有另一 warp 的真实 issue；32 时该统计必须为零。`SCOREBOARD_WAITS>0` 与数值一起说明依赖被识别，但不把 `MODEL_CYCLES` 的精确值硬编码为性能目标。

## 内核如何核对输入、输出和统计

`tests/units/u07.c` 分配一页 DMA staging，在逐卡串行测试中复用，并向每卡不同的 BAR2 后备存储上传两份 RV32 `.text`。每种 block 大小做两轮，输入是 `card*10000+round*111+tid*3`，结果区先灌 `0xdeadbeef`；参数、输入和结果均通过 H2D，执行后再 D2H。`tu_u07_check_stats` 在对应 DISPATCH fence 成功之后、D2H 之前读取四个私有计数和 U05 的 issue 数。D2H 不重置计数，但把读取放在它之前可清楚标示被观察的是哪一条 dispatch。

| BAR2 偏移 | 固定用途 |
|---:|---|
| `0xA0000` / `0xA1000` | P1/P2 RV32 `.text` |
| `0xA2000` | 两字参数：输入与输出偏移 |
| `0xA3000` / `0xA4000` | 输入数组、结果 sentinel/输出 |
| `0xA5000` | 四条坏代码共用的上传区 |

这些位置均在 U02 已映入的 BAR2 前 16 MiB，且与 U03 ring 保持分离。每个正向 dispatch 覆盖最多 128 个 `u32`，单页 DMA staging 可装下其输入或输出，但一次只传一段；不能把这种单页拷贝说成已经有通用 GPUVA。坏程序覆盖的是自己的代码区，正向两个程序字节仍保留，可在 fault reset 后再次启动 P1 验证恢复。

> **示意片段**：示意依赖访存计数的预期值如何由 block 与轮次计算。

```c
u32 expected_loads = block * (dependency ? 8U : 3U);
if (loads != expected_loads || !waits || !issues ||
    cycles < issues || cycles > 1000000U)
    return -1;
if (!dependency && block > 32U && !other)
    return -1;
if (block == 32U && other)
    return -1;
```

这段收拢统计的主断言，源码在失败时打印 card、block、round 和各计数值。`dependency` 选择 P1 或 P2，CTA 几何保持相同。`block*8` 与 `block*3` 来自 `.S` 中参数头和主体 LW 的实际条数，包括 x0 与未使用结果。比较还逐线程核对 P1 的 `2*input[tid]+tid+19` 和 P2 的 `input[tid]+tid+3`；任一结果错误都使门禁失败。

| block 线程数 | warp 数 | P1 完成的 lane 响应 | P2 完成的 lane 响应 | P2 其它 warp 前进 |
|---:|---:|---:|---:|---|
| 32 | 1 | 256 | 96 | 必须为 0 |
| 64 | 2 | 512 | 192 | 必须大于 0 |
| 128 | 4 | 1024 | 384 | 必须大于 0 |

表中的响应数不是单次事务大小，也不是 BAR2 传输字节数。比如 P1 的 block128 有八条 LW 各覆盖 128 lane，所以 `8*128=1024` 个 lane 响应；GPU 指令取字节、DMA 传参和 D2H 都不进入这个计数。两轮运行会在每次 DISPATCH 清零后分别得到同样的响应次数，但输入数值不同。六卡时每卡再独立执行相同矩阵，测试通过卡 ordinal 改变输入，不允许把卡0结果复用于其它卡。

## 错误路径和 reset 不能让旧响应晚到

正向后只在 card0 上传四种坏 RV32 代码：从字节偏移 2 做 LW、从 `0xffffffff` 做 LW、在 RV32 子集中使用 funct3=3 的 RV64 LD，以及一次有效 LW 紧跟非法 opcode。第二项同时跨过 4 GiB BAR2 的最后一字节且未对齐，是复合边界负例；完整 4 GiB 地址域内，所有对齐的 RV32 u32 LW 地址 `0..0xfffffffc` 均容纳四字节访问。独立对象/GPUVA 的受限范围和权限由后续地址空间单元验证，本章保持 BAR2 的真实容量。每项都要求 KERNEL_FAULT、fault_seq 命中本次 seq、completed 保持旧值，随后 reset 并检查四个 U07 计数清零。

| 入口指令字 | 有效地址或译码 | 这里实际能证明什么 |
|---|---|---|
| `0x00200293`, `0x0002a303` | 先设 t0=2，再 `LW t1,0(t0)` | 普通未对齐地址被拒绝 |
| `0xfff00293`, `0x0002a303` | 先设 t0=0xffffffff，再 LW | 末尾跨界兼未对齐的复合拒绝 |
| `0x00003303` | funct3=3 的 LD 形式 | 当前 RV32 LW 子集不默许 RV64 取字 |
| `0x00052283`, `0xffffffff` | 有效 `LW t0,0(a0)` 后非法字 | fault 时 pending 尚未按16周期完成 |

坏代码经 `tu_dispatch_upload` 的 H2D 流程进入 `0xA5000`。四条命令沿用同一合法 ring、参数地址和 `grid=1,block=32,shared=0`，由设备执行路径报告各自故障。最后一条先 issue 有效 LW，再在下一条非法编码处 fault；固定测试在 reset 前要求 `LOAD_COMPLETIONS=0`，区分已发出但未到期的响应与已完成的 LW。`tu_unit_expect_fault` 读回 `COMPLETED_SEQ`，要求错误命令保持旧成功水位；随后 `tu_ring_init` 触发 reset 与重新配置。

> **示意片段**：示意 reset 后旧 Warp 响应被代际检查隔离。

```c
completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                           GPGPU_REG_COMPLETED_SEQ_HI);
tu_dispatch_launch_geometry(ring, TU_U07_BAD_CODE,
                            TU_U07_ARGS, 1U, 32U, 0U, &seqno);
tu_unit_expect_fault(ring, seqno, completed,
                     GPGPU_ERR_KERNEL_FAULT);
tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
```

这一顺序在 `tu_u07_fault` 中逐个检查返回值，表中仅省略分支和坏代码 H2D 上传。读取旧 completed 发生在上传完成之后、坏 DISPATCH 之前；若在上次 reset 的代际读值比较，本次 fault 的 seq 会被错误归类。reset 清理 sticky error 与 pending 后，固定测试再次运行一轮 32-thread P1，要求输出和统计恢复正常。它只在 card0 跑四项负例，其它实际枚举卡均跑正向数值与 IRQ；不要写成六卡分别验证四种故障。

### 故障后的正常重跑为什么必要

前三项负例在有效 LW 之前 fault，不能单靠它们证明 pending 取消；第四项则让一次有效 LW issue 后立即遇到非法编码，要求 fault 时 `LOAD_COMPLETIONS=0`。固定测试在每次故障后核对四个 U07 计数清零，最后再用原 P1 做一轮 `block=32,round=3` 的真实 H2D→DISPATCH→D2H。该轮输入和先前两轮不同，若错误地复用旧 BAR2 输出或未清的记分牌，逐 lane 数值或 `8*32` 响应数会暴露异常。这里的证据限于 QEMU 当前同步 bottom half 的故障与 reset 路径，不构造外部 worker 晚到；清理失败时仍保留 DMA staging 页并返回非零。

> **示意片段**：示意 Warp scoreboard 对多项输入逐项验收。

```c
for (u32 item = 0; item < 4U; ++item) {
    if (tu_u07_fault(ring, item, bad[item],
                     item == 2U ? 1U : 2U) != 0)
        return -1;
}
return tu_u07_positive(ring, page, 0U, 32U, 3U, true);
```

这是 `tests/units/u07.c` 的恢复链；四条坏程序分别占一或两个 RV32 指令字，经相同 DMA 上传后才执行。故障处理逐次 reset，因此下一条坏程序不是借上一条留下的 sticky error 假通过。最后正常轮同时检查 32 个输出、256 个 lane 完成响应、真实等待与 IRQ 路径中的前驱配置。这里没有构造任意异步 worker，故 reset 的安全性仍限于本项目当前 QEMU bottom half 模型。

## 从开发版骨架推进到可验证实现

仓库初始 `development/device/tu_device.c` 在 QOM realize 时明确返回 TODO，`development/device/tu_simt.c` 也保守失败；它们只在顺次应用 U01–U06 以及本页增量后才具备当前状态。先从 U01–U06 接通 PCI、MMIO、ring、DMA、RV32 与 CTA，再加入 pending/scoreboard，不能只复制本页四个 MMIO offset 就把默认 profile 说成可运行。内核侧几何入口也来自先前页面，不得用 reference 的完整文件绕过前驱。两个 profile 使用相同固定测试，但构建输入独立，不会自动导入对照实现。

| 实施位置 | 最先需要接通的状态变化 | 容易出现的错误 |
|---|---|---|
| `tu_simt.c` 译码 | 区分 source、dest、立即数和当前 mask | 把 I 型 imm 误作 rs2 |
| 每 warp pending 槽 | LW issue 时冻结地址检查后的值与 ready_cycle | 第二 LW 覆盖第一条响应 |
| register scoreboard | 只标记非 x0 目的寄存器的参与 lane | 整 warp 一律阻塞 |
| 周期调度 | 先完成到期响应，再选择 ready warp | 迟到响应覆盖新指令结果 |
| BAR/EBREAK | 等本 warp pending drain，再抵达或退出 | 完成 fence 早于 Load 返回 |
| `tu_device.c` MMIO | DISPATCH/reset 清四计数；只读公开 | DMA 意外清除前一 DISPATCH 统计 |
| fault/reset | 取消所有 pending 并保留 fault seq | 旧响应跨代写回 |

这一顺序先处理数据所有权，再接可观察计数，防止把“计数非零”误当成执行已经正确。第一条 LW 即使目标 x0 也要完整检查地址和记录返回响应；只有在目的寄存器写回及依赖标记这两处特殊处理 x0。准备当前指令时先译码它真实读写的寄存器，判断 RAW/WAW，再决定是否可以 issue；容量等待只能在相关 pending slot 确实非空时发生。若实现中需要调整 ready-cycle 跳跃，保持计数口径与 fixed tests 一致，不能通过放宽 `LOAD_COMPLETIONS` 或删除坏地址断言让结果“通过”。

## 复现与证据边界

```bash
make -C examples/tutorial run UNIT=07 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=07 PROFILE=development DEVICES=6
```

每条命令选择一份 U07 累计固件和对应独立设备配置，`DEVICES=1/6` 是同一程序的两种拓扑。成功镜像先出现 S00–S04 与 U05/U06 累计标记，再有 `TU U07 CHECK cards=N pending LW, register dependencies and warp progress`、`TU UNIT PASS unit=07`。development 先完成前驱和本页模块，并以自己的 source、RV32 blob、固件和 QEMU 来源摘要验证；未实现分支保持非零失败。

若 `loads` 少于 `8*block` 或 `3*block`，先核对 x0、未使用目的寄存器和 BAR/EBREAK drain 是否仍产生响应；若完成数正确但数值错，优先检查 pending 快照是否被迟到写回污染。`waits=0` 说明依赖未被实际观察或统计口径实现错误，而 `other=0` 在多 warp P2 中说明其它 warp 的独立循环未在等待窗口 issue。若只在 fault 后的恢复轮失败，重点看 reset 是否丢弃 pending、清计数和代际状态；若仅六卡失败，则沿每卡 BAR2 backing、ring、IRQ 和计数独立性检查。测试不会把单个模型周期数解读成真实 GPU 加速比。

U07 以每 warp 一个 pending LW issue group、固定 16 模型周期记录寄存器依赖与响应退休；完成计数、等待计数和其它 warp 的 issue 都必须与回读数值吻合。Reset 丢弃旧代 pending 响应后，同一卡的新命令不得被迟到写回污染；六卡还要分别核对计数归属。[U08](08-rv32-floating-point.md) 把精确 FP32 位结果与异常标志接到这一整数记分牌和设备执行路径上。
