# U04：同一公共 PC 怎样驱动 32 个 RV32 lane

> 本页 `tu-source mode=replace` 保留 U04 的 RV32 DISPATCH 历史文件片段，按 `part` 重放本章执行器；现行参考实现以 `examples/tutorial/reference/` 为准。

## 目标：让 DMA 上传的指令字真正执行

U03 已证明开发版内核能把 guest RAM 数据经 PCI DMA 送入本卡 BAR2，再通过四槽环、fence 与 INTx 确认成功。U04 在 U03 模块基础上构建新的累计程序，增加 `GPGPU_CMD_DISPATCH`：固定构建器把两份真实 RV32 汇编编成指令字，内核经 U03 DMA 上传程序、参数、A/B/C 数据。QEMU 设备从 VRAM 取指并运行一个 32-lane 软件 warp，最后内核经 DMA 读回输出逐项核对。

SIMT 在这里指多个逻辑 lane 共享一个指令流，却各有私有寄存器和访存地址。U04 执行器只有一个公共 PC、32 组各 32 个 RV32 整数寄存器，外层逐指令解码、内层按 lane 执行；几何固定为 grid 1×1×1、block 32×1×1。本章验收整数指令与 DMA 上传后的真实读回；浮点、分歧汇合、scoreboard、多 Warp、屏障和共享内存由后续单元逐步加入。

| 前驱交付 | U04 的新职责 | 固定测试观察 |
|---|---|---|
| U03 ring/seq/fence/reset | 接收 DISPATCH opcode | 成功/故障 seq 正确 |
| U03 单页 H2D/D2H | 上传程序/输入并回读结果 | 32 项数值吻合 |
| U03 INTx→PLIC→S 态 | 增加 KERNEL_DONE | kernel IRQ 计数增长 |
| U02 每卡 BAR2 backing | RV32 取指、LW/SW | 单卡及六卡各自输出 |
| 提供的 RV64 内核入口 | 链入 RV32 blob | provenance 能核对真实字节 |

实现文件分布在 `examples/tutorial/development/kernel/dispatch.c`、`development/device/tu_simt.c/.h` 和同一设备源 `tu_device.c` 的 S04 分支。固定程序来自 `tests/gpu/vec_add.S`、`probe.S`；固定断言来自 `tests/kernel/stage04.c` 与 `tests/device/stage04.c`。development 须完成 U01–U03 前驱及本章 TODO 后以自己的构建和运行结果验收。S04 与之前单元仍是一份固件加一份独立 QEMU 设备，可分别在 1 卡或 6 卡拓扑下运行。

## 先把 U03 的 DMA 环变成程序上传入口

本页所有 `tu-source` 路径仍相对 `examples/tutorial/development/`；本章目标为 `kernel/dispatch.c` 两段、`kernel/ring.c` 四段、`device/tu_simt.h` 一段、`device/tu_simt.c` 五段、`device/tu_device.c` 十段；同一路径的 part 按编号拼成完整文件，再覆盖已有开发版文件。`dispatch.c` 是新文件，`ring.c` 与 `tu_device.c` 则包含此前真实 DMA 路径及本章新增的 DISPATCH 分支，所以两者也完整展示，读者不必回到上一章另找缺失代码。构建器提供固定的 `tests/gpu/vec_add.S`、`probe.S` 和 RV32 到 ELF32、`.text` 二进制、RV64 只读 blob 的转换。先实现内核入口，使固定测试经 U03 DMA 上传代码、参数和输入。

下面两块拼接为完整的 `development/kernel/dispatch.c`。第一块沿用 U03 环的 DMA 描述符和成功 fence，上传代码的 staging 页只在提交完成后释放；失败时先 reset 确认停止设备访问。`DmaBuffer.cpu_addr` 是 RVOS CPU 指针，`phys_addr` 才进入设备可见 descriptor，这两个地址域不能互换。

<!-- tu-source unit=04 path=kernel/dispatch.c mode=replace part=1/2 -->
```c
#include "tu_contract.h"
#include <rvos/os.h>

int tu_dma_transfer(TuRing *ring, u64 guest_phys, u64 vram_offset,
                    u32 bytes, bool from_vram)
{
    GPGPUCommand command = {0};
    u64 seqno;

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = guest_phys;
    command.kernel_args = vram_offset;
    command.grid_dim[0] = bytes;
    command.flags = from_vram ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0;
    return tu_ring_submit(ring, &command, &seqno) == 0 ?
           tu_ring_wait(ring, seqno) : -1;
}

int tu_dispatch_upload(TuRing *ring, u64 offset, const u8 *code, u32 bytes)
{
    DmaBuffer page = {0};
    int result;

    if (!ring || !ring->card || !code || !bytes ||
        bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        (offset & 3U) || offset > TU_MAPPED_VRAM_SIZE ||
        bytes > TU_MAPPED_VRAM_SIZE - offset)
        return -1;
    if (dma_alloc_pages(0, &page) != 0)
        return -1;
    for (u32 i = 0; i < bytes; ++i)
        ((u8 *)page.cpu_addr)[i] = code[i];
    result = tu_dma_transfer(ring, page.phys_addr, offset, bytes, false);
    if (result != 0 && tu_ring_reset(ring) != 0) {
        tu_puts("TU S04 CODE CLEANUP FAIL: DMA page retained\n");
        return -1;
    }
    dma_free_pages(&page);
    return result;
}
```
<!-- /tu-source -->

`tu_dma_transfer` 只封装一次 U03 已实现的提交与等待，不在 CPU 端完成拷贝；真正访问 guest RAM 的仍是设备中的 `pci_dma_read/write`。程序上传在申请一页后逐字节填入 RVOS 可写 CPU 地址，再把同一页的物理地址交给 DMA descriptor。上传失败时 `tu_ring_reset` 若未确认，代码刻意保留那页并返回失败，避免设备继续触碰已回收物理内存。此处完整的成功条件是 DMA fence 而不是 `tu_ring_submit` 刚返回零。

第二块构造 DISPATCH 描述符，本阶段接受一个 32-lane block、零 shared；其它几何在入口返回错误。代码与参数位置都是本卡 BAR2 相对偏移，和前一个函数里 DMA 的 guest 物理地址解释不同。`tu_ring_submit` 分配新代 seqno，调用者只传入请求字段，不填写完成水位。

<!-- tu-source unit=04 path=kernel/dispatch.c mode=replace part=2/2 -->
```c
int tu_dispatch_launch_geometry(TuRing *ring, u64 code_offset,
                                u64 args_offset, u32 grid, u32 block,
                                u32 shared, u64 *seqno)
{
    GPGPUCommand command = {0};

    if (!ring || !ring->card || !seqno ||
        (code_offset & 3U) || (args_offset & 3U) ||
        code_offset >= TU_MAPPED_VRAM_SIZE ||
        args_offset >= TU_MAPPED_VRAM_SIZE ||
        grid != 1U || block != 32U || shared)
        return -1;
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.kernel_addr = code_offset;
    command.kernel_args = args_offset;
    command.grid_dim[0] = grid;
    command.grid_dim[1] = 1U;
    command.grid_dim[2] = 1U;
    command.block_dim[0] = block;
    command.block_dim[1] = 1U;
    command.block_dim[2] = 1U;
    command.shared_mem_size = shared;
    return tu_ring_submit(ring, &command, seqno);
}

int tu_dispatch_launch(TuRing *ring, u64 code_offset, u64 args_offset,
                       u64 *seqno)
{
    return tu_dispatch_launch_geometry(ring, code_offset, args_offset,
                                       1U, 32U, 0U, seqno);
}
```
<!-- /tu-source -->

`GPGPU_CMD_DISPATCH` 与 DMA 复用同一个 64 字节结构，但 `kernel_addr` 在这里是 VRAM 内的指令起点，`kernel_args` 是参数表位置。显式设置 y/z 维度为 1，零初始化留下其它未用位为零，设备端必须再次核查，不能只相信内核包装。这个阶段的 `geometry` 不接受其它 grid/block/shared 组合，固定测试中的 block=31 因此通过原始 MMIO 绕过内核包装送给设备验证。返回零仅表示 descriptor 已提交，仍要等 `tu_ring_wait` 看到同代成功 fence 才能读回结果。

## 扩展现有环的提交白名单和 IRQ 原因

U03 的 `ring.c` 只认物理 DMA；若此处只新增 `dispatch.c`，它的 DISPATCH 请求会在提交前被拒绝。下面四块拼成完整的 `development/kernel/ring.c`：原 DMA 检查原样保留，新增 opcode 只接受代码/参数在前 16 MiB、四字节对齐、grid1/block32/shared0 的组合。设备成功后会产生 KERNEL_DONE，内核也要启用对应 IRQ 位；这一位不是 U03 DMA_DONE 的别名。

`examples/tutorial/development/kernel/ring.c` 共四段，拼接后是本章受检 DISPATCH 的完整环模块。

<!-- tu-source unit=04 path=kernel/ring.c mode=replace part=1/4 -->
```c
#include "tu_contract.h"
#include <rvos/os.h>
#include <rvos/mmio.h>

static volatile u32 *tu_reg(const TuRing *ring, u32 offset)
{
    return (volatile u32 *)(ring->card->bar[0].addr + offset);
}

static u64 tu_read64(const TuRing *ring, u32 low, u32 high)
{
    u32 first, last, lo;

    do {
        first = *tu_reg(ring, high);
        lo = *tu_reg(ring, low);
        last = *tu_reg(ring, high);
    } while (first != last);
    return ((u64)last << 32) | lo;
}

static u16 tu_config_command(const TuPciDevice *card)
{
    u64 address = PCIE_ECAM_BASE + ((u64)card->bus << 20) +
                  ((u64)card->dev << 15) + ((u64)card->func << 12) +
                  PCI_CFG_COMMAND;
    return *(volatile u16 *)address;
}

static void tu_set_config_command(const TuPciDevice *card, u16 value)
{
    u64 address = PCIE_ECAM_BASE + ((u64)card->bus << 20) +
                  ((u64)card->dev << 15) + ((u64)card->func << 12) +
                  PCI_CFG_COMMAND;
    *(volatile u16 *)address = value;
}

int tu_ring_reset(TuRing *ring)
{
    u32 previous;

    if (!ring || !ring->card)
        return -1;
    previous = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    *tu_reg(ring, GPGPU_REG_GLOBAL_CTRL) = GPGPU_CTRL_RESET;
    mmio_mb();
    ring->generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    if (ring->generation != previous + 1U)
        return -1;
    mmio_acquire();
    ring->tail = 0;
    ring->next_seq = ((u64)ring->generation << 32) | 1U;
    return 0;
}
```
<!-- /tu-source -->

首段保留 U03 的 BAR0 定位、64 位水位稳定读取和 PCI BDF 配置地址计算，本章并未重新定义这些地址域。`tu_ring_reset` 写设备 RESET 后读回递增的 generation，再经 acquire 屏障把本地 TAIL 与下一 seqno 设到新代。旧代 fence 的高 32 位因此不能在新环误判成功，失败读回则不允许继续初始化。第二段才重建环并增加 KERNEL_DONE IRQ 位，四块必须依次拼接。

<!-- tu-source unit=04 path=kernel/ring.c mode=replace part=2/4 -->
```c
int tu_ring_init(TuRing *ring, const TuPciDevice *card, u64 offset,
                 u32 entries)
{
    u16 command;

    if (!ring || !card || entries < GPGPU_RING_MIN_ENTRIES ||
        entries > GPGPU_RING_MAX_ENTRIES || (entries & (entries - 1U)) ||
        (offset & (GPGPU_CMD_SIZE - 1U)) ||
        offset > card->bar[2].size ||
        (u64)entries * GPGPU_CMD_SIZE > card->bar[2].size - offset ||
        offset + (u64)entries * GPGPU_CMD_SIZE > TU_MAPPED_VRAM_SIZE)
        return -1;
    ring->card = card;
    ring->offset = offset;
    ring->entries = entries;
    if (tu_ring_reset(ring) != 0)
        return -1;
    command = tu_config_command(card);
    tu_set_config_command(card, command | PCI_CMD_MEM_SPACE |
                                 PCI_CMD_BUS_MASTER);
    if (!(tu_config_command(card) & PCI_CMD_BUS_MASTER))
        return -1;
    *tu_reg(ring, GPGPU_REG_RING_BASE_LO) = (u32)offset;
    *tu_reg(ring, GPGPU_REG_RING_BASE_HI) = (u32)(offset >> 32);
    *tu_reg(ring, GPGPU_REG_RING_SIZE) = entries;
    *tu_reg(ring, GPGPU_REG_RING_CTRL) = GPGPU_RING_ENABLE;
    *tu_reg(ring, GPGPU_REG_IRQ_ENABLE) = GPGPU_IRQ_DMA_DONE |
                                          GPGPU_IRQ_ERROR |
                                          GPGPU_IRQ_KERNEL_DONE;
    mmio_mb();
    return *tu_reg(ring, GPGPU_REG_RING_SIZE) == entries ? 0 : -1;
}
int tu_ring_submit(TuRing *ring, const GPGPUCommand *request, u64 *seqno)
{
    GPGPUCommand command;
    u32 head;

    if (!ring || !ring->card || !request || !seqno ||
        request->version != GPGPU_CMD_VERSION)
        return -1;
    if (request->opcode == GPGPU_CMD_DMA) {
        if ((request->flags & ~GPGPU_CMD_FLAG_DMA_FROM_VRAM) ||
            !request->grid_dim[0] ||
            request->grid_dim[0] > TU_DMA_PAGE_BYTES ||
            request->kernel_addr < KERNBASE ||
            request->kernel_addr >= PHYSTOP ||
            request->grid_dim[0] > PHYSTOP - request->kernel_addr ||
            request->grid_dim[0] > TU_DMA_PAGE_BYTES -
                (request->kernel_addr & (TU_DMA_PAGE_BYTES - 1U)) ||
            request->kernel_args > TU_VRAM_SIZE ||
            request->grid_dim[0] > TU_VRAM_SIZE - request->kernel_args ||
            (request->kernel_args < ring->offset +
                (u64)ring->entries * GPGPU_CMD_SIZE &&
             request->kernel_args + request->grid_dim[0] > ring->offset))
            return -1;
```
<!-- /tu-source -->

`tu_ring_init` 仍要求环槽完整落在 CPU 可映射的 BAR2 前 16 MiB，先 reset 再打开 PCI bus master 并写 BASE/SIZE/CTRL。它把 KERNEL_DONE 加进 IRQ enable，避免设备成功运行却只在内核看见 DMA_DONE。`tu_ring_submit` 前半沿用单页 guest 物理 DMA、BAR2 边界和环重叠检查，不能因加入解释器而放宽旧路径。DISPATCH 白名单与真正的 release、TAIL、doorbell 发布在下一段继续。

<!-- tu-source unit=04 path=kernel/ring.c mode=replace part=3/4 -->
```c
    } else if (request->opcode == GPGPU_CMD_DISPATCH) {
        if (request->flags ||
            request->kernel_addr >= TU_MAPPED_VRAM_SIZE ||
            request->kernel_args >= TU_MAPPED_VRAM_SIZE ||
            (request->kernel_addr & 3U) ||
            (request->kernel_args & 3U) ||
            request->shared_mem_size ||
            request->grid_dim[0] != 1U ||
            request->block_dim[0] != 32U ||
            request->grid_dim[1] != 1U ||
            request->grid_dim[2] != 1U ||
            request->block_dim[1] != 1U ||
            request->block_dim[2] != 1U)
            return -1;
    } else {
        return -1;
    }
    if (*tu_reg(ring, GPGPU_REG_RESET_GENERATION) != ring->generation ||
        *tu_reg(ring, GPGPU_REG_ERROR_STATUS))
        return -1;
    head = *tu_reg(ring, GPGPU_REG_RING_HEAD);
    if ((u32)(ring->tail - head) >= ring->entries ||
        ring->next_seq == ~(u64)0)
        return -1;
    command = *request;
    command.seqno = ring->next_seq++;
    *((volatile GPGPUCommand *)(ring->card->bar[2].addr + ring->offset +
        (ring->tail & (ring->entries - 1U)) * GPGPU_CMD_SIZE)) = command;
    mmio_release();
    *tu_reg(ring, GPGPU_REG_RING_TAIL) = ++ring->tail;
    *tu_reg(ring, GPGPU_REG_RING_CTRL) = GPGPU_RING_ENABLE;
    mmio_mb();
    *(volatile u32 *)ring->card->bar[4].addr = 1U;
    *seqno = command.seqno;
    return 0;
}

int tu_ring_wait(TuRing *ring, u64 seqno)
{
    if (!ring || !ring->card || (u32)(seqno >> 32) != ring->generation)
        return -1;
    for (u32 spins = 0; spins < 20000000U; ++spins) {
        u32 generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
        u32 error = *tu_reg(ring, GPGPU_REG_ERROR_STATUS);
        u64 fault = tu_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                             GPGPU_REG_FAULT_SEQ_HI);
        u64 completed = tu_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                                 GPGPU_REG_COMPLETED_SEQ_HI);

        if (generation != ring->generation || error || fault)
            return -1;
        if (completed >= seqno) {
            mmio_acquire();
            return 0;
        }
    }
```
<!-- /tu-source -->

DISPATCH 分支把 `kernel_addr` 和 `kernel_args` 当 BAR2 内的代码、参数 offset，而不是 DMA 的 guest 物理地址。它拒绝未知 flags、未对齐地址、共享内存和非 grid1/block32 形状；DMA 分支仍按上一段自身规则处理。两类命令共同核设备代际与错误、环空位和 seqno 上限，再写 64 字节槽、release 发布 TAIL 并敲 doorbell。`tu_ring_wait` 只有观察到本代成功 completed fence 并完成 acquire 才返回零；故障或代际改变会提前失败。

<!-- tu-source unit=04 path=kernel/ring.c mode=replace part=4/4 -->
```c
    return -1;
}
```
<!-- /tu-source -->

最后一小段收束 `tu_ring_wait` 的有界轮询：二千万次读取仍没有本代完成水位时返回失败，不能把超时解释成成功。它必须接在前三段后，才能形成完整可编译的 `kernel/ring.c`。调用者在失败后不得立即释放可能仍由设备引用的 DMA staging 页，须沿现有 reset/quiet 路径收口。此处没有新增第二套环或独立 GPU 队列。

完整环文件保留 U03 的 DMA 路径，并在相同提交入口增加第二种 opcode 白名单。DMA 仍受单页 guest 物理地址和环重叠检查；DISPATCH 的 `kernel_addr` 则按 VRAM 代码 offset 验证，不能错套物理 RAM 上下界。两种命令继续共用 generation、HEAD/TAIL 占用、release、doorbell 和 `tu_ring_wait`。负例直接写原始 MMIO，仍由下一节的设备解码二次把关，不能仅靠内核条件通过。

## 给设备新增真正逐指令执行的 RV32 子集

新增头文件 `development/device/tu_simt.h`，让设备 ring 只依赖一个返回成功/失败的解释器接口。`issues` 在 U04 只是局部诊断状态，没有新增公开 MMIO 统计寄存器；U05 才定义分歧观察面。头文件包含共享 64 字节命令结构，解释器入参是本卡 VRAM backing、容量和当前 descriptor，而不是 host 端 A/B/C 数组。

`examples/tutorial/development/device/tu_simt.h` 是一段完整头文件，声明本章软件 SIMT 解释器接口。

<!-- tu-source unit=04 path=device/tu_simt.h mode=replace part=1/1 -->
```c
#ifndef TU_SIMT_H
#define TU_SIMT_H

#include <stdbool.h>
#include <stdint.h>
#include "../../../shared/gpgpu_abi.h"

typedef struct TuSimtStats {
    uint32_t issues;
} TuSimtStats;

/* U04 runs one uniform-PC 32-lane warp. A fault may leave earlier stores,
 * but the caller must never publish a success fence after false. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats);

#endif
```
<!-- /tu-source -->

`vram` 是 QEMU 设备可访问的本卡 BAR2 backing 指针，不是 RVOS CPU 指针。函数返回 true 只表示一个受检 RV32 程序经 EBREAK 正常结束，是否发布 fence 仍由调用它的 `tu_ring_tick` 决定。false 可以发生在 descriptor、取指、解码、访存或指令预算边界；调用者必须记 KERNEL_FAULT 而非继续退休。发生错误前已经执行的 SW 可能留在 VRAM，当前接口没有事务回滚承诺。

以下五块按序拼成完整的 `development/device/tu_simt.c`。第一块定义 32 位 little-endian 取写字、符号扩展与四字节范围检查；这些是指令解释器自己的地址边界，不能让任意 host 指针算术跳出 4 GiB BAR2。代码采用 `uint32_t` 做加减与位移，避免借宿主有符号溢出规定 RV32 算术。

`examples/tutorial/development/device/tu_simt.c` 共五段，按序拼接成完整解释器实现。

<!-- tu-source unit=04 path=device/tu_simt.c mode=replace part=1/5 -->
```c
#include "qemu/osdep.h"
#include "tu_simt.h"

#define TU_LANES 32U
#define TU_REGS 32U
#define TU_MAX_INSTRUCTIONS 128U
#define TU_CSR_MHARTID 0xf14U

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

static bool tu_word_in_vram(uint64_t size, uint32_t at)
{
    return !(at & 3U) && at <= size && 4U <= size - at;
}
```
<!-- /tu-source -->

`tu_word_in_vram` 同时检查对齐与尾部容量，供取指、LW 和 SW 共用。`tu_read_word`/`tu_write_word` 显式拼装小端字，保证 RV32 的四字节内存语义不依赖宿主字节序。`tu_sext` 把 12/21 位立即数变成对应的 32 位位型，后续按无符号模 2³² 加法执行。这三个 helper 定义本章的软件访存与立即数语义。

<!-- tu-source unit=04 path=device/tu_simt.c mode=replace part=2/5 -->
```c
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats)
{
    uint32_t regs[TU_LANES][TU_REGS] = {{0}};
    uint32_t pc;

    if (!vram || !command || !stats ||
        command->version != GPGPU_CMD_VERSION ||
        command->opcode != GPGPU_CMD_DISPATCH || command->flags ||
        command->grid_dim[0] != 1U || command->grid_dim[1] != 1U ||
        command->grid_dim[2] != 1U ||
        command->block_dim[0] != TU_LANES ||
        command->block_dim[1] != 1U || command->block_dim[2] != 1U ||
        command->shared_mem_size ||
        command->kernel_addr > UINT32_MAX ||
        command->kernel_args > UINT32_MAX ||
        (command->kernel_addr & 3U) || (command->kernel_args & 3U))
        return false;
    pc = (uint32_t)command->kernel_addr;
    stats->issues = 0;
    for (uint32_t lane = 0; lane < TU_LANES; ++lane)
        regs[lane][10] = (uint32_t)command->kernel_args;

    for (uint32_t step = 0; step < TU_MAX_INSTRUCTIONS; ++step) {
        uint32_t ins, opcode, rd, rs1, rs2, funct3, funct7;
        uint32_t imm = 0, next_pc = pc + 4U;

        if (!tu_word_in_vram(vram_size, pc))
            return false;
        ins = tu_read_word(vram, pc);
        if (ins == 0x00100073U)
            return true; /* EBREAK ends the whole uniform warp. */
        stats->issues++;
        opcode = ins & 0x7fU;
        rd = (ins >> 7) & 31U;
        funct3 = (ins >> 12) & 7U;
        rs1 = (ins >> 15) & 31U;
        rs2 = (ins >> 20) & 31U;
        funct7 = ins >> 25;
```
<!-- /tu-source -->

这段为每个 lane 建一组私有 x0..x31，所有 lane 共用一个 `pc`，因此外层循环每次只取解一条指令。`a0` 即 x10 初始化为参数表 VRAM 偏移，A/B/C 地址由程序里的 LW 再读取。EBREAK 在此模型中结束整个 warp，128 次 issue 预算让无限 JAL 有界退出并报告故障。

<!-- tu-source unit=04 path=device/tu_simt.c mode=replace part=3/5 -->
```c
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
        case 0x33U: /* ADD, SUB */
            if (funct3 != 0U || (funct7 != 0U && funct7 != 0x20U))
                return false;
            break;
        case 0x6fU: { /* JAL */
            uint32_t raw = ((ins >> 31) << 20) |
                (((ins >> 12) & 0xffU) << 12) |
                (((ins >> 20) & 1U) << 11) |
                (((ins >> 21) & 0x3ffU) << 1);

            next_pc = pc + tu_sext(raw, 21U);
            if (next_pc & 3U)
                return false;
            break;
        }
        case 0x73U: /* CSRRS rd,mhartid,x0 only */
            if (funct3 != 2U || rs1 != 0U ||
                (ins >> 20) != TU_CSR_MHARTID)
                return false;
            break;
        default:
            return false;
        }
```
<!-- /tu-source -->

解码严格区分 load/store、整数立即数、整数寄存器运算、无条件 JAL 与唯一只读 CSR 形式。有效 LW/SW 必须是 word funct3=2，shift-immediate 还要确认高七位为零，不能把坏编码当成其它合法操作。`CSRRS rd,mhartid,x0` 只把当前 lane 号返回到 rd，不允许 CSRRW 或任意 CSR 号伪装为 lane。JAL 的目标用 21 位立即数按 RV32 位型计算并验四字节对齐，`jal x0,0` 最终会撞上 128 次预算而失败。

<!-- tu-source unit=04 path=device/tu_simt.c mode=replace part=4/5 -->
```c
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            uint32_t *r = regs[lane];
            uint32_t value = 0;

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
            case 0x13U:
                switch (funct3) {
                case 0U: value = r[rs1] + imm; break;
                case 4U: value = r[rs1] ^ imm; break;
                case 7U: value = r[rs1] & imm; break;
                case 1U: value = r[rs1] << rs2; break;
                case 5U: value = r[rs1] >> rs2; break;
                }
                break;
```
<!-- /tu-source -->

每个 lane 的 `r` 都是独立寄存器组，LW/SW 有效地址也要对该 lane 独立验对齐和 BAR2 容量。若某 lane 的 SW 已发生，下一 lane 才发现无效地址，函数会返回 false，但已写的字节可能可见；完成协议只保证 fault 不发布成功 fence。整数计算使用 `uint32_t`，所以 `-7` 与 `-85` 立即数按位型运算，probe 可精确比较环绕后的输出。这里从 VRAM 读写的是每条 RV32 指令的效果，不是 host C 预先计算的 A+B 数组。

<!-- tu-source unit=04 path=device/tu_simt.c mode=replace part=5/5 -->
```c
            case 0x33U:
                value = funct7 == 0U ? r[rs1] + r[rs2] :
                                        r[rs1] - r[rs2];
                break;
            case 0x6fU:
                value = pc + 4U;
                break;
            case 0x73U:
                value = lane;
                break;
            }
            if (opcode != 0x23U && rd != 0U)
                r[rd] = value;
            r[0] = 0U;
        }
        pc = next_pc;
    }
    return false;
}
```
<!-- /tu-source -->

ADD/SUB 的选择只由合法 funct7 决定，JAL 把原下一 PC 写回非零 rd，CSR 返回该 lane 的逻辑编号。x0 写回被丢弃且每次执行后保持零，probe 中显式 `addi x0,x0,123` 才不能污染 SUB 输入。全部 lane 完成一条指令后公共 PC 才更新，故这不是“lane0 跑完整程序再跑 lane1”的串行解释器。若 128 次内没遇到 EBREAK，返回 false 交由设备记录 KERNEL_FAULT，不给无限循环成功 fence。

## 把 DISPATCH 接回同一设备环

解释器只返回执行结果，不能自己直接修改 ring fence；U03 的设备 `tu_ring_tick` 是唯一退休命令的位置。下面十块依次拼成完整 `development/device/tu_device.c`，其中保留 U03 的 BAR、DMA 与 IRQ 路径，并加入 `tu_simt.h`、每卡解释器统计和 DISPATCH 分支。每次 DISPATCH 先验版本与严格递增 seq，再执行来自本卡 VRAM 的代码；true 才置 KERNEL_DONE，并沿共同尾部更新 last/completed 后刷新 INTx。false 则记录 KERNEL_FAULT/fault_seq 并停止消费，更高 seq 不能越过错误退休。

`examples/tutorial/development/device/tu_device.c` 共十段，拼接后替换设备文件并接入解释器。

<!-- tu-source unit=04 path=device/tu_device.c mode=replace part=1/10 -->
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

首段在 U03 的每卡 ring/IRQ 状态旁加入 `TuSimtStats`，并包含本章 `tu_simt.h` 的解释器接口。代码与参数仍来自本卡 BAR2，`vram_ptr` 是 QEMU 对这张卡 RAM backing 的内部指针，不是用户可传的 host 地址。原 DMA 暂存页、故障序号和 reset generation 保持原有归属，单靠结构新增不会发布成功 fence。后续设备片段才将 DISPATCH 接进环 tick，十块按序拼接后方可覆盖本文件。

<!-- tu-source unit=04 path=device/tu_device.c mode=replace part=2/10 -->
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

这段保留 U03 的 INTx 电平更新、故障记账和 ring 几何验证，并没有为解释器开第二条完成通道。`tu_fault` 置 ERROR IRQ 并停环，`tu_ring_configured` 拒绝未启用、非二次幂槽数或越出 BAR2 的环。DISPATCH 和 DMA 因此会受同一环配置与故障边界约束。每条命令的地址、字段和执行结果仍须由后续片段分别检查。

<!-- tu-source unit=04 path=device/tu_device.c mode=replace part=3/10 -->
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

U03 的 `tu_dma_command` 仍逐项核单页 guest 物理范围、BAR2 offset、环重叠和 PCI bus master，不会因新增 DISPATCH 而放行越界 DMA。H2D 经 `pci_dma_read` 后才写 BAR2，D2H 则经 `pci_dma_write` 返回客体；只有 `MEMTX_OK` 才算搬运成功。末尾开始定义 `tu_ring_tick`，先拒绝 faulted 或配置失效的环。下一段在同一函数中分派 DMA 与 RV32 DISPATCH，两种成功都要经过共同的 completed 更新。

<!-- tu-source unit=04 path=device/tu_device.c mode=replace part=4/10 -->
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

环 tick 先复制当前 64 字节描述符并推进 HEAD，再核命令版本及严格递增 seq；HEAD 本身不是完成证据。DISPATCH 清本次统计，调用 `tu_simt_execute` 解释 BAR2 中的 RV32 指令，失败记 KERNEL_FAULT 并停止后续消费。成功置 KERNEL_DONE；DMA 仍沿原函数执行并置 DMA_DONE，二者最后才共同写 `last_seq`、`completed_seq` 并刷新 INTx。未知 opcode 进入 INVALID_CMD，不得伪造成功 fence。

<!-- tu-source unit=04 path=device/tu_device.c mode=replace part=5/10 -->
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

`tu_reset` 先取消本卡待执行 BH，再清环、完成/故障水位和 IRQ/错误状态。它也清本次 `simt_stats` 并递增 reset generation，旧代 seq 不可能借新 completed 水位通过内核等待。最后更新 INTx 以撤下旧电平，不能把 reset 当成此前 RV32 store 的事务回滚。下一段的 BAR0 读取暴露这些已更新的设备状态。

<!-- tu-source unit=04 path=device/tu_device.c mode=replace part=6/10 -->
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
    default:
        return 0;
    }
}
```
<!-- /tu-source -->

BAR0 读入口继续公布设备身份、显存容量、ring/IRQ 与完成、故障序号，版本随本次 `TU_STAGE` 编译。完成水位拆成低、高两个寄存器，RVOS 内核仍要用高低高方式避免撕裂读取。此时 `GLOBAL_STATUS` 仅区分 READY 和 ERROR，解释器的局部统计尚未作为新寄存器输出。读取不推进 HEAD，也不会 ACK KERNEL_DONE；只有后续 BAR0 写入口会改变 mask 或原因位。

<!-- tu-source unit=04 path=device/tu_device.c mode=replace part=7/10 -->
```c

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
        card->ring_base = (card->ring_base & 0xffffffffULL) |
                          ((uint64_t)word << 32);
        break;
    case GPGPU_REG_RING_SIZE:
        if ((card->ring_ctrl & GPGPU_RING_ENABLE) &&
            card->ring_size != word) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
```
<!-- /tu-source -->

BAR0 写入口在既有 DMA_DONE/ERROR 掩码上加入 KERNEL_DONE，使 RV32 成功能沿相同 INTx 线到达内核。`IRQ_ACK` 只清指定原因，不能擦掉 completed fence；RESET 则进入前段的设备收口函数。ring 启用后若试图改变 BASE 或 SIZE，会记录 RING_FAULT，防止已有槽被按新几何解释。下一段继续 TAIL/CTRL 和门铃的边界，不能把两个片段拆成独立写函数。

<!-- tu-source unit=04 path=device/tu_device.c mode=replace part=8/10 -->
```c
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


static const MemoryRegionOps tu_control_ops = {
    .read = tu_control_read,
    .write = tu_control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};
```
<!-- /tu-source -->

写 TAIL 时设备仍核现有占用和新增距离，拒绝倒退、溢出或未配置环；写 CTRL 也不能在启用后暗改含义。BAR4 门铃再核 offset、宽度、值及 fault 状态，合法时只调度本卡 BH，不在 MMIO 回调里直接执行或发布完成。未知 BAR0 写或坏门铃留可读错误，固定测试可绕过内核包装直接核设备拒绝。`tu_control_ops` 保留四字节 little-endian 控制访问，下一段将其注册到 PCI BAR。

<!-- tu-source unit=04 path=device/tu_device.c mode=replace part=9/10 -->
```c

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

static void tu_device_exit(PCIDevice *pdev)
{
    TuDeviceState *card = TU_DEVICE(pdev);

    qemu_bh_cancel(card->ring_bh);
    qemu_bh_delete(card->ring_bh);
    card->ring_bh = NULL;
    pci_irq_deassert(pdev);
}
```
<!-- /tu-source -->

BAR4 的 `MemoryRegionOps` 保留四字节 little-endian 门铃写和未支持读取返回零，不能拿读取当完成 fence。`realize` 为每个 PCI 实例分别建 BAR0、稀疏 BAR2、BAR4 和处理 ring 的 BH；若 BAR2 RAM 创建失败，`errp` 使创建中止。`vram_ptr` 仅供 QEMU 内部解释器与 DMA 路径读取本卡 backing，不是 guest 的 CPU 指针。`exit` 取消/删除 BH 并撤下 INTx，避免设备销毁后迟到回调访问旧对象。

<!-- tu-source unit=04 path=device/tu_device.c mode=replace part=10/10 -->
```c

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

最后一段将 `realize` 和 `exit` 接到 PCI 类，并保留 U03 的 vendor/device/class 身份。`TypeInfo` 使用 `TuDeviceState` 的实例大小，`type_init` 才把当前阶段设备注册到 QEMU。类型注册本身不运行 RV32；只有 ring tick 领取 DISPATCH 后才调用解释器，并按结果发布 fence 或 fault。十个 part 合起来就是本章完整 `device/tu_device.c`，可覆盖 U03 的同名文件。

新增分支不删除 U03 的 DMA 分支，程序代码和输入才可以继续经 PCI DMA 上传。`tu_simt_execute` 不接收 host A/B/C 指针，只拿本卡 `vram_ptr`、BAR2 容量和 descriptor，避免设备 C 直接代算固定答案。成功时先置 KERNEL_DONE 原因，随后共同尾部写成功 fence，最后让外部 INTx 反映 status 与 enable；不能把 HEAD 已进视为 kernel 成功。reset 会清解释器局部统计与旧中断状态；当前没有独立 worker，退出 BH 的生命周期仍由 U03 设备代码负责。

## 从 RV32 源到 VRAM 指令，不跳过任何身份

构建器对两份 `.S` 使用 `-march=rv32i_zicsr -mabi=ilp32`，各自链接 ELF32，再只抽 `.text` 为原始二进制，最后以 `.incbin` 放入 RV64 内核只读数据。当前 vec_add 的 14 条 32 位指令是 56 字节，probe 的 13 条是 52 字节；大小和哈希应以本轮 `gpu-blobs.json` 为准。设备不解析 ELF header，也不会执行 RV64 内核指令；它从 `kernel_addr` 指定的 BAR2 偏移开始按小端读取每个 32 位指令字。

> **示意片段**：示意 RV32 指令字经上传进入 VRAM，再由派发地址读取。

```asm
.option norvc
.option norelax
.section .text
.globl _start
_start:
    lw    a1, 0(a0)
    lw    a2, 4(a0)
    lw    a3, 8(a0)
    csrrs t0, mhartid, x0
```

这是 `vec_add.S` 的开头；`norvc` 不让编译器引入当前解释器未实现的 16 位压缩指令，`norelax` 避免链接时改变预期代码形状。每个 lane 的 `a0` 初值相同，指向 VRAM 内的三项参数表，三次 LW 得到 A/B/C 的 VRAM 偏移。这里的 `mhartid` 由设备解释器定义为 lane 0..31，而不是 RV64 S 态 CPU 的 hart CSR 值。程序随后计算 `lane*4`，读两个 u32、相加、写出并以 EBREAK 结束整个 warp。

| 位置或对象 | 本单元实例 | 谁解释它 |
|---|---:|---|
| RV64 staging 页 | `DmaBuffer.cpu_addr/phys_addr` | CPU 准备字节、设备 DMA 访 RAM |
| vec_add 代码 | BAR2 offset `0x40000` | RV32 取指 PC |
| 三项参数表 | BAR2 offset `0x50000` | 每个 lane 初始 a0 |
| A、B、C | `0x51000/0x52000/0x53000` | RV32 LW/SW 数据地址 |
| probe 代码/参数/输出 | `0x60000/0x61000/0x62000` | 第二程序及其结果 |

表中 BAR2 数值是本卡显存的相对偏移；CPU 虚拟指针、GPUVA 和 BO handle 分属其它地址域。descriptor 在 DMA opcode 下用 `kernel_addr` 存 guest 物理地址，在 DISPATCH opcode 下用它存代码 VRAM offset；先识别 opcode 再解释字段。参数表三个 u32 是设备数据，若误填 `page.phys_addr`，解释器会按 VRAM 偏移访问错误位置。所有正向偏移都在 U02 已映射的前 16 MiB，且避开 U03 的 `0x10000` 命令环。

## 正向路径由 DMA 上传并回读

`reference/kernel/dispatch.c:tu_dma_transfer` 复用 U03 的 `tu_ring_submit` 和 `tu_ring_wait`。`tu_dispatch_upload` 为程序字节单独申请一页 staging RAM，把指令复制到 CPU 地址，经 H2D 描述符送进 BAR2；成功 fence 后才释放。固定测试的数据 staging 页由 `tu_test_stage04` 持有：参数、A/B 与初始 C 依次 H2D，DISPATCH 后 C 和 probe 输出 D2H，再从 CPU 页复制进本地数组比较。负例通过直接写 BAR2 注入坏指令检查设备拒绝；正向验收始终核对 H2D 上传、DISPATCH 与 D2H 回读。

> **示意片段**：示意 SIMT 测试先提交 DMA 上传程序与数据，再提交执行命令。

```c
GPGPUCommand dma = {0};
dma.version = GPGPU_CMD_VERSION;
dma.opcode = GPGPU_CMD_DMA;
dma.kernel_addr = page.phys_addr;
dma.kernel_args = code_offset;
dma.grid_dim[0] = code_bytes;
if (tu_ring_submit(ring, &dma, &seqno) != 0 ||
    tu_ring_wait(ring, seqno) != 0)
    return -1;
```

这段是程序上传路径的命令形状，真实实现由 `tu_dma_transfer` 构造。`code_bytes` 来自本轮嵌入 blob 的 start/end 差值，必须非零、四字节整数倍且不超过一页；设备看到的是原始 RV32 `.text`，不是 ELF header。失败时上传函数先 reset 环，确认旧 DMA 不会继续访问页后才能释放；若 reset 失败，就保留页并打印清理失败。固定测试的共享 staging 页也在所有涉及的环 reset 成功后才释放。

`tu_dispatch_launch` 再构造 DISPATCH descriptor：代码/参数偏移、grid 1/1/1、block 32/1/1、shared=0、flags=0。`tu_ring_submit` 填入本代 seq、写槽、发布 TAIL 和 doorbell，设备 BH 先验证版本与 seq 严格递增，再在 DISPATCH 分支调用 `tu_simt_execute`。它返回 true 才更新完成 fence 与 KERNEL_DONE 中断；返回 false 则记录 KERNEL_FAULT/fault_seq 并立刻停止后续消费，不可误发布成功 fence。

> **示意片段**：说明 Dispatch 几何字段与 DMA 上传后的程序地址共同进入命令。

```c
command.version = GPGPU_CMD_VERSION;
command.opcode = GPGPU_CMD_DISPATCH;
command.kernel_addr = code_offset;
command.kernel_args = args_offset;
command.grid_dim[0] = command.grid_dim[1] = command.grid_dim[2] = 1U;
command.block_dim[0] = 32U;
command.block_dim[1] = command.block_dim[2] = 1U;
return tu_ring_submit(ring, &command, seqno);
```

这是 `reference/kernel/dispatch.c` 的主要字段；未写字段由零初始化留为 0。`kernel_addr` 与 `kernel_args` 在当前内核提交子集要求四字节对齐、落在 CPU 已映射的 BAR2 前 16 MiB；设备解释器再次检查 32 位可表示和指令/数据访问边界。没有 GPUVA 页表、context 或用户流，不能把固定几何和 `flags=0` 解释成已支持这些功能。旧 U03 DMA 命令在同一环继续工作，S04 的累计构建会先跑 U03 固定测试。

## U04 的同 PC 执行与 32 组私有寄存器

本页新增的 `development/device/tu_simt.c` 用 `regs[32][32]` 保存每个 lane 的 x0..x31，却只保存一个公共 `pc`。独立 `UNIT=04` 镜像因此要求这三十二个 lane 同步经过受支持的指令子集，外层最多取解执行 128 条指令。每组寄存器独立计算 LW/SW 有效地址并检查对齐和 BAR2 范围；任一 lane 失败会让整条 dispatch 失败，此前写入不承诺回滚。U05 将另行加入分歧路径和不同预算，不能把后续编译配置的状态反写进本阶段代码。

源码开头把 `a0` 即 x10 初始化为参数 VRAM offset；后续每条指令在循环中对 32 组寄存器各执行一次，再更新唯一的 PC。x0 无论指令试图写入什么都保持零，`probe.S` 的显式 x0 写入正是固定证据。`mhartid` 只接受 `CSRRS rd,mhartid,x0` 形式，并返回当前 lane ID，其它 CSR 编码会失败。U04 的 JAL 对全体 lane 产生同一个下一 PC，EBREAK 结束整个 warp，所以这个镜像没有条件分支重汇合。

| 当前接受的指令 | 需要守住的编码边界 | 固定证据 |
|---|---|---|
| LW/SW | funct3=word、地址四字节对齐 | vec_add 与 misaligned 负例 |
| ADDI/XORI/ANDI | 12 位符号扩展 | probe 的负立即数 |
| SLLI/SRLI | funct7 为合法值、移位 0..31 | probe 的 shift31 与坏编码 |
| ADD/SUB | funct3/funct7 组合明确 | vec_add 与 probe |
| JAL | 公共目标、128 步预算 | `jal x0,0` 负例 |
| CSRRS mhartid,x0 | 只读、返回 lane | 两个正向程序与坏 CSR |
| EBREAK | 整 warp 结束 | 成功 fence 的前提 |

这张表界定 U04 受检的 RV32I+Zicsr 指令子集。软件循环按 lane 执行同一条指令，128 次预算限制无终止程序占用 QEMU BH；未支持编码返回故障并阻止成功 fence。[U05](../part-02-simt-execution/05-simt-control-flow.md) 在这个执行器上加入分歧与汇合，浮点和 scoreboard 分别由后续章节实现。

[RISC-V RV32I 规范](https://docs.riscv.org/reference/isa/v20260120/unpriv/rv32.html)是 32 位寄存器、x0、立即数与整数指令编码的依据。U04 采用正文列明的子集，并约定 32-lane 公共 PC、`mhartid` 返回 lane 号、EBREAK 结束 dispatch。设备把 EBREAK 当作程序完成标记，错误编码则走 KERNEL_FAULT；这一执行合同由固定程序和负例共同验收。

### 一次取指怎样作用于三十二组状态

以 vec_add 的 `csrrs t0,mhartid,x0` 为例，公共 PC 先从 BAR2 取到一个 32 位指令字，解出 opcode、funct3、rs1 和 CSR 号。设备在同一条指令上循环 lane=0..31，把当前 lane 编号写入各自的 `t0`，随后公共 PC 才前进 4。下一条移位指令也只取一次，但会分别读取每组 `t0`，于是得到 0、4、8……124 的字节偏移。若把外层循环改成“lane 0 完整跑到 EBREAK，再跑 lane 1”，某些输出可能仍碰巧相同，却不再满足当前公共 PC 的执行模型。

```text
pc = code + 4*k
ins = little_endian_u32(vram[pc..pc+3])
decode(ins) -> one opcode, one next_pc
for lane in 0..31:
    operate(regs[lane], ins, vram)
pc = next_pc
```

独立 U04 镜像在一个 QEMU bottom half 内选取同 PC 活跃组并逐 lane 更新，一次 dispatch 共享 128 次 issue 预算；后续累计镜像会改变控制流与预算。每组寄存器的 a0 指向同一参数表，基址加 lane 偏移后落在不同数据字。任一 lane 发现地址或编码错误就返回失败；此前完成的写入可留在 BAR2，但成功 fence 不发布。

RV32 寄存器和内存字都按 32 位无符号位型计算，负立即数是先符号扩展到 32 位再参与加法或 XOR。例如 `ADDI -7` 对 lane0 产生 `0xfffffff9`，并非 QEMU 宿主的负地址；地址访问前还要检查四字节对齐与 BAR2 范围。左移 31 再逻辑右移 31 提取最低位，不应把结果做算术右移。`x0` 写入在寄存器更新时被丢弃，每条执行后仍归零，probe 正是针对这个不变量设置了显式写 x0 的指令。

| 指令时点 | 公共值 | lane0 私有值 | lane31 私有值 |
|---|---:|---:|---:|
| `CSRRS mhartid` 后 | PC 同步前进 | `t0=0` | `t0=31` |
| `SLLI t0,t0,2` 后 | 同一新 PC | `t0=0` | `t0=124` |
| A 元素 LW 时 | 同一 LW 指令 | `A+0` | `A+124` |
| C 元素 SW 时 | 同一 SW 指令 | `C+0` | `C+124` |

表里 `A+124` 是 VRAM 偏移的算术结果，设备由参数表和 lane 索引计算该位置。若某项参数表放错地址，三十二个 lane 可能同时访问另一块合法 VRAM，因此正向逐项核对数值。U04 使用公共 PC 和 JAL 目标；条件 branch opcode 在本级返回 KERNEL_FAULT。每 lane PC 与分歧汇合由 U05 加入。

## 两个真实程序给出不同的答案约束

`vec_add.S` 对每个 lane 从 A/B 分别 LW，再 ADD 后 SW 到 C。测试每卡跑两轮：`A[i]=ordinal*1000+round*101+i`，`B[i]=round*17+63+3*i`，C 起始为 `0xdeadbeef`。因此期望 `C[i]=ordinal*1000+round*118+63+4*i`；不同 lane、轮次、卡号都影响值，不能用同一个常数填满 C 通过。两轮数据与第二程序都走相同的 DMA→DISPATCH→DMA 链。

| card/round/lane | A | B | 期望 C |
|---|---:|---:|---:|
| 0/1/0 | 101 | 80 | 181 |
| 0/1/31 | 132 | 173 | 305 |
| 0/2/0 | 202 | 97 | 299 |
| 5/2/31 | 5233 | 190 | 5423 |

这四行只帮助推导公式，固定测试实际逐项检查全部 32 个 lane。C 先经 H2D 放入哨兵，程序写后再经 D2H 回 CPU 页，未执行或只写少数 lane 会留下可见旧值。若把 A/B 的 lane 项设成刚好抵消，使所有输出相同，就可能漏掉错误的 lane 索引；当前输入刻意让 `4*i` 留在结果中。六卡时 ordinal 又让显存后备存储被错误共用的情况难以假通过。

`probe.S` 进一步测试 x0、`ADDI -7`、`XORI -85`、SUB 以及左移 31 再右移 31。输出公式按 u32 模数为 `((lane-7U) ^ (u32)-85) + (lane&1U)`，某些结果接近 2³² 是正常的无符号显示。它不是第二次 host 加法模板，而是实际 52 字节 RV32 程序；若解释器仅特别识别 vec_add 指令字并直接调用 C 加法，probe 的逐 lane 结果就没有来源。

> **示意片段**：示意两份 RV32 程序以不同算术路径产生可比较结果。

```asm
addi x0, x0, 123
addi t1, t0, -7
xori t1, t1, -85
sub  t1, t1, x0
slli t2, t0, 31
srli t2, t2, 31
add  t1, t1, t2
```

这是 `tests/gpu/probe.S` 的运算核心，`t0` 先由 `CSRRS mhartid` 得到 lane 编号。若 x0 被错误写成 123，SUB 会改变所有结果；若负立即数或移位编码实现错，逐项比较会在具体 lane 失败。程序的 SW 与 vec_add 使用同一 VRAM 边界检查。测试不只要求程序返回，还要求每个输出与 u32 公式一致，避免误把 EBREAK 当“运算自动正确”。

## KERNEL_DONE 与九类负例约束成功边界

设备成功 dispatch 后设置 KERNEL_DONE 状态，再在成功 fence 写完后更新外部 INTx；U04 内核 ring 初始化把这一 IRQ 位加入 enable。正向测试上传代码后先 ACK 之前的 DMA_DONE，再将 mask 设成 KERNEL_DONE|ERROR、记录本卡 IRQ hit；随后执行 vec_add 两轮和 probe，要求计数增长。ACK 与 mask 将本次观测限定为 Kernel 完成中断，D2H 数值比较独立验证计算结果。

固定设备测试在正向环已排空后直接写入无效 descriptor 或坏代码，逐条要求 `GPGPU_ERR_KERNEL_FAULT`、`FAULT_SEQ=本命令`、`COMPLETED_SEQ` 不增长、`tu_ring_wait` 失败，然后 reset。九类入口分别是非法指令、未对齐取指、越过 32 位代码边界、block X=31、有效 LW/SW 但有效地址加 2 未对齐、非法 SLLI 高位、其它 CSR 形式、以及 `jal x0,0` 超过 128 步。有效 LW/SW 的负例在执行期失败，不是内核先拒绝一个未对齐的 descriptor 参数。

| 故障位置 | 示例 | 不得发生的结果 |
|---|---|---|
| 取指编码/地址 | 全 1 指令或 `0x40002` | 当成合法 NOP/成功 |
| 32 位地址边界 | code=`4GiB` | 截断成 0 重试 |
| 几何 | block X=31 | 静默按 32 lane 执行 |
| 数据 LW/SW | 偏移 +2 | 偷偷做未对齐访问 |
| shift/CSR | 非法高位或写 mhartid | 放宽解码条件 |
| 无限循环 | `jal x0,0` | BH 永远不返回 |

这张表合并了九个实际负例类型，没有把多个拓扑当作额外程序。某 lane 出错前较早 lane 的 SW 可能已写 VRAM，本阶段没有事务回滚；保证的是 fault 后不发布成功 fence，且旧 generation/错误可由内核观察。每个坏命令后 reset 到新 generation，避免第一条留下的 sticky error 令后八条假通过。若 reset 确认失败，测试保留 DMA staging 页并打印清理失败，不能把 timeout 当安全释放证据。

### 故障必须经同一环返回，而不是在测试里直接判失败

固定设备测试先确认 U03 ring 已经排空，然后把一条坏 DISPATCH 写进真实槽并敲 doorbell。测试记录提交前的 completed fence，等设备报告 KERNEL_FAULT 后比对 fault_seq 和本次 seq，同时要求 completed 没有前进；`tu_ring_wait` 对同一个 seq 也必须非零。只有四项同时成立，才说明错误穿过 descriptor 发布、BH 取指和 ring 完成协议，而非固定测试自己看到一个坏参数就直接返回 -1。

```text
before = completed_seq
submit(bad_dispatch) -> target_seq
expect(error == KERNEL_FAULT)
expect(fault_seq == target_seq)
expect(completed_seq == before)
expect(tu_ring_wait(target_seq) != 0)
reset() -> generation changes
```

这里的 `before` 是同一代环的成功水位，不应拿 reset 前的完成值与 reset 后目标硬比大小。bad code、错几何、未对齐有效地址等场景各自都需要新 reset，否则 sticky error 会让后续负例无需执行就失败。对于无限 `jal x0,0`，128 步预算让 QEMU BH 有界返回，故障仍走 KERNEL_FAULT，而不是把等待预算调大到无法复现。负例不承诺已写 VRAM 回滚，安全边界是“不误发布成功 fence，且 reset 后不再触达释放的 staging 页”。

开发版实现可按“先接受 descriptor、再建 regs/pc、再逐指令执行、最后仅 EBREAK 成功”的顺序检查。对于一个合法 LW/SW，计算有效地址以后先验对齐与 `at+4` 是否在 4 GiB backing 内，才访问四个字节；不能在读出宿主数组值后才决定越界。对 opcode 0x13 的 shift，funct7 必须为当前支持的编码，移位量来自指令的五位 shamt。对于 CSR，只认 `CSRRS rd,mhartid,x0`，不能把任意 CSR 编码都转成 lane 值。上述拒绝点分别能被固定的错误编码和数据地址负例触达。

### 清理时把代码上传页和测试页分开追踪

程序上传 helper 独自申请 staging 页，因此它在成功 fence 后可释放自己的页；失败时先 reset 并确认 generation，若确认失败则保留那页。`tu_test_stage04` 的 A/B/C 与参数暂存页由固定测试持有，退出时要对所有曾参与的有效 ring 逐一 reset，全部确认以后才能释放。两种页分别由 helper 和固定测试持有，六卡中途失败时也按各自 ring 的 quiet 状态回收。本章固定门禁覆盖正常执行和受控故障后的资源收尾。

### 取指、访存与回读怎样闭合

对照实现中 `tu_simt_execute` 接受的是 `uint8_t *vram`、容量和一条 `GPGPUCommand`，而不是 A/B/C 三个 host 数组。它先对 descriptor 的 version、opcode、flags、几何、shared 字段和代码/参数偏移做边界检查，再从 VRAM 取出指令字。输入值也要经 RV32 的 LW 从 VRAM 读到各 lane 寄存器，输出由 SW 写回 VRAM；CPU 只能在 D2H 后从 staging 页比较。这些跨层步骤使“设备端调用一个 host `for(i) C[i]=A[i]+B[i]`”既不符合函数输入，也不能解释 probe 的额外操作。

| 故意省掉的层 | 表面可能出现的假象 | 当前固定测试的反证 |
|---|---|---|
| RV32 blob 编译/上传 | C 被 host 算好 | blob provenance、probe 运算 |
| 指令逐步解码 | vec_add 恰好正确 | 坏 encoding、shift/CSR 负例 |
| lane 私有寄存器 | 所有 lane 同值 | `4*i` 输出坡度与 probe |
| VRAM LW/SW 边界 | 仅 CPU 数组正确 | 未对齐有效地址与 VRAM 回读 |
| KERNEL_DONE fence | 写了结果但没退休 | completed、IRQ hit 与 wait |

这张表把同一 U04 派发分为输入字节、执行结果和拒绝边界三个观察面。构建器记录 RV32 ELF32 与 `.text` 二进制哈希，guest 比较 32 项数值，设备负例检查故障状态。验收对象是 `vec_add.S` 和 `probe.S` 所用的指令子集；后续新增指令要配独立程序和负例，浮点从 [U08](../part-02-simt-execution/08-rv32-floating-point.md) 开始受检。

若单卡的 vec_add 通过而 probe 失败，优先检查 `tu_sext`、x0 更新、XORI、SLLI/SRLI 与 CSRRS 过滤；若两程序都在相同 lane 的 LW/SW 失败，先看参数表的 VRAM offset、lane 字节位移和四字节对齐。若数值均正确但内核报告 `kernel-irq`，检查上传 DMA_DONE 是否在记录 hit 前已 ACK，以及 KERNEL_DONE 是否进入 `IRQ_ENABLE`。六卡才失败则看每个 QOM 实例独有的 VRAM、ring、IRQ 状态与 ordinal 输入，不要先怀疑单条 ADD 指令。按最早失败层定位，比盲目改宽执行预算更可复现。

从开发版源码落手时，可以把正向实现分成三个可审阅的不变量：descriptor 有界、指令状态转移正确、完成只在 EBREAK 之后发布。第一条由 `tu_device.c` 的 ring 与 `tu_simt_execute` 入口共同检查，第二条由公共 PC 和每 lane 寄存器承担，第三条交回 U03 的 completed/fault/INTx 协议。出现错误时只返回 false 让调用者设置 KERNEL_FAULT，不在解释器里私自篡改 ring fence。接口职责如此分开，U03 的 DMA 固定测试在 U04 累计运行中仍有机会发现回归。

> **示意片段**：示意设备按 DISPATCH opcode 进入 SIMT 执行分支。

```c
if (command.opcode == GPGPU_CMD_DISPATCH) {
    if (!tu_simt_execute(card->vram_ptr, TU_BAR2_SIZE, &command)) {
        tu_fault(card, GPGPU_ERR_KERNEL_FAULT, command.seqno);
        return;
    }
    card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
}
card->last_seq = command.seqno;
card->completed_seq = command.seqno;
tu_update_intx(card);
```

这段摘自 `reference/device/tu_device.c:tu_ring_tick` 的 DISPATCH 分支与共同成功尾部，省略中间的 DMA 及未知 opcode 分支，仅展示已匹配 DISPATCH 的路径。false 分支由 `tu_fault` 设置错误与 fault seq 后直接返回，不能掉到 completed 写入，否则坏指令会同时得到 fault 与成功 fence。true 分支先置 KERNEL_DONE 原因，统一尾部再写 `last_seq/completed_seq`，最后 `tu_update_intx` 反映到外部电平。该顺序由坏指令不推进 fence 与正向 kernel IRQ hit 两组断言共同约束。

## 运行、诊断与边界

在本项目 fork 的 Ubuntu 24.04 环境中使用一张卡和六张卡运行同一个 U04 程序；构建器会从当前 `.S` 生成 RV32 ELF/.text、编 RV64 内核并构建独立 `tu-device` QEMU 源。`PROFILE=reference` 对应已实测的对照实现，development 若前驱或本单元 TODO 尚未完成应非零失败。内部源码依旧用 `TU_STAGE=4` 编译设备子集；站点命令的 `UNIT=04` 只负责选择累计程序，guest 成功仍打印 S00–S04 五个 `TU STAGE PASS stage=NN`。

```bash
make -C examples/tutorial run UNIT=04 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=04 PROFILE=development DEVICES=6
```

正向串口应有 `TU S04 CHECK cards=N RV32 warp vec_add and probe via DMA`，设备负例应有 `TU DEVICE S04 CHECK decode, alignment, bounds, geometry, budget`；二者都在 S04 阶段 PASS 之前。UNIT v2 reference 首次矩阵在 1/6 卡真实通过，外层分别给出 `TU RUN PASS unit=04 profile=reference devices=1 markers=5 serial=...` 与 `devices=6 markers=5`，并核对实际卡数、前驱标记和 QEMU 退出状态。该首次验证快照的 U04 source fingerprint 为 `03469f1a4d11e149`；后续源码继续演进时应使用对应运行日志中的新指纹，不能把这个历史值称为最新版本。

| 最早诊断 | 优先检查 | 对应的状态边界 |
|---|---|---|
| `code-upload card=N` | RV32 blob、DMA fence/reset | 解释器一定运行过 |
| `vecadd ... lane=L` | 该 lane 输入/寄存器/LW/SW | 整卡统一故障 |
| `probe ... lane=L` | x0、负立即数、shift31 | vecadd 也必然错 |
| `kernel-irq card=N` | KERNEL_DONE mask、PLIC/ACK | 数据未必错误 |
| `device-negative` | fault_seq/error/旧 completed | 正向一定失败 |

U04 的输出由 DMA 上传的 RV32 字节、32-lane 整数执行和 D2H 读回共同决定；保留对应的 blob 哈希、固件来源与串口，才能定位数值或故障来自哪一层。固定几何与公共 PC 使每个 lane 在同一指令位置执行，错误码、fault seq 和完成 fence 则区分成功与拒绝。[U05](../part-02-simt-execution/05-simt-control-flow.md) 在这个解释器上增加每 lane 的活跃路径、条件分歧和汇合，继续沿用 U03/U04 的提交与完成链。
