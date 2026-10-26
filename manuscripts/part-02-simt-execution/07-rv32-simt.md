# 第07章：RV32 SIMT执行器实现

配套程序：U06；运行时使用 `UNIT=06`。

## DMA上传与执行

U03 已证明开发版内核能把 guest RAM 数据经 PCI DMA 送入本卡 BAR2，再通过四槽环、fence 与 INTx 确认成功。U06 在 U03 模块基础上构建新的累计程序，增加 `GPGPU_CMD_DISPATCH`：固定构建器把两份真实 RV32 汇编编成指令字，内核经 U03 DMA 上传程序、参数、A/B/C 数据。QEMU 设备从 VRAM 取指并运行一个 32-lane 软件 warp，最后内核经 DMA 读回输出逐项核对。

SIMT 在这里指多个逻辑 lane 共享一个指令流，却各有私有寄存器和访存地址。U06 执行器只有一个公共 PC、32 组各 32 个 RV32 整数寄存器，外层逐指令解码、内层按 lane 执行；几何固定为 grid 1×1×1、block 32×1×1。本章验收整数指令与 DMA 上传后的真实读回；浮点、分歧汇合、scoreboard、多 Warp、屏障和共享内存由后续单元逐步加入。

| 前驱交付 | U06 的新职责 | 固定测试观察 |
|---|---|---|
| U03 ring/seq/fence/reset | 接收 DISPATCH opcode | 成功/故障 seq 正确 |
| U03 单页 H2D/D2H | 上传程序/输入并回读结果 | 32 项数值吻合 |
| U03 INTx→PLIC→S 态 | 增加 KERNEL_DONE | kernel IRQ 计数增长 |
| U02 每卡 BAR2 backing | RV32 取指、LW/SW | 单卡及六卡各自输出 |
| 提供的 RV64 内核入口 | 链入 RV32 blob | provenance 能核对真实字节 |

实现文件分布在 `examples/tutorial/development/kernel/dispatch.c`、`development/device/tu_simt.c/.h` 和同一设备源 `tu_device.c` 的 S04 分支。固定程序来自 `tests/gpu/vec_add.S`、`probe.S`；固定断言来自 `tests/kernel/stage06.c` 与 `tests/device/stage06.c`。development 须完成 U01–U03 前驱及本章 TODO 后以自己的构建和运行结果验收。S04 与之前单元仍是一份固件加一份独立 QEMU 设备，可分别在 1 卡或 6 卡拓扑下运行。

## DMA环程序上传

本页所有 `tu-source` 路径仍相对 `examples/tutorial/development/`；本章目标为 `kernel/dispatch.c` 两段、`kernel/ring.c` 四段、`device/tu_simt.h` 一段、`device/tu_simt.c` 五段、`device/tu_device.c` 十段；同一路径的 part 按编号拼成完整文件，再覆盖已有开发版文件。`dispatch.c` 是新文件，`ring.c` 与 `tu_device.c` 则包含此前真实 DMA 路径及本章新增的 DISPATCH 分支，所以两者也完整展示，读者不必回到上一章另找缺失代码。构建器提供固定的 `tests/gpu/vec_add.S`、`probe.S` 和 RV32 到 ELF32、`.text` 二进制、RV64 只读 blob 的转换。先实现内核入口，使固定测试经 U03 DMA 上传代码、参数和输入。

下面两块拼接为完整的 `development/kernel/dispatch.c`。第一块沿用 U03 环的 DMA 描述符和成功 fence，上传代码的 staging 页只在提交完成后释放；失败时先 reset 确认停止设备访问。`DmaBuffer.cpu_addr` 是 RVOS CPU 指针，`phys_addr` 才进入设备可见 descriptor，这两个地址域不能互换。

<!-- tu-source unit=06 path=kernel/dispatch.c mode=replace part=1/2 -->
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

<!-- tu-source unit=06 path=kernel/dispatch.c mode=replace part=2/2 -->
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

## 环提交与IRQ原因

U03 的 `ring.c` 只认物理 DMA；若此处只新增 `dispatch.c`，它的 DISPATCH 请求会在提交前被拒绝。下面四块展示 U06 的 DISPATCH 接线：新增 opcode 只接受代码/参数在前 16 MiB、四字节对齐、grid1/block32/shared0 的组合。设备成功后会产生 KERNEL_DONE，内核也要启用对应 IRQ 位；这一位不是 U03 DMA_DONE 的别名。原展示块未继承 U04/U05 的 IOMMU 租约，不能直接覆盖前章文件；本章可重放的累计完整文件是 {download}`kernel/ring.c <../../examples/tutorial/chapter_sources/u06/kernel/ring.c>`。

> **示意片段**：该段保留 U06 SIMT 的 Ring 改动示意，未继承 U04 的 IOMMU 租约；当章可回放的完整文件见下方下载。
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

首段保留 U03 的 BAR0 定位、64 位水位稳定读取和 PCI BDF 配置地址计算，本章并未重新定义这些地址域。`tu_ring_reset` 写设备 RESET 后读回递增的 generation，再经 acquire 屏障把本地 TAIL 与下一 seqno 设到新代。旧代 fence 的高 32 位因此不能在新环误判成功，失败读回则不允许继续初始化。第二段才重建环并增加 KERNEL_DONE IRQ 位，四块必须依次拼接。

> **示意片段**：该段保留 U06 SIMT 的 Ring 改动示意，未继承 U04 的 IOMMU 租约；当章可回放的完整文件见下方下载。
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

`tu_ring_init` 仍要求环槽完整落在 CPU 可映射的 BAR2 前 16 MiB，先 reset 再打开 PCI bus master 并写 BASE/SIZE/CTRL。它把 KERNEL_DONE 加进 IRQ enable，避免设备成功运行却只在内核看见 DMA_DONE。`tu_ring_submit` 前半沿用单页 guest 物理 DMA、BAR2 边界和环重叠检查，不能因加入解释器而放宽旧路径。DISPATCH 白名单与真正的 release、TAIL、doorbell 发布在下一段继续。

> **示意片段**：该段保留 U06 SIMT 的 Ring 改动示意，未继承 U04 的 IOMMU 租约；当章可回放的完整文件见下方下载。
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

DISPATCH 分支把 `kernel_addr` 和 `kernel_args` 当 BAR2 内的代码、参数 offset，而不是 DMA 的 guest 物理地址。它拒绝未知 flags、未对齐地址、共享内存和非 grid1/block32 形状；DMA 分支仍按上一段自身规则处理。两类命令共同核设备代际与错误、环空位和 seqno 上限，再写 64 字节槽、release 发布 TAIL 并敲 doorbell。`tu_ring_wait` 只有观察到本代成功 completed fence 并完成 acquire 才返回零；故障或代际改变会提前失败。

> **示意片段**：该段保留 U06 SIMT 的 Ring 改动示意，未继承 U04 的 IOMMU 租约；当章可回放的完整文件见下方下载。
```c
    return -1;
}
```

最后一小段收束 `tu_ring_wait` 的有界轮询：二千万次读取仍没有本代完成水位时返回失败，不能把超时解释成成功。它必须接在前三段后，才能形成完整可编译的 `kernel/ring.c`。调用者在失败后不得立即释放可能仍由设备引用的 DMA staging 页，须沿现有 reset/quiet 路径收口。此处没有新增第二套环或独立 GPU 队列。

完整环文件保留 U03 的 DMA 路径，并在相同提交入口增加第二种 opcode 白名单。DMA 仍受单页 guest 物理地址和环重叠检查；DISPATCH 的 `kernel_addr` 则按 VRAM 代码 offset 验证，不能错套物理 RAM 上下界。两种命令继续共用 generation、HEAD/TAIL 占用、release、doorbell 和 `tu_ring_wait`。负例直接写原始 MMIO，仍由下一节的设备解码二次把关，不能仅靠内核条件通过。

## RV32逐指令执行

新增头文件 `development/device/tu_simt.h`，让设备 ring 只依赖一个返回成功/失败的解释器接口。`issues` 在 U06 只是局部诊断状态，没有新增公开 MMIO 统计寄存器；U07 才定义分歧观察面。头文件包含共享 64 字节命令结构，解释器入参是本卡 VRAM backing、容量和当前 descriptor，而不是 host 端 A/B/C 数组。

`examples/tutorial/development/device/tu_simt.h` 是一段完整头文件，声明本章软件 SIMT 解释器接口。

<!-- tu-source unit=06 path=device/tu_simt.h mode=replace part=1/1 -->
```c
#ifndef TU_SIMT_H
#define TU_SIMT_H

#include <stdbool.h>
#include <stdint.h>
#include "../../../shared/gpgpu_abi.h"

typedef struct TuSimtStats {
    uint32_t issues;
} TuSimtStats;

/* U06 runs one uniform-PC 32-lane warp. A fault may leave earlier stores,
 * but the caller must never publish a success fence after false. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats);

#endif
```
<!-- /tu-source -->

`vram` 是 QEMU 设备可访问的本卡 BAR2 backing 指针，不是 RVOS CPU 指针。函数返回 true 只表示一个受检 RV32 程序经 EBREAK 正常结束，是否发布 fence 仍由调用它的 `tu_ring_tick` 决定。false 可以发生在 descriptor、取指、解码、访存或指令预算边界；调用者必须记 KERNEL_FAULT 而非继续退休。发生错误前已经执行的 SW 可能留在 VRAM，当前接口没有事务回滚承诺。

以下五块按序拼成完整的 `development/device/tu_simt.c`。第一块定义 32 位 little-endian 取写字、符号扩展与四字节范围检查；这些是指令解释器自己的地址边界，不能让任意 host 指针算术跳出 4 GiB BAR2。代码采用 `uint32_t` 做加减与位移，避免借宿主有符号溢出规定 RV32 算术。

`examples/tutorial/development/device/tu_simt.c` 共五段，按序拼接成完整解释器实现。

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=1/5 -->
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

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=2/5 -->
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

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=3/5 -->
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

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=4/5 -->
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

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=5/5 -->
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

## DISPATCH环提交

解释器只返回执行结果，不能自己直接修改 ring fence；设备 `tu_ring_tick` 是唯一退休命令的位置。下面十块展示原 U06 SIMT 接线：加入 `tu_simt.h`、每卡解释器统计和 DISPATCH 分支。每次 DISPATCH 先验版本与严格递增 seq，再执行来自本卡 VRAM 的代码；true 才置 KERNEL_DONE，并沿共同尾部更新 last/completed 后刷新 INTx。false 则记录 KERNEL_FAULT/fault_seq 并停止消费，更高 seq 不能越过错误退休。这些展示块未继承 U04/U05 的 IOMMU 窗口，不可直接替换累计设备文件；本章可重放的完整文件是 {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u06/device/tu_device.c>`。

> **示意片段**：该段保留 U06 SIMT 设备接线示意，未继承 U04 的 IOMMU 窗口；当章可回放的完整文件见下方下载。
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

首段在 U03 的每卡 ring/IRQ 状态旁加入 `TuSimtStats`，并包含本章 `tu_simt.h` 的解释器接口。代码与参数仍来自本卡 BAR2，`vram_ptr` 是 QEMU 对这张卡 RAM backing 的内部指针，不是用户可传的 host 地址。原 DMA 暂存页、故障序号和 reset generation 保持原有归属，单靠结构新增不会发布成功 fence。后续设备片段才将 DISPATCH 接进环 tick，十块按序拼接后方可覆盖本文件。

> **示意片段**：该段保留 U06 SIMT 设备接线示意，未继承 U04 的 IOMMU 窗口；当章可回放的完整文件见下方下载。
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

这段保留 U03 的 INTx 电平更新、故障记账和 ring 几何验证，并没有为解释器开第二条完成通道。`tu_fault` 置 ERROR IRQ 并停环，`tu_ring_configured` 拒绝未启用、非二次幂槽数或越出 BAR2 的环。DISPATCH 和 DMA 因此会受同一环配置与故障边界约束。每条命令的地址、字段和执行结果仍须由后续片段分别检查。

> **示意片段**：该段保留 U06 SIMT 设备接线示意，未继承 U04 的 IOMMU 窗口；当章可回放的完整文件见下方下载。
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

U03 的 `tu_dma_command` 仍逐项核单页 guest 物理范围、BAR2 offset、环重叠和 PCI bus master，不会因新增 DISPATCH 而放行越界 DMA。H2D 经 `pci_dma_read` 后才写 BAR2，D2H 则经 `pci_dma_write` 返回客体；只有 `MEMTX_OK` 才算搬运成功。末尾开始定义 `tu_ring_tick`，先拒绝 faulted 或配置失效的环。下一段在同一函数中分派 DMA 与 RV32 DISPATCH，两种成功都要经过共同的 completed 更新。

> **示意片段**：该段保留 U06 SIMT 设备接线示意，未继承 U04 的 IOMMU 窗口；当章可回放的完整文件见下方下载。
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

环 tick 先复制当前 64 字节描述符并推进 HEAD，再核命令版本及严格递增 seq；HEAD 本身不是完成证据。DISPATCH 清本次统计，调用 `tu_simt_execute` 解释 BAR2 中的 RV32 指令，失败记 KERNEL_FAULT 并停止后续消费。成功置 KERNEL_DONE；DMA 仍沿原函数执行并置 DMA_DONE，二者最后才共同写 `last_seq`、`completed_seq` 并刷新 INTx。未知 opcode 进入 INVALID_CMD，不得伪造成功 fence。

> **示意片段**：该段保留 U06 SIMT 设备接线示意，未继承 U04 的 IOMMU 窗口；当章可回放的完整文件见下方下载。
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

`tu_reset` 先取消本卡待执行 BH，再清环、完成/故障水位和 IRQ/错误状态。它也清本次 `simt_stats` 并递增 reset generation，旧代 seq 不可能借新 completed 水位通过内核等待。最后更新 INTx 以撤下旧电平，不能把 reset 当成此前 RV32 store 的事务回滚。下一段的 BAR0 读取暴露这些已更新的设备状态。

> **示意片段**：该段保留 U06 SIMT 设备接线示意，未继承 U04 的 IOMMU 窗口；当章可回放的完整文件见下方下载。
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

BAR0 读入口继续公布设备身份、显存容量、ring/IRQ 与完成、故障序号，版本随本次 `TU_STAGE` 编译。完成水位拆成低、高两个寄存器，RVOS 内核仍要用高低高方式避免撕裂读取。此时 `GLOBAL_STATUS` 仅区分 READY 和 ERROR，解释器的局部统计尚未作为新寄存器输出。读取不推进 HEAD，也不会 ACK KERNEL_DONE；只有后续 BAR0 写入口会改变 mask 或原因位。

> **示意片段**：该段保留 U06 SIMT 设备接线示意，未继承 U04 的 IOMMU 窗口；当章可回放的完整文件见下方下载。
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

BAR0 写入口在既有 DMA_DONE/ERROR 掩码上加入 KERNEL_DONE，使 RV32 成功能沿相同 INTx 线到达内核。`IRQ_ACK` 只清指定原因，不能擦掉 completed fence；RESET 则进入前段的设备收口函数。ring 启用后若试图改变 BASE 或 SIZE，会记录 RING_FAULT，防止已有槽被按新几何解释。下一段继续 TAIL/CTRL 和门铃的边界，不能把两个片段拆成独立写函数。

> **示意片段**：该段保留 U06 SIMT 设备接线示意，未继承 U04 的 IOMMU 窗口；当章可回放的完整文件见下方下载。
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

写 TAIL 时设备仍核现有占用和新增距离，拒绝倒退、溢出或未配置环；写 CTRL 也不能在启用后暗改含义。BAR4 门铃再核 offset、宽度、值及 fault 状态，合法时只调度本卡 BH，不在 MMIO 回调里直接执行或发布完成。未知 BAR0 写或坏门铃留可读错误，固定测试可绕过内核包装直接核设备拒绝。`tu_control_ops` 保留四字节 little-endian 控制访问，下一段将其注册到 PCI BAR。

> **示意片段**：该段保留 U06 SIMT 设备接线示意，未继承 U04 的 IOMMU 窗口；当章可回放的完整文件见下方下载。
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

BAR4 的 `MemoryRegionOps` 保留四字节 little-endian 门铃写和未支持读取返回零，不能拿读取当完成 fence。`realize` 为每个 PCI 实例分别建 BAR0、稀疏 BAR2、BAR4 和处理 ring 的 BH；若 BAR2 RAM 创建失败，`errp` 使创建中止。`vram_ptr` 仅供 QEMU 内部解释器与 DMA 路径读取本卡 backing，不是 guest 的 CPU 指针。`exit` 取消/删除 BH 并撤下 INTx，避免设备销毁后迟到回调访问旧对象。

> **示意片段**：该段保留 U06 SIMT 设备接线示意，未继承 U04 的 IOMMU 窗口；当章可回放的完整文件见下方下载。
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

最后一段将 `realize` 和 `exit` 接到 PCI 类，并保留 U03 的 vendor/device/class 身份。`TypeInfo` 使用 `TuDeviceState` 的实例大小，`type_init` 才把当前阶段设备注册到 QEMU。类型注册本身不运行 RV32；只有 ring tick 领取 DISPATCH 后才调用解释器，并按结果发布 fence 或 fault。十个 part 合起来就是本章完整 `device/tu_device.c`，可覆盖 U03 的同名文件。

新增分支不删除 U03 的 DMA 分支，程序代码和输入才可以继续经 PCI DMA 上传。`tu_simt_execute` 不接收 host A/B/C 指针，只拿本卡 `vram_ptr`、BAR2 容量和 descriptor，避免设备 C 直接代算固定答案。成功时先置 KERNEL_DONE 原因，随后共同尾部写成功 fence，最后让外部 INTx 反映 status 与 enable；不能把 HEAD 已进视为 kernel 成功。reset 会清解释器局部统计与旧中断状态；当前没有独立 worker，退出 BH 的生命周期仍由 U03 设备代码负责。

## 指令与执行

构建器把 `vec_add.S` 与 `probe.S` 编成 RV32 ELF32，只抽取 `.text`，再由内核经 U03 DMA 上传至本卡 BAR2。DISPATCH 描述符的 `kernel_addr` 是代码的 BAR2 偏移，`kernel_args` 指向参数表；DMA 描述符的 `kernel_addr` 则是 staging 页地址，必须先按 opcode 区分。设备从 VRAM 逐字取指，为 32 个 lane 保留各自的 x 寄存器和同一个 PC：每条指令先译码一次，再对所有 lane 更新私有寄存器与数据地址。

`vec_add` 从 VRAM 读取每个 lane 的 A/B，计算后写 C；两轮输入使结果随卡号、轮次和 lane 改变。第二份程序以 `mhartid` 取得 lane 号，并覆盖 x0、负立即数、XORI、SUB、移位 31 等位型边界。两份程序的结果都由 D2H 回到 CPU 页后逐项比较，不能把仅上传成功或 ring HEAD 前进当成执行成功。

解释器只接受本章列出的 RV32I/Zicsr 子集，LW/SW 在访存前检查四字节对齐与 BAR2 范围；CSR 只接受 `CSRRS rd,mhartid,x0`。全体 lane 到 EBREAK 才返回成功，设备随后更新完成 fence 和 KERNEL_DONE；非法编码、坏地址、错误几何或无限 JAL 在有界预算内转成 KERNEL_FAULT，保留旧成功水位。故障前的 VRAM 写入可能保留，测试通过 fault_seq、wait 失败和逐例 reset 区分真正执行错误与旧 sticky error。

## 编译与测试

固定测试用一张卡和六张卡分别运行同一累计程序。它逐卡检查两轮 vec_add、probe 的 32 项结果、KERNEL_DONE 中断增长，以及坏指令和越界输入不推进成功 fence。程序上传 helper 的 staging 页只在成功完成或 reset 确认静止后释放；固定测试共用页须等所有已用 ring 都 reset 成功，否则保留。

| 输入 | 关键检查 |
|---|---|
| 两轮 `vec_add` 与 `probe` | 每卡每 lane 的 D2H 数值与 RV32 公式一致 |
| 无效编码、坏 CSR/shift、未对齐 LW/SW | KERNEL_FAULT、fault_seq 指向本命令、wait 失败 |
| `jal x0,0` | 128 次 issue 预算内返回故障，不发布成功 fence |
| 一卡与六卡 | 前驱 S00–S05 和本章 S06 依序完成，各卡资源独立 |

```bash
make -C examples/tutorial run UNIT=06 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=06 PROFILE=development DEVICES=6
```

预期串口包含 `TU S04 CHECK cards=N RV32 warp vec_add and probe via DMA`、`TU DEVICE S04 CHECK decode, alignment, bounds, geometry, budget`，随后是 `TU STAGE PASS stage=06`。外层输出 `TU RUN PASS unit=06 profile=development devices=N markers=7 serial=...`，并核对累计阶段顺序。

## 可重放的完整源码增量

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u06/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=06 path=device/tu_device.c source=examples/tutorial/chapter_sources/u06/device/tu_device.c mode=replace -->

- {download}`kernel/ring.c <../../examples/tutorial/chapter_sources/u06/kernel/ring.c>`（替换）。
<!-- tu-source-file unit=06 path=kernel/ring.c source=examples/tutorial/chapter_sources/u06/kernel/ring.c mode=replace -->
