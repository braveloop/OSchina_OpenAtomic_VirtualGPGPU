# 第09章：CTA共享内存与Barrier实现

配套程序：U08；运行时使用 `UNIT=08`。

U08 从 [U07 的分歧控制流](08-simt-control-flow.md)继续构建一个新的累计程序。U07 已能让一个 32-lane warp 的不同路径分别前进；U08 将一次 dispatch 的 `block_dim[0]` 扩展到 32、64、96 或 128，使一个 CTA 包含一到四个 warp。每个 CTA 获得独立、初始全零的共享内存，固定 RV32 程序用它传值并经过两代屏障。结果通过 U03 的 DMA 读回，由内核按输入公式逐项比较。

这里的 CTA 是一次 `grid=1`、`block=32..128` 的执行单元，最多由四个 32-lane 软件 warp 组成。QEMU 为每个 CTA 建立独立零初始化共享内存，生命周期止于该次 DISPATCH；屏障按指令位置和代际收集原始 CTA 的全部 lane。只有同代参与者到齐才释放等待者，错位、越界或预算耗尽须进入故障完成路径。

## U07前驱约束

本页所有完整源码都写入 `examples/tutorial/development/`：`kernel/dispatch.c` 共两段，`kernel/ring.c` 共四段，`device/tu_cta.h` 一段，`device/tu_cta.c` 两段，`device/tu_simt.c` 七段。同一路径片段按编号拼接后覆盖该文件，包含前驱已有函数，不需要额外寻找被省略的实现。`support/tu_device_abi.h`、RV32 固定程序与 `tests/units/u08.c` 是本仓库提供的接口和消费者，它们不代替此处的设备实现。最后构建 U08 累计镜像，使之前各单元的固定断言与本单元一起执行。

| 状态或地址 | U07 已有 | U08 新增或限定 |
|---|---|---|
| `TuRing` 与 64 位 seqno | 提交、等待、reset | 继续用于两个 GPU 程序和故障证据 |
| BAR2 中的代码/参数 | H2D 上传，DISPATCH 取用 | 两份新 RV32 程序、输入和结果区 |
| `TuWarp` | 一个 warp，32 个寄存器组 | 最多四个 warp，仍各有 32 个 lane |
| `TuCta.shared` | 不存在 | 每条 dispatch 私有的 0..4096 字节区域 |
| barrier generation | 不存在 | 固定参与者、同 PC 位置、两代释放 |
| `mhartid` | lane 号 0..31 | `warp*32+lane`，本单元 block 号为 0 |

表中的 BAR2 偏移是设备显存地址，不是 RVOS CPU 的虚拟地址。主机侧固定测试中的 `input[]` 和 `output[]` 位于 RVOS 的内核 RAM；单页 DMA staging 通过 `dma_alloc_pages` 提供可提交的 guest 物理地址。设备执行 `pci_dma_read/write` 时访问该物理地址，然后解释器才在 BAR2 读写 GPU 程序数据。共享内存既不是这张 DMA 页，也不是 BAR2 的一个全局偏移，dispatch 结束后不得被下一条命令继续引用。

### 几何参数发布入口

先改写 U06 已有的 `kernel/dispatch.c` 几何检查。U07 没改动它，所以旧入口只允许 grid1、block32、shared0；U08 仍固定 grid1，但允许最多四个 warp 和 4096 字节 shared。命令字段 y/z 维度继续由原函数显式置 1，包装入口 `tu_dispatch_launch` 保持 `(1,32,0)`，因此前驱固定测试不会被新几何参数意外改变。

以下完整源码写入 `examples/tutorial/development/kernel/dispatch.c`，共 2 段，按编号拼接后覆盖该文件。

<!-- tu-source unit=08 path=kernel/dispatch.c mode=replace part=1/2 -->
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
int tu_dispatch_launch_geometry(TuRing *ring, u64 code_offset,
                                u64 args_offset, u32 grid, u32 block,
                                u32 shared, u64 *seqno)
{
    GPGPUCommand command = {0};
```
<!-- /tu-source -->

`tu_dma_transfer` 把 guest 物理页与 BAR2 偏移写入 DMA descriptor，提交后等待相同 seqno 的真实完成。`tu_dispatch_upload` 只接受四字节对齐且不超过一页的代码，先申请 staging 页，再通过 H2D 写入 VRAM。若传输失败且 ring reset 也无法确认静止，该页保留而不被误释放。后面的几何入口复用同一个 ring，不自行计算 GPU 结果。

<!-- tu-source unit=08 path=kernel/dispatch.c mode=replace part=2/2 -->
```c

    if (!ring || !ring->card || !seqno ||
        (code_offset & 3U) || (args_offset & 3U) ||
        code_offset >= TU_MAPPED_VRAM_SIZE ||
        args_offset >= TU_MAPPED_VRAM_SIZE ||
        grid != 1U || block < 32U || block > 128U ||
        (block & 31U) || shared > 4096U)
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

`tu_dispatch_launch_geometry` 要求 grid1、32 的整数倍且不超过 128 的 block、最多 4096 字节 shared，并检查代码与参数偏移对齐和映射范围。通过后它填满 64 字节命令字段，再交给 `tu_ring_submit`；返回零只是成功入环。原 `tu_dispatch_launch` 固定包装 `(1,32,0)`，使 U06/U07 调用保持原几何。设备仍须独立检查直接写入 ring 的原始 descriptor，不能只信此内核入口。

这个入口只放宽本单元真正实现的参数，不把 grid 扩成多 CTA。`block & 31U` 拒绝不是 32 的倍数的线程数，因而 `block=31` 和 `block=33` 都在内核入口失败；设备仍必须独立复核原始描述符。`shared=4096` 是可用容量上界，不意味着每条命令总是使用全部空间。返回零仍只表示命令入环，不表示 GPU 程序已完成。

环的第二道提交检查同样需要放宽，否则上述入口构造的合法描述符会被 `tu_ring_submit` 拒绝。下面四段展示本章 DISPATCH 几何变更；它们仍按旧物理 DMA 版本写成，不能覆盖已经引入 IOMMU 租约的累计文件。本章可重放的完整版本是 {download}`kernel/ring.c <../../examples/tutorial/chapter_sources/u08/kernel/ring.c>`，其中保留前章 IOMMU 路径及环区重叠、代际与 seqno 检查。

> **示意片段**：该段保留 U08 CTA 的 Ring 改动示意，未继承 U04 的 IOMMU 租约；当章可回放的完整文件见下方下载。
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

`tu_reg` 从本卡 BAR0 基址构造 MMIO 寄存器指针，`tu_read64` 用高低高读法避免撕裂完成序号。`tu_ring_reset` 写设备 reset 后检查 generation 恰好前进一步，再重新建立本地 tail 与代际编码 seqno。PCI 配置访问使用该卡 bus/dev/func 的 ECAM 位置，不能借另一张卡的 bus-master 状态。此段保留了前驱 ring 的真实初始化基础，后续几何扩展不会绕过重置确认。

> **示意片段**：该段保留 U08 CTA 的 Ring 改动示意，未继承 U04 的 IOMMU 租约；当章可回放的完整文件见下方下载。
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

`tu_ring_init` 验证 ring 容量为幂二、descriptor 对齐且位于映射 BAR2 内，随后重置设备并启用 PCI bus-master。它写 ring base/size/control 和 DMA、ERROR、KERNEL_DONE 三类 IRQ 使能，再读回容量确认配置。`tu_ring_submit` 的 DMA 分支仍验证物理页、单页长度、VRAM 范围及不覆盖 ring。U08 放宽的是后续 DISPATCH 几何，不是 DMA 的来源或边界。

> **示意片段**：该段保留 U08 CTA 的 Ring 改动示意，未继承 U04 的 IOMMU 租约；当章可回放的完整文件见下方下载。
```c
    } else if (request->opcode == GPGPU_CMD_DISPATCH) {
        if (request->flags ||
            request->kernel_addr >= TU_MAPPED_VRAM_SIZE ||
            request->kernel_args >= TU_MAPPED_VRAM_SIZE ||
            (request->kernel_addr & 3U) ||
            (request->kernel_args & 3U) ||
            request->grid_dim[0] != 1U ||
            request->block_dim[0] < 32U ||
            request->block_dim[0] > 128U ||
            (request->block_dim[0] & 31U) ||
            request->shared_mem_size > 4096U ||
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
```

`tu_ring_submit` 对 DISPATCH 再次要求 grid1、block32..128 且为 32 倍数、shared≤4096，并拒绝非零 flags 或其它维度。提交前核对设备 generation、错误状态、可用槽和 seqno 未耗尽，再把完整 descriptor 写入本卡 BAR2 ring。release barrier 后更新 tail、启用 ring 并敲 BAR4 doorbell，设备才会异步执行。`tu_ring_wait` 以同代 seqno 轮询故障及完成状态，不把入环误记为 GPU 成功。

> **示意片段**：该段保留 U08 CTA 的 Ring 改动示意，未继承 U04 的 IOMMU 租约；当章可回放的完整文件见下方下载。
```c

        if (generation != ring->generation || error || fault)
            return -1;
        if (completed >= seqno) {
            mmio_acquire();
            return 0;
        }
    }
    return -1;
}
```

### 三类地址边界

同一个正向调用涉及至少三套坐标：内核 RAM 的 `page.phys_addr` 是 DMA 的 guest 物理地址，BAR2 的 `0x90000` 等数值是设备显存偏移，`t4` 在 GPU 程序中则是 CTA 共享内存相对字节地址。内核只把代码字节和参数字通过 H2D 拷贝到 BAR2；设备执行期间的 LDS.W/STS.W 不经 PCI DMA，也不接受 CPU 物理地址。把 `t4=284` 误加到 `BAR2.base`，可能在某些数值下仍能读到内存，却完全失去 CTA 私有、初始化与边界检查。下表给出实际固定测试使用的分区，各偏移均与命令环 `0x10000` 分离。

| BAR2 偏移 | 角色 | 所有者或读取者 |
|---:|---|---|
| `0x90000` / `0x94000` | 两份 RV32 `.text` | 内核 DMA 上传；设备取指 |
| `0x91000` / `0x95000` | 各三字参数 | 内核 DMA 上传；GPU LW 读取 |
| `0x92000` | 第一程序输入 | 内核 DMA 上传；GPU LW 读取 |
| `0x93000` / `0x96000` | 两份结果 | GPU SW 写；内核 DMA 读回 |
| `0x97000` | 坏指令测试区 | 内核 DMA 上传；设备 fault |

这些偏移相隔一页，使最多 128 个 `u32` 的数组与参数和代码互不交叠。它们都位于 U02 映射的 BAR2 前 16 MiB；设备的 4 GiB 资源容量与 CPU 页表映射长度仍是不同字段。`tu_dispatch_upload` 将编译后的 `.text` 装入一页 staging，经 ring DMA 写入代码区；结果区先写 `0xdeadbeef` sentinel。执行 SW 后 D2H 读回逐项比较，未写槽仍保留 sentinel 并导致失败。

## U08自定义指令

共享内存访问与屏障使用本项目在 RISC-V `custom-1` 空间定义的 opcode `0x2b`，编码见 `support/tu_device_abi.h`。`funct3=1` 的 LDS.W 把共享内存的一个字读到寄存器，`funct3=2` 的 STS.W 把寄存器字写入共享内存，`funct3=0` 且其它字段全零为 BAR。LDS.W 使用 I 型有符号 12 位 offset，STS.W 使用 S 型有符号 12 位 offset；两者以寄存器与立即数相加后的 u32 位型为共享相对地址。设备检查四字节对齐及 `command.shared_mem_size` 范围，即使 LDS.W 目的寄存器为 x0 也执行同样检查。

| 指令形式 | 编码边界 | 成功后的状态 |
|---|---|---|
| `BAR` | opcode 0x2b、funct3=0、其余字段为零 | 到达本代同 PC 屏障并暂停或释放 |
| `LDS.W rd,imm(rs1)` | funct3=1、I 型有符号 offset | 从本 CTA shared 读一个 u32 |
| `STS.W rs2,imm(rs1)` | funct3=2、S 型有符号 offset | 向本 CTA shared 写一个 u32 |
| 其它 funct3/非零 BAR 字段 | 不属于 U08 子集 | KERNEL_FAULT；成功 fence 不推进 |

`tests/gpu/shared_barrier.S` 用 `.word` 表达这些编码，编译器按 RV32I+Zicsr/ILP32 生成 ELF32，再由构建器抽取 `.text` 字节上传。设备解码器接收这些指令字，并由 LDS.W/STS.W 在各 lane 间通过 shared 传值。U06/U07 独立镜像拒绝 opcode `0x2b`；`TU_STAGE=6` 的累计镜像加入解释规则。`GPGPU_CMD_VERSION` 继续标识 descriptor 结构版本，seqno 仍由原 ring 协议管理。

[RISC-V 官方 opcode 表](https://docs.riscv.org/reference/isa/v20260120/unpriv/rv-32-64g.html)列出 `custom-1` 编码空间以及 I 型、S 型字段布局；本设备在此定义 `BAR/LDS.W/STS.W`。设备屏障固定为原 CTA 参与者在同一 PC site 到达后发布共享数据。[NVIDIA PTX 的 CTA barrier 文档](https://docs.nvidia.com/cuda/parallel-thread-execution/index.html#parallel-synchronization-and-communication-instructions-bar)提供线程集合等待的概念参照，具体参与者和顺序由本章的私有 ISA 与固定程序约束。

### 屏障参与者状态

先新增 `device/tu_cta.h`，把存储、参与者和屏障代际放在同一个对象里。对象由一次 `tu_simt_execute` 的栈帧持有，而不是放进全局 PCI 卡状态；下一个 DISPATCH 必须重新初始化，六卡也各有自己的实例。`TU_CTA_MAX_WARPS` 只描述本阶段最多四个软件 warp，不是 QEMU 宿主线程数。

下面的 `examples/tutorial/development/device/tu_cta.h` 共 1 段，即完整头文件。

<!-- tu-source unit=08 path=device/tu_cta.h mode=replace part=1/1 -->
```c
#ifndef TU_CTA_H
#define TU_CTA_H

#include <stdbool.h>
#include <stdint.h>

#define TU_CTA_MAX_WARPS 4U
#define TU_CTA_SHARED_BYTES 4096U

/* Per-dispatch CTA state: no shared backing is global to the PCI device. */
typedef struct TuCta {
    uint8_t shared[TU_CTA_SHARED_BYTES];
    uint32_t shared_size;
    uint32_t warp_count;
    uint32_t arrived[TU_CTA_MAX_WARPS];
    uint32_t generation;
    uint32_t barrier_pc;
    bool barrier_active;
} TuCta;

void tu_cta_init(TuCta *cta, uint32_t shared_size, uint32_t warp_count);
bool tu_cta_load(const TuCta *cta, uint32_t at, uint32_t *value);
bool tu_cta_store(TuCta *cta, uint32_t at, uint32_t value);
bool tu_cta_arrive(TuCta *cta, uint32_t pc, uint32_t warp,
                   uint32_t issue_mask);
bool tu_cta_release_if_complete(TuCta *cta);
bool tu_cta_has_waiters(const TuCta *cta);

#endif
```
<!-- /tu-source -->

`arrived[warp]` 的每一位代表该 warp 中一个固定的原始参与 lane；它与 `live_mask` 不同，不能因为 EBREAK 就自动收缩到达条件。`barrier_pc` 在一代首次到达时确定，阻止不同指令位置被误并成同一屏障。`generation` 只在所有参与者到齐后递增，不能单靠某 warp 已到达就推进。这个头文件不提供跨 CTA 共享内存，也不向内核映射设备指针。

实现文件先初始化对象并定义四字节读写的严格范围。访问按小端逐字节组装，不依赖宿主未对齐 `uint32_t*` 强转；`shared_size<4` 时任何字访问都无效。下面两块合在一起才是完整 `device/tu_cta.c`，不能只抄第一块而遗漏到达/释放逻辑。

完整 `examples/tutorial/development/device/tu_cta.c` 共 2 段，须依次拼接。

<!-- tu-source unit=08 path=device/tu_cta.c mode=replace part=1/2 -->
```c
#include "qemu/osdep.h"
#include "tu_cta.h"

void tu_cta_init(TuCta *cta, uint32_t shared_size, uint32_t warp_count)
{
    memset(cta, 0, sizeof(*cta));
    cta->shared_size = shared_size;
    cta->warp_count = warp_count;
}

static bool tu_cta_word_valid(const TuCta *cta, uint32_t at)
{
    return !(at & 3U) && cta->shared_size >= 4U &&
           at <= cta->shared_size - 4U;
}

bool tu_cta_load(const TuCta *cta, uint32_t at, uint32_t *value)
{
    if (!tu_cta_word_valid(cta, at))
        return false;
    *value = (uint32_t)cta->shared[at] |
             ((uint32_t)cta->shared[at + 1U] << 8) |
             ((uint32_t)cta->shared[at + 2U] << 16) |
             ((uint32_t)cta->shared[at + 3U] << 24);
    return true;
}

bool tu_cta_store(TuCta *cta, uint32_t at, uint32_t value)
{
    if (!tu_cta_word_valid(cta, at))
        return false;
    cta->shared[at] = (uint8_t)value;
    cta->shared[at + 1U] = (uint8_t)(value >> 8);
    cta->shared[at + 2U] = (uint8_t)(value >> 16);
    cta->shared[at + 3U] = (uint8_t)(value >> 24);
    return true;
}
```
<!-- /tu-source -->

`memset` 清掉全部 4096 字节，因而每条新 DISPATCH 的 spare 位置应从零开始，即使上一次同卡执行曾把它改成一。`at <= shared_size-4` 用减法表达完整四字访问，避免 `at+4` 在 u32 尾部溢出。LDS.W 写 x0 时也会先经过这里的边界检查，寄存器写回丢弃不能取消真实访问错误。STS.W 的每个字节只落在本 CTA 数组，绝不穿到 VRAM ring 或另一张卡。

<!-- tu-source unit=08 path=device/tu_cta.c mode=replace part=2/2 -->
```c

bool tu_cta_arrive(TuCta *cta, uint32_t pc, uint32_t warp,
                   uint32_t issue_mask)
{
    if (warp >= cta->warp_count || !issue_mask ||
        (cta->arrived[warp] & issue_mask))
        return false;
    if (cta->barrier_active && cta->barrier_pc != pc)
        return false;
    if (!cta->barrier_active) {
        cta->barrier_active = true;
        cta->barrier_pc = pc;
    }
    cta->arrived[warp] |= issue_mask;
    return true;
}

bool tu_cta_release_if_complete(TuCta *cta)
{
    for (uint32_t warp = 0; warp < cta->warp_count; ++warp) {
        if (cta->arrived[warp] != UINT32_MAX)
            return false;
    }
    for (uint32_t warp = 0; warp < cta->warp_count; ++warp)
        cta->arrived[warp] = 0;
    cta->barrier_active = false;
    cta->generation++;
    return true;
}

bool tu_cta_has_waiters(const TuCta *cta)
{
    for (uint32_t warp = 0; warp < cta->warp_count; ++warp) {
        if (cta->arrived[warp])
            return true;
    }
    return false;
}
```
<!-- /tu-source -->

## CTA解释器接入

接下来把 CTA 对象接入解释器，不改早期设备 ring 的成功与故障退休规则。下面七段按编号拼接成完整 `examples/tutorial/development/device/tu_simt.c`，其中既有取指/ALU 路径和新增屏障路径一同可见；它不预装 U09 的 pending load 或未来多 CTA 功能。`tu_cta.h` 已由上面的完整文件提供，私有 opcode 与 warp 位偏移由本仓库提供的 `support/tu_device_abi.h` 定义。代码块不包括固定 RV32 程序；固定程序仍由构建器作为真实 ELF32 `.text` 上传。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=1/7 -->
```c
#include "qemu/osdep.h"
#include "tu_simt.h"
#include "tu_cta.h"
#include "tu_device_abi.h"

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

`tu_simt.c` 引入本次 dispatch 私有的 `TuCta` 定义和 custom-1 指令常量，仍保留前驱每 lane 寄存器与 PC。VRAM 字读写继续采用小端逐字节组合，取指/LW/SW 仍用对齐及范围检查。`TU_WARPS` 在 U08 为四个上限，实际参与个数由 block 线程数决定。此完整文件的七段按编号拼接，前驱代码也一并展示而非让读者另找缺失函数。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=2/7 -->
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

        for (uint32_t attempt = 0; attempt < warp_count; ++attempt) {
            uint32_t candidate = (next_warp + attempt) % warp_count;
            uint32_t ready = warps[candidate].live_mask;
            ready &= ~cta.arrived[candidate];
            if (!ready)
                continue;
            {
                selected = candidate;
                ready_mask = ready;
                break;
            }
```
<!-- /tu-source -->

`tu_simt_execute` 先独立验证原始 DISPATCH 的版本、地址、固定 grid 与 block/shared 上限，不能只依赖内核包装。通过后 `tu_cta_init` 为本条命令清零共享数组、设置参与 warp 数，每个 lane 获得私有 PC 与参数地址。ready mask 扣除本代已到 BAR 的 lane，等待者暂时不参与取指，而其它路径仍可前进。4096 次 issue 预算覆盖整个 CTA，不是每个 warp 各有一份。

第一块将 CTA 对象与解释器同生同灭，并在真正取指前复核几何范围。`block_dim[0]` 只能是 32 的整数倍，`shared_mem_size` 不能超过对象的 4096 字节；通过后才按 warp 数初始化全部 lane 寄存器。`step` 不能再在每次外层扫描时自动增加，因为一个 warp 等屏障时其它 warp 仍须有机会推进。设备入口再次验证命令，不能把内核包装的检查当作唯一防线。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=3/7 -->
```c
        }
        if (selected == warp_count) {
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
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            if ((ready_mask & (1U << lane)) && warp->pc[lane] < pc)
                pc = warp->pc[lane];
        }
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
```
<!-- /tu-source -->

`selected==warp_count` 表示当前没有可运行组；若仍有 live lane 或屏障等待者，就返回故障而不是成功。选到 warp 后取其最小活跃 PC 形成 issue mask，检查 VRAM 地址后才增加 step 与统计。`EBREAK` 只退出当前组，不能让另一 warp 提前结束。普通 LW/SW 和整数立即数的编码检查保留前驱范围，供新增 custom 指令并行使用。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=4/7 -->
```c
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
```
<!-- /tu-source -->

`custom-1` 只接受字段全零的 BAR、I 型 LDS.W 与 S 型 STS.W，非法 funct3 直接拒绝。偏移立即数分别按 I/S 字段恢复为有符号值，实际共享地址还要在执行段内检查。B-type 分支、JAL 对齐和唯一 `mhartid` CSR 仍沿原解释器解码。这个分支只是确认指令形式，不能凭合法编码跳过 CTA 共享数组的边界检查。

第二块从 ready mask 扣掉本代已抵达屏障的 lane，同时保留可前进的分支与其它 warp。若没有可选路径但仍有活跃 lane 或屏障等待者，执行器返回故障；全体正常退出才返回成功。选出一组并完成取指后计一次 issue，因此 4096 是整个 CTA 的指令组预算。轮转指针按软件调度顺序给不同 warp 候选资格。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=5/7 -->
```c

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

`BAR` 把当前 issue mask 的下一 PC 先推进到后一条指令，再把原指令 PC 与参与 lane 登记到 CTA 对象。未到齐时 arrived mask 继续屏蔽这些 lane；到齐才由 `tu_cta_release_if_complete` 清等待位并推进代际。LDS.W/STS.W 则把寄存器加立即数作为 CTA shared 的相对字节地址，经对齐/长度检查后读写本次私有数组。VRAM 的 LW/SW 仍走另一套范围函数，不与 shared 地址混用。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=6/7 -->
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

逐 lane 的整数和六种 B-type 比较保留 U07 语义，只有当前 issue mask 对应的寄存器与 PC 改动。`mhartid` 把所选 warp 编号与 lane 编号组合，使 128 线程各有可区分的槽位。分支两种结果同轮出现才累加 split，不能用屏障等待数代替控制流统计。循环末如仍有活跃 warp，返回失败而不发布成功 fence。

第三块严格区分 BAR、LDS.W 和 STS.W 的编码，非法 funct3 或非零 BAR 字段立即失败。BAR 到达时只更新该组 lane 的下一 PC 并登记位置；这些 lane 仍被 arrived mask 挡住，直到全 CTA 同一代、同一 site 到齐。两代屏障由 CTA 对象的 generation 隔开，不能让第一代等待位代替第二代到达。错误路径直接返回 false，设备不能给该 seqno 发布成功 fence。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=7/7 -->
```c
    if (tu_cta_has_waiters(&cta))
        return false;
    return true;
}
```
<!-- /tu-source -->

全部 warp 的 live mask 归零后，解释器仍检查 CTA 是否留有到达但未释放的屏障参与者。只要有等待位，不能把 EBREAK 后的空 ready mask 当成成功。返回 `true` 才允许设备 ring 更新完成序号及 KERNEL_DONE；故障前的 VRAM 写入可能部分可见。七段合成的文件因此保留了明确的屏障收口边界。

最后一块让 LDS.W/STS.W 真正访问每次 dispatch 的 shared 数组，而不是将地址误作 BAR2 偏移。`mhartid` 的 warp 位使 64/96/128-thread 几何获得不同槽位，同时保持 U07 warp0 的 0..31 编号。所有 warp 退出后还要确认没有屏障等待者，才能将解释器结果视为成功。若某 lane 在 fault 前已写 VRAM，旧内容可能部分可见；此子集只保证不推进故障命令的完成 fence。

## 共享数据与固定检查

CTA 的 shared 在每次 DISPATCH 开始时清零，最多 4096 字节，LDS.W/STS.W 用 CTA 相对地址而非 BAR2 或 CPU 地址。第一程序先把各线程原输入写入 bank0；全员到达第一代同位置 BAR 后读取前一 warp 同 lane 的值，再把第一轮和写入 bank1。第二代 BAR 保证所有 bank1 写入完成，最后读取下一 warp 的结果并写回 BAR2。两个 bank 分开，避免某个 warp 写新值时覆盖另一个 warp 尚未读取的原输入。

`barrier_probe.S` 在任何共享写入前先把 spare 的初值读入私有寄存器；第一代后 thread0 才把 spare 改成 1。相同 block 连跑两轮且中间不 reset，若第二次 DISPATCH 错误继承上次 shared，结果会整体多 1。四种 block 大小 32、64、96、128 各跑两轮共享交换与两轮 probe；`mhartid=warp*32+lane` 使每个线程占独立槽，测试逐线程 D2H 比较。

| 输入 | 必须观察 |
|---|---|
| 一至四 warp 的两代同位置 BAR | 原 CTA 全员到齐后才释放，结果与 bank 公式一致 |
| LDS.W/STS.W 未对齐或越界、shared=0 | KERNEL_FAULT，成功 fence 不前进 |
| 同代不同 PC 的 BAR、参与者 EBREAK 缺席 | 等待不能伪装成成功完成 |
| 单卡与六卡 | 每卡独立 shared、BAR2、ring 与 KERNEL_DONE 中断 |

设备先增加 RING_HEAD 再执行描述符；HEAD 已前进不代表 DISPATCH 成功。失败时记录 KERNEL_FAULT 与本次 fault_seq，完成水位保持旧值，每个坏程序后重初始化 ring 清除 sticky error。固定测试持有的 DMA staging 页须等所有已用卡 reset 确认静止才释放；有卡未确认就保留页并返回错误。

## 编译与测试

完成本章开发版后分别运行单卡、六卡累计测试：

```bash
make -C examples/tutorial run UNIT=08 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=08 PROFILE=development DEVICES=6
```

预期有 `TU U08 CHECK cards=N CTA shared, two barriers, geometry and faults`、`TU UNIT PASS unit=08` 和 `TU RUN PASS unit=08 profile=development devices=N markers=9`。

## 可重放的完整源码增量

- {download}`kernel/ring.c <../../examples/tutorial/chapter_sources/u08/kernel/ring.c>`（替换）。
<!-- tu-source-file unit=08 path=kernel/ring.c source=examples/tutorial/chapter_sources/u08/kernel/ring.c mode=replace -->
