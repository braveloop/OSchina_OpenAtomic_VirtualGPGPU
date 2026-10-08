# U06：CTA 共享内存与同位置屏障

> 本页 `tu-source mode=replace` 保留 U06 CTA 共享内存与屏障的历史完整文件片段，按 `part` 重放本章程序；现行参考实现以 `examples/tutorial/reference/` 为准。

U06 从 [U05 的分歧控制流](05-simt-control-flow.md)继续构建一个新的累计程序。U05 已能让一个 32-lane warp 的不同路径分别前进；U06 将一次 dispatch 的 `block_dim[0]` 扩展到 32、64、96 或 128，使一个 CTA 包含一到四个 warp。每个 CTA 获得独立、初始全零的共享内存，固定 RV32 程序用它传值并经过两代屏障。结果通过 U03 的 DMA 读回，由内核按输入公式逐项比较。

这里的 CTA 是一次 `grid=1`、`block=32..128` 的执行单元，最多由四个 32-lane 软件 warp 组成。QEMU 为每个 CTA 建立独立零初始化共享内存，生命周期止于该次 DISPATCH；屏障按指令位置和代际收集原始 CTA 的全部 lane。只有同代参与者到齐才释放等待者，错位、越界或预算耗尽须进入故障完成路径。

## 从 U05 到 U06 要保持什么

本页所有完整源码都写入 `examples/tutorial/development/`：`kernel/dispatch.c` 共两段，`kernel/ring.c` 共四段，`device/tu_cta.h` 一段，`device/tu_cta.c` 两段，`device/tu_simt.c` 七段。同一路径片段按编号拼接后覆盖该文件，包含前驱已有函数，不需要额外寻找被省略的实现。`support/tu_device_abi.h`、RV32 固定程序与 `tests/units/u06.c` 是本仓库提供的接口和消费者，它们不代替此处的设备实现。最后构建 U06 累计镜像，使之前各单元的固定断言与本单元一起执行。

```bash
make -C examples/tutorial run UNIT=06 PROFILE=development DEVICES=1
```

运行器要求从 U00 到 U06 连续取得前驱标记，单独出现 `TU UNIT PASS unit=06` 不足以证明整个构建链完成。此时 `PROFILE=development` 指向自行写出的内核与设备文件；尚有 TODO 的文件应明确返回失败，不能从 reference 或生产实现静默回退。先从单卡定位首个不通过的状态，再用六卡检查每卡私有 CTA 与 BAR2 后备存储的隔离。下面的源码块由严格提取器逐一复放，普通代码节选则仅用于说明，不作为文件替换。

前驱路径仍由内核枚举 PCI 卡、建立 BAR/ECAM/PLIC 映射、配置 VRAM ring 与 DMA，再将 RV32 `.text` 上传至本卡显存。新增的几何参数通过原有 64 字节 `GPGPUCommand` 提交，成功 fence、KERNEL_DONE 和 INTx 的归属不变。U06 的固定测试先执行 S00–S04 与 U05 的全部累计断言，再跑自己的共享内存程序。`UNIT=06` 以 `TU_STAGE=6` 构建独立固件与设备镜像，使用本阶段的 4096 issue 配置；U04 独立镜像维持其原配置。

| 状态或地址 | U05 已有 | U06 新增或限定 |
|---|---|---|
| `TuRing` 与 64 位 seqno | 提交、等待、reset | 继续用于两个 GPU 程序和故障证据 |
| BAR2 中的代码/参数 | H2D 上传，DISPATCH 取用 | 两份新 RV32 程序、输入和结果区 |
| `TuWarp` | 一个 warp，32 个寄存器组 | 最多四个 warp，仍各有 32 个 lane |
| `TuCta.shared` | 不存在 | 每条 dispatch 私有的 0..4096 字节区域 |
| barrier generation | 不存在 | 固定参与者、同 PC 位置、两代释放 |
| `mhartid` | lane 号 0..31 | `warp*32+lane`，本单元 block 号为 0 |

表中的 BAR2 偏移是设备显存地址，不是 RVOS CPU 的虚拟地址。主机侧固定测试中的 `input[]` 和 `output[]` 位于 RVOS 的内核 RAM；单页 DMA staging 通过 `dma_alloc_pages` 提供可提交的 guest 物理地址。设备执行 `pci_dma_read/write` 时访问该物理地址，然后解释器才在 BAR2 读写 GPU 程序数据。共享内存既不是这张 DMA 页，也不是 BAR2 的一个全局偏移，dispatch 结束后不得被下一条命令继续引用。

### 几何参数仍从一个受检入口发布

先改写 U04 已有的 `kernel/dispatch.c` 几何检查。U05 没改动它，所以旧入口只允许 grid1、block32、shared0；U06 仍固定 grid1，但允许最多四个 warp 和 4096 字节 shared。命令字段 y/z 维度继续由原函数显式置 1，包装入口 `tu_dispatch_launch` 保持 `(1,32,0)`，因此前驱固定测试不会被新几何参数意外改变。

以下完整源码写入 `examples/tutorial/development/kernel/dispatch.c`，共 2 段，按编号拼接后覆盖该文件。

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
int tu_dispatch_launch_geometry(TuRing *ring, u64 code_offset,
                                u64 args_offset, u32 grid, u32 block,
                                u32 shared, u64 *seqno)
{
    GPGPUCommand command = {0};
```
<!-- /tu-source -->

`tu_dma_transfer` 把 guest 物理页与 BAR2 偏移写入 DMA descriptor，提交后等待相同 seqno 的真实完成。`tu_dispatch_upload` 只接受四字节对齐且不超过一页的代码，先申请 staging 页，再通过 H2D 写入 VRAM。若传输失败且 ring reset 也无法确认静止，该页保留而不被误释放。后面的几何入口复用同一个 ring，不自行计算 GPU 结果。

<!-- tu-source unit=06 path=kernel/dispatch.c mode=replace part=2/2 -->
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

`tu_dispatch_launch_geometry` 要求 grid1、32 的整数倍且不超过 128 的 block、最多 4096 字节 shared，并检查代码与参数偏移对齐和映射范围。通过后它填满 64 字节命令字段，再交给 `tu_ring_submit`；返回零只是成功入环。原 `tu_dispatch_launch` 固定包装 `(1,32,0)`，使 U04/U05 调用保持原几何。设备仍须独立检查直接写入 ring 的原始 descriptor，不能只信此内核入口。

这个入口只放宽本单元真正实现的参数，不把 grid 扩成多 CTA。`block & 31U` 拒绝不是 32 的倍数的线程数，因而 `block=31` 和 `block=33` 都在内核入口失败；设备仍必须独立复核原始描述符。`shared=4096` 是可用容量上界，不意味着每条命令总是使用全部空间。返回零仍只表示命令入环，不表示 GPU 程序已完成。

环的第二道提交检查同样需要放宽，否则上述入口构造的合法描述符会被 `tu_ring_submit` 拒绝。下面给出完整的 `kernel/ring.c`，其中 DISPATCH 分支接受本章几何，而 DMA 的单页物理地址、环区重叠、代际与 seqno 检查仍保留。

这里的完整 `examples/tutorial/development/kernel/ring.c` 共 4 段，需按编号拼接。

<!-- tu-source unit=06 path=kernel/ring.c mode=replace part=1/4 -->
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

`tu_reg` 从本卡 BAR0 基址构造 MMIO 寄存器指针，`tu_read64` 用高低高读法避免撕裂完成序号。`tu_ring_reset` 写设备 reset 后检查 generation 恰好前进一步，再重新建立本地 tail 与代际编码 seqno。PCI 配置访问使用该卡 bus/dev/func 的 ECAM 位置，不能借另一张卡的 bus-master 状态。此段保留了前驱 ring 的真实初始化基础，后续几何扩展不会绕过重置确认。

<!-- tu-source unit=06 path=kernel/ring.c mode=replace part=2/4 -->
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

`tu_ring_init` 验证 ring 容量为幂二、descriptor 对齐且位于映射 BAR2 内，随后重置设备并启用 PCI bus-master。它写 ring base/size/control 和 DMA、ERROR、KERNEL_DONE 三类 IRQ 使能，再读回容量确认配置。`tu_ring_submit` 的 DMA 分支仍验证物理页、单页长度、VRAM 范围及不覆盖 ring。U06 放宽的是后续 DISPATCH 几何，不是 DMA 的来源或边界。

<!-- tu-source unit=06 path=kernel/ring.c mode=replace part=3/4 -->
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
<!-- /tu-source -->

`tu_ring_submit` 对 DISPATCH 再次要求 grid1、block32..128 且为 32 倍数、shared≤4096，并拒绝非零 flags 或其它维度。提交前核对设备 generation、错误状态、可用槽和 seqno 未耗尽，再把完整 descriptor 写入本卡 BAR2 ring。release barrier 后更新 tail、启用 ring 并敲 BAR4 doorbell，设备才会异步执行。`tu_ring_wait` 以同代 seqno 轮询故障及完成状态，不把入环误记为 GPU 成功。

<!-- tu-source unit=06 path=kernel/ring.c mode=replace part=4/4 -->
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
<!-- /tu-source -->

`tu_ring_wait` 若看到设备代变化、错误位或故障序号即返回失败；只有完成序号达到目标值才执行 acquire barrier 并返回成功。预算耗尽仍返回失败，不能凭一次 IRQ 或 doorbell 写入假定命令完成。四段 `kernel/ring.c` 拼接成完整文件，保持 DMA、重置与 U06 几何的同一提交路径。等待失败后的缓冲释放仍须遵循调用处的静止确认。

内核包装和环入口受相同几何边界约束，避免一处接受、一处拒绝。真正的安全边界仍在 QEMU 设备：固定负例会绕过包装直接写 ring/MMIO，只有设备再验证才能拒绝非法几何。这里不新增用户态提交接口，也不引入 CUDA 风格的任意 block/grid 维度。下一步要给设备一个独立于 BAR2 的 CTA 对象，才能让 `shared_mem_size` 对应真实存储而非虚构字段。

`reference/kernel/dispatch.c` 的 `tu_dispatch_launch_geometry` 负责构造命令；`reference/kernel/ring.c` 在提交入口再次验证 wire 边界。U06 的 `grid` 固定为 1，`block` 是 32 的倍数且不超过 128，`shared` 不大于 4096。既有 `tu_dispatch_launch` 包装 `(1,32,0)`，S04/U05 固定程序因而继续经同一 ring 与 doorbell 提交。

> **示意片段**：说明 CTA 几何参数从统一合同校验后发布。

```c
int tu_dispatch_launch_geometry(TuRing *ring, u64 code_offset,
                                u64 args_offset, u32 grid, u32 block,
                                u32 shared, u64 *seqno);

/* U06 正向调用：四个 warp、两组每线程一个 u32 的 shared 槽。 */
tu_dispatch_launch_geometry(ring, TU_U06_SHARED_CODE,
                            TU_U06_SHARED_ARGS, 1U, 128U,
                            2U * 128U * sizeof(u32), &seqno);
```

第一个地址指定 GPU 代码在 BAR2 中的偏移，第二个地址指定三个 `u32` 参数所在的 BAR2 偏移。`shared=1024` 为两个各 512 字节的 bank，按整个 CTA 分配。返回 0 表示 descriptor 入环；`tu_ring_wait(seqno)` 观察同代成功 fence 后才消费 D2H 结果。无效几何由内核入口拒绝；编码与共享内存负例使用合法 descriptor，进入设备解释器检查。

### 三种地址不要混用

同一个正向调用涉及至少三套坐标：内核 RAM 的 `page.phys_addr` 是 DMA 的 guest 物理地址，BAR2 的 `0x90000` 等数值是设备显存偏移，`t4` 在 GPU 程序中则是 CTA 共享内存相对字节地址。内核只把代码字节和参数字通过 H2D 拷贝到 BAR2；设备执行期间的 LDS.W/STS.W 不经 PCI DMA，也不接受 CPU 物理地址。把 `t4=284` 误加到 `BAR2.base`，可能在某些数值下仍能读到内存，却完全失去 CTA 私有、初始化与边界检查。下表给出实际固定测试使用的分区，各偏移均与命令环 `0x10000` 分离。

| BAR2 偏移 | 角色 | 所有者或读取者 |
|---:|---|---|
| `0x90000` / `0x94000` | 两份 RV32 `.text` | 内核 DMA 上传；设备取指 |
| `0x91000` / `0x95000` | 各三字参数 | 内核 DMA 上传；GPU LW 读取 |
| `0x92000` | 第一程序输入 | 内核 DMA 上传；GPU LW 读取 |
| `0x93000` / `0x96000` | 两份结果 | GPU SW 写；内核 DMA 读回 |
| `0x97000` | 坏指令测试区 | 内核 DMA 上传；设备 fault |

这些偏移相隔一页，使最多 128 个 `u32` 的数组与参数和代码互不交叠。它们都位于 U02 映射的 BAR2 前 16 MiB；设备的 4 GiB 资源容量与 CPU 页表映射长度仍是不同字段。`tu_dispatch_upload` 将编译后的 `.text` 装入一页 staging，经 ring DMA 写入代码区；结果区先写 `0xdeadbeef` sentinel。执行 SW 后 D2H 读回逐项比较，未写槽仍保留 sentinel 并导致失败。

## 一个 thread ID 怎样区分 warp 与 lane

RV32 程序通过允许的 CSR 形式 `CSRRS rd,mhartid,x0` 取得模拟线程编号。U06 因 `grid=1`，block ID 为 0，编号等于 `warp_id*32+lane`；U05 的 0..31 仍是 warp0 的同一组值。设备端按 `(block_id<<13)|(warp_id<<5)|lane` 形成该模型编号；可读 CSR 集合保持为此 `mhartid` 形式。将编号低五位取出得到 lane，右移五位得到 warp，才能给每个线程指定不冲突的共享槽。

> **示意片段**：示意 thread ID 拆分为 Warp 索引与 lane 索引。

```asm
csrrs   t0, mhartid, x0
andi    t1, t0, 31          /* lane = id & 31 */
srli    t2, t0, 5           /* grid=1: warp = id >> 5 */
slli    t4, t0, 2           /* u32 slot byte offset */
```

这是 `tests/gpu/shared_barrier.S` 中实际编入 RV32 ELF 的取号片段。`slli` 乘以四，是因为每槽存一个 32 位整数；它并未把共享内存地址转成 CPU 指针。一个 96-thread CTA 中，warp2 的 lane7 得到编号 71，对应首 bank 的字节偏移 284。若解释器错误地让每个 warp 的 `mhartid` 都从 0..31 重新开始，不同 warp 将覆盖同一槽，固定数值断言会在多 warp 几何下失败。

## 自定义指令只在本设备的 U06 子集有效

共享内存访问与屏障使用本项目在 RISC-V `custom-1` 空间定义的 opcode `0x2b`，编码见 `support/tu_device_abi.h`。`funct3=1` 的 LDS.W 把共享内存的一个字读到寄存器，`funct3=2` 的 STS.W 把寄存器字写入共享内存，`funct3=0` 且其它字段全零为 BAR。LDS.W 使用 I 型有符号 12 位 offset，STS.W 使用 S 型有符号 12 位 offset；两者以寄存器与立即数相加后的 u32 位型为共享相对地址。设备检查四字节对齐及 `command.shared_mem_size` 范围，即使 LDS.W 目的寄存器为 x0 也执行同样检查。

| 指令形式 | 编码边界 | 成功后的状态 |
|---|---|---|
| `BAR` | opcode 0x2b、funct3=0、其余字段为零 | 到达本代同 PC 屏障并暂停或释放 |
| `LDS.W rd,imm(rs1)` | funct3=1、I 型有符号 offset | 从本 CTA shared 读一个 u32 |
| `STS.W rs2,imm(rs1)` | funct3=2、S 型有符号 offset | 向本 CTA shared 写一个 u32 |
| 其它 funct3/非零 BAR 字段 | 不属于 U06 子集 | KERNEL_FAULT；成功 fence 不推进 |

`tests/gpu/shared_barrier.S` 用 `.word` 表达这些编码，编译器按 RV32I+Zicsr/ILP32 生成 ELF32，再由构建器抽取 `.text` 字节上传。设备解码器接收这些指令字，并由 LDS.W/STS.W 在各 lane 间通过 shared 传值。U04/U05 独立镜像拒绝 opcode `0x2b`；`TU_STAGE=6` 的累计镜像加入解释规则。`GPGPU_CMD_VERSION` 继续标识 descriptor 结构版本，seqno 仍由原 ring 协议管理。

[RISC-V 官方 opcode 表](https://docs.riscv.org/reference/isa/v20260120/unpriv/rv-32-64g.html)列出 `custom-1` 编码空间以及 I 型、S 型字段布局；本设备在此定义 `BAR/LDS.W/STS.W`。设备屏障固定为原 CTA 参与者在同一 PC site 到达后发布共享数据。[NVIDIA PTX 的 CTA barrier 文档](https://docs.nvidia.com/cuda/parallel-thread-execution/index.html#parallel-synchronization-and-communication-instructions-bar)提供线程集合等待的概念参照，具体参与者和顺序由本章的私有 ISA 与固定程序约束。

### 屏障是有参与者集合的状态，不是空操作

先新增 `device/tu_cta.h`，把存储、参与者和屏障代际放在同一个对象里。对象由一次 `tu_simt_execute` 的栈帧持有，而不是放进全局 PCI 卡状态；下一个 DISPATCH 必须重新初始化，六卡也各有自己的实例。`TU_CTA_MAX_WARPS` 只描述本阶段最多四个软件 warp，不是 QEMU 宿主线程数。

下面的 `examples/tutorial/development/device/tu_cta.h` 共 1 段，即完整头文件。

<!-- tu-source unit=06 path=device/tu_cta.h mode=replace part=1/1 -->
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

<!-- tu-source unit=06 path=device/tu_cta.c mode=replace part=1/2 -->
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

<!-- tu-source unit=06 path=device/tu_cta.c mode=replace part=2/2 -->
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

先到达的一部分 lane 只登记 `issue_mask`，没有立刻要求全 CTA 同一时刻执行 BAR；其它路径还能继续。重复到达同一代或不同 PC 的 BAR 返回 false，解释器把它变成 KERNEL_FAULT。只有每个 warp 都交出原始 32 位全掩码，才同时清零等待位并进入下一代。即便没有活跃 lane，`tu_cta_has_waiters` 仍能阻止缺席参与者造成假成功。

`reference/device/tu_cta.c` 初始化 `TuCta` 时把 `shared[4096]` 置零，并记录本次 `shared_size`、warp 数、每 warp 的 arrived mask、generation 与 barrier PC。每个 warp 已到达的 lane 暂时从 ready mask 扣除，尚未到达的路径和其它 warp 可以继续前进。只有原始 CTA 的所有 warp 都有 `arrived == UINT32_MAX`，本代才清除等待 mask、推进 generation 并让线程继续。若一个 lane 已 EBREAK 而其它 lane 正等待其抵达，不能把参与人数缩小为“还活着的线程”；没有可推进路径时必须 fault，而不是发布成功 fence。

> **示意片段**：说明 arrived 掩码只记录实际参与屏障的活跃 lane。

```c
if (cta->barrier_active && cta->barrier_pc != pc)
    return false;
cta->arrived[warp] |= issue_mask;
for (uint32_t w = 0; w < cta->warp_count; ++w) {
    if (cta->arrived[w] != UINT32_MAX)
        return false;
}
```

这段摘录把到达位置和释放条件并排展示；完整代码还会检查重复到达，并在第一次到达时设 `barrier_pc`。同一代的不同分支可以分批到达同一指令地址，但分别到达两个不同 BAR 位置会失败。本项目没有命名屏障、动态参与者减少或跨 CTA 同步，不能把任意不同 PC 的 BAR 自动视为一组。`TU_STAGE=6` 的 4096 issue 预算覆盖整个 CTA，不是每个 warp 各有 4096 次；无界循环也必须有界返回故障。

## 把 CTA 对象接入 RV32 解释器

接下来把 CTA 对象接入解释器，不改早期设备 ring 的成功与故障退休规则。下面七段按编号拼接成完整 `examples/tutorial/development/device/tu_simt.c`，其中既有取指/ALU 路径和新增屏障路径一同可见；它不预装 U07 的 pending load 或未来多 CTA 功能。`tu_cta.h` 已由上面的完整文件提供，私有 opcode 与 warp 位偏移由本仓库提供的 `support/tu_device_abi.h` 定义。代码块不包括固定 RV32 程序；固定程序仍由构建器作为真实 ELF32 `.text` 上传。

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=1/7 -->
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

`tu_simt.c` 引入本次 dispatch 私有的 `TuCta` 定义和 custom-1 指令常量，仍保留前驱每 lane 寄存器与 PC。VRAM 字读写继续采用小端逐字节组合，取指/LW/SW 仍用对齐及范围检查。`TU_WARPS` 在 U06 为四个上限，实际参与个数由 block 线程数决定。此完整文件的七段按编号拼接，前驱代码也一并展示而非让读者另找缺失函数。

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=2/7 -->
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

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=3/7 -->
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

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=4/7 -->
```c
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
```
<!-- /tu-source -->

`custom-1` 只接受字段全零的 BAR、I 型 LDS.W 与 S 型 STS.W，非法 funct3 直接拒绝。偏移立即数分别按 I/S 字段恢复为有符号值，实际共享地址还要在执行段内检查。B-type 分支、JAL 对齐和唯一 `mhartid` CSR 仍沿原解释器解码。这个分支只是确认指令形式，不能凭合法编码跳过 CTA 共享数组的边界检查。

第二块从 ready mask 扣掉本代已抵达屏障的 lane，同时保留可前进的分支与其它 warp。若没有可选路径但仍有活跃 lane 或屏障等待者，执行器返回故障；全体正常退出才返回成功。选出一组并完成取指后计一次 issue，因此 4096 是整个 CTA 的指令组预算。轮转指针按软件调度顺序给不同 warp 候选资格。

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=5/7 -->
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

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=6/7 -->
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

逐 lane 的整数和六种 B-type 比较保留 U05 语义，只有当前 issue mask 对应的寄存器与 PC 改动。`mhartid` 把所选 warp 编号与 lane 编号组合，使 128 线程各有可区分的槽位。分支两种结果同轮出现才累加 split，不能用屏障等待数代替控制流统计。循环末如仍有活跃 warp，返回失败而不发布成功 fence。

第三块严格区分 BAR、LDS.W 和 STS.W 的编码，非法 funct3 或非零 BAR 字段立即失败。BAR 到达时只更新该组 lane 的下一 PC 并登记位置；这些 lane 仍被 arrived mask 挡住，直到全 CTA 同一代、同一 site 到齐。两代屏障由 CTA 对象的 generation 隔开，不能让第一代等待位代替第二代到达。错误路径直接返回 false，设备不能给该 seqno 发布成功 fence。

<!-- tu-source unit=06 path=device/tu_simt.c mode=replace part=7/7 -->
```c
    if (tu_cta_has_waiters(&cta))
        return false;
    return true;
}
```
<!-- /tu-source -->

全部 warp 的 live mask 归零后，解释器仍检查 CTA 是否留有到达但未释放的屏障参与者。只要有等待位，不能把 EBREAK 后的空 ready mask 当成成功。返回 `true` 才允许设备 ring 更新完成序号及 KERNEL_DONE；故障前的 VRAM 写入可能部分可见。七段合成的文件因此保留了明确的屏障收口边界。

最后一块让 LDS.W/STS.W 真正访问每次 dispatch 的 shared 数组，而不是将地址误作 BAR2 偏移。`mhartid` 的 warp 位使 64/96/128-thread 几何获得不同槽位，同时保持 U05 warp0 的 0..31 编号。所有 warp 退出后还要确认没有屏障等待者，才能将解释器结果视为成功。若某 lane 在 fault 前已写 VRAM，旧内容可能部分可见；此子集只保证不推进故障命令的完成 fence。

### 等待线程并没有继续执行下一条指令

`tu_simt_execute` 在每次 issue 前从 ready mask 扣掉本 warp 已抵达屏障的 lane，再用其余线程的最小 PC 选下一组。一个 warp 的部分 lane 可以先到达 BAR，同 warp 另一条分支仍能运行；若整 warp 都在等待，调度器转到其它 warp。BAR 把到达 lane 的 PC 指向下一条，但这些 lane 须等 `tu_cta_release_if_complete` 清空 arrived mask 后才继续。若全部活跃线程被等待 mask 排除或预算耗尽，解释器返回 false，设备发布 KERNEL_FAULT。

> **示意片段**：说明 scoreboard 按就绪状态选择可发射 Warp。

```c
uint32_t ready = warps[candidate].live_mask;
ready &= ~cta.arrived[candidate];
/* 从 ready lane 里按最小 PC 构造本次 issue_mask。 */
if (opcode == TU_GPU_OPCODE_CUSTOM1 &&
    funct3 == TU_GPU_FUNCT3_BARRIER) {
    if (!tu_cta_arrive(&cta, pc, selected, issue_mask))
        return false;
    tu_cta_release_if_complete(&cta);
    continue;
}
```

这是 `reference/device/tu_simt.c` 中调度与 BAR 路径的相邻逻辑节选，中间省略了取指和解码。`ready` 与 `issue_mask` 是每 warp 的 32 位 lane 位图，位 0 对 lane0。第一代释放以后，下一代再次遇到 BAR 时 `arrived` 已清零、`generation` 已递增；旧等待者不会自动算作新一代到达。本单元只有一个 CTA，轮转选择 warp 定义软件执行顺序。

## 为什么正向程序要把共享数据分成两个 bank

第一个正向程序的目标是让每个 warp 先发布自己的输入，再读取前一个 warp 的输入，并写出结果供下一个 warp 使用。若第二阶段把结果覆盖在输入原址，warp0 可能已覆写自己的输入而 warp1 尚未来得及读取它；屏障只保证前阶段写入完成，不保证下一阶段所有读取在任何写入之前。固定程序因此把 bank0 保持只读，所有第二阶段写入转到 bank1，然后再设第二代屏障。这个布局让两次交换与设备选择 warp 的先后无关，而不是靠当前 round-robin 顺序碰巧得到正确数值。

| 区域 | 字节范围，以 128-thread CTA 为例 | 谁写、谁读 |
|---|---:|---|
| bank0 | `[0,512)` | 各 thread 写本槽原输入；各 thread 读前一 warp 同 lane 槽 |
| bank1 | `[512,1024)` | 各 thread 写本槽第一轮和；各 thread 读后一 warp 同 lane 槽 |
| shared 总容量 | 1024 | command 的 `shared_mem_size` 必须覆盖两区 |

`bank1_base=warps<<7`，因为一个 warp 有 32 个 `u32` 槽，即 128 字节。以四 warp 的 lane7 为例，warp2 的首槽地址是 `(2*32+7)*4=284`；其 bank1 地址是 `512+284=796`。即使另一个 warp 正在读取 bank0 的 284，写到 796 也不会修改它的来源。共享地址仍经过设备 `tu_cta_word_valid` 检查，越界或未对齐不会被悄悄映射到 BAR2 的相邻位置。

```text
/* bank0：各线程写入原输入，第一代 BAR 后读取前一 warp。 */
.word   ((28 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* STS.W */
.word   0x0000002b                                   /* BAR 0 */
.word   ((29 << 15) | (1 << 12) | (30 << 7) | 0x2b)   /* LDS.W */
add     t6, t3, t5
slli    t5, a3, 7     /* bank1 基址 = warps * 128 */
slli    t4, t0, 2     /* 重算本 thread 槽，不能沿用前一 warp 地址 */
add     t4, t4, t5
.word   ((31 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* STS.W */
.word   0x0000002b                                   /* BAR 1 */
```

代码节选省略了更早的前一 warp 地址和更晚的下一 warp 地址计算，完整逻辑在 `tests/gpu/shared_barrier.S`。`t3` 保存本 thread 输入，`t5` 先得到前一 warp 输入，`t6` 保存两者之和；写入 bank1 前必须用 `t0<<2` 重算本 thread 槽。第一代 BAR 保证 bank0 原输入已由全部 CTA 参与者发布；第二代 BAR 保证 bank1 的和已由全部参与者写入。最后程序读取下一 warp 的 bank1 同 lane 值并执行 SW 到 BAR2 输出，EBREAK 才标记线程退出。

取 `card=0,round=1,block=64` 的 lane7 为例，输入公式是 `card*10000+round*317+warp*97+lane*3`。warp0/lane7 为 `317+21=338`，warp1/lane7 为 `317+97+21=435`；两者第一轮和都是 773，因此第二代屏障后两 warp 的 lane7 都应输出 773。块大小为 32 时前一 warp 和下一 warp 都是自己，预期则为 `2*input[lane]`。固定测试每轮每 lane 逐项比较，不以“有一个值非零”代替跨 warp 交换证据。

### 第二份程序核对编号与两代可见性

`tests/gpu/barrier_probe.S` 不与第一程序重复数值公式。每个 lane 首先从位于全部线程槽末尾的 spare 字读取初值到私有 `s0`，随后才发生本程序的任何 STS；第一代 BAR 之前，线程把 `bias + warp*256 + lane` 写入自己的共享槽。第一代 BAR 后，每个线程读出并加一、覆写自己的槽，仅 thread0 另外把 spare 改成 1；第二代 BAR 后，各线程读取前一 warp 同 lane 的槽，把结果加上先前的 `s0`，再写到 BAR2。spare 在每条 dispatch 创建时应为零，所以结果仍符合下方公式；连续运行第二轮而不 reset，能检出错误的跨 dispatch spare 残留。

```text
probe_input(warp,lane) = bias + warp*256 + lane
probe_after_generation_0(warp,lane) = probe_input(warp,lane) + 1
probe_output(warp,lane) =
    bias + previous_warp(warp)*256 + lane + 1
```

这三个式子给出共享槽写入、更新和跨 warp 读取后的期望值。固定测试用 `bias=card*1000+round*71+block`，所以同一个 block 在不同轮、不同卡都得到不同结果。`previous_warp` 在 warp0 处回绕至最后一个 warp；若设备把 warp0 的编号误当成整 CTA 的唯一 warp，64/96/128 的逐项断言会失败。设备输出经 D2H DMA 交给 RVOS 内核逐项比较。

spare 的相对字节地址是 `warps<<7 = block_threads*4`，因此 probe 的 `shared_mem_size` 是 `block_threads*4+4`，最大 516 字节。每个 lane 的 spare LDS 都在该 lane 首次 STS 之前；别的 lane 可能已写自己的槽，但尚不能写 spare。thread0 对 spare 的 STS 在第一代 BAR 之后，届时所有 lane 都已读到 dispatch 初值。第二代 BAR 让 thread0 的 spare 写和各线程更新后的槽都结束，再允许其它 lane 读取跨 warp 数据。固定测试对同一 block 连续运行两轮 probe，中间保留 ring 配置并做 DMA 传输；每轮都独立检查 shared 的初始零态。

```text
slli    t4, a3, 7       /* spare = warps * 128 */
.word   ((29 << 15) | (1 << 12) | (8 << 7) | 0x2b) /* LDS.W s0 */
/* 本 thread 的 STS.W 与第一代 BAR 之后： */
bne     t0, x0, .Lspare_done
addi    t6, x0, 1
slli    t4, a3, 7
.word   ((31 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* STS.W spare */
.Lspare_done:
/* 第二代 BAR、读取前一 warp 槽之后： */
add     t5, t5, s0
```

这段是真实 `barrier_probe.S` 的三个位置节选，注释省略了槽地址计算和两条 BAR；完整程序仍由 RV32 ELF 字节执行。`s0` 是每 lane 私有寄存器，保存的是改写 spare 以前读到的初值，不是第二代屏障后的新值。如果 shared 在每条 dispatch 开始都被置零，`s0=0`，原有输出公式不变；若第二次 probe 错误继承第一轮的 spare=1，全部输出会多一，逐项比较就会失败。这比只阅读 `tu_cta_init` 中的 `memset` 更直接地约束了可观察行为。

| card | block | round | warp/lane | probe 预期 |
|---:|---:|---:|---:|---:|
| 0 | 32 | 1 | 0/7 | `0+71+32+0+7+1=111` |
| 0 | 64 | 1 | 0/7 | `0+71+64+256+7+1=399` |
| 0 | 64 | 1 | 1/7 | `0+71+64+0+7+1=143` |
| 5 | 96 | 2 | 2/7 | `5000+142+96+256+7+1=5502` |

这些具体值用于手工核对公式与错误日志，设备仍执行上传的 RV32 指令。第一行只有一个 warp，前一 warp 仍是自身；第二、三行验证两个 warp 的回绕方向。最后一行叠加六卡中的最高 ordinal、第二轮输入和三 warp 几何，因此能揭露遗漏卡号或轮次的错误。固定门禁逐项比较全部输出元素，表中四格用于定位。

## 固定验证如何穿过 DMA、ring 与 IRQ

`tests/units/u06.c` 对枚举到的 1 或 6 张卡分别建立 `TuRing`，上传两份 RV32 blob，并在每卡上以四种 block 大小、两轮输入运行两个正向程序。输入、参数和结果 sentinel 经单页 H2D DMA 进入 BAR2；DISPATCH 完成后等待 fence，再以 D2H DMA 取回最多 128 个结果。正向运行前记录本卡 `tu_irq_count`，完成后要求计数增加，以验证 KERNEL_DONE 经设备、PLIC 和本地 ISR 到达。等待方式为有界轮询，Task 阻塞/唤醒由后续异步运行时章节实现。

> **示意片段**：示意共享内存与屏障在不同 CTA 尺寸下的检查矩阵。

```c
for (u32 block = 32U; block <= 128U; block += 32U) {
    for (u32 round = 1U; round <= 2U; ++round) {
        if (tu_u06_shared(ring, &page, card, block, round) != 0)
            goto done;
    }
    /* 两次 probe 之间没有其它 DISPATCH 或 reset。 */
    for (u32 round = 1U; round <= 2U; ++round) {
        if (tu_u06_probe(ring, &page, card, block, round) != 0)
            goto done;
    }
}
```

这段展示当前固定测试的关键循环顺序：同一 block 先连跑两轮共享交换，再连跑两轮 spare 零态 probe。后两轮之间没有其它 DISPATCH 或 reset，若 shared 错误跨 dispatch 保留，第二轮会读到上一轮写入的 spare=1。每卡四种几何各运行四次正向 DISPATCH；外层 `card` 由实际 PCI 枚举数确定，不能把容量 `TU_CARD_COUNT=6` 当作始终插了六张卡。`tu_u06_shared` 和 `tu_u06_probe` 都逐线程比较数值，故障编码则只在 card0 执行，不能称六卡的每个错误场景都逐卡覆盖。

## 让错误进入设备后仍不误发布 fence

正向完成后，固定测试通过 H2D 上传若干真实坏指令字，使用合法的几何和参数提交 DISPATCH。它先记录当前 `COMPLETED_SEQ`，再要求 `tu_ring_wait` 返回失败、`GPGPU_ERR_KERNEL_FAULT` 置位、`FAULT_SEQ` 等于本次命令 seqno，且旧的完成水位原样保持。每一条坏命令后都执行 `tu_ring_init`，让 sticky fault 经 reset 后才开始下一条；不允许沿用已有错误状态制造虚假的负例通过。部分坏程序可能在 fault 前写过数据；测试要求的是不发布成功 fence，而不是已写 BAR2 自动回滚。

设备侧 `tu_ring_tick` 先从 BAR2 ring 复制 descriptor 并增加 `RING_HEAD`，然后验证版本与递增 seqno，再识别 DISPATCH、DMA 或非法 opcode。DISPATCH 会清空上一次 SIMT 计数并调用 `tu_simt_execute`；返回 false 时立刻 `tu_fault(...KERNEL_FAULT, command.seqno)` 并停止本轮消费。成功时先置 KERNEL_DONE 原因，再更新 `last_seq` 与 `completed_seq`，最后 `tu_update_intx` 发布电平。因而 `RING_HEAD` 已前进不等于成功退休，只有完成水位与 fence 才表示对应命令可消费；故障测试恰好约束这一差别。

> **示意片段**：说明错误派发保留失败状态，并以真实完成水位阻止假成功 Fence。

```c
if (!tu_simt_execute(card->vram_ptr, TU_BAR2_SIZE, &command,
                     &card->simt_stats)) {
    tu_fault(card, GPGPU_ERR_KERNEL_FAULT, command.seqno);
    return;
}
card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
card->last_seq = command.seqno;
card->completed_seq = command.seqno;
tu_update_intx(card);
```

这是 `reference/device/tu_device.c` 的 DISPATCH 成功/失败关键路径节选，省略了同环 DMA 和其它 opcode 分支。设备在解释器成功返回后置 KERNEL_DONE、更新完成 seq，再由 `tu_update_intx` 发布中断电平，使 ISR 观察到一致的状态与 fence。错误路径记录 fault seq 并停止环，成功水位保持原值。测试同时核对完成水位、故障状态与 IRQ；RING_HEAD 只表示 descriptor 已被设备消费。

| card0 负例 | 期望捕获的边界 |
|---|---|
| `funct3=3` | 未定义的 custom-1 形式被拒绝 |
| BAR 的 rd、rs1、rs2 或 funct7 非零 | 不能把任意编码解释成屏障 |
| LDS.W/STS.W 地址为 `shared+2` | 四字节对齐检查 |
| LDS.W/STS.W 从 128 字节处开始 | 四字节访问越过 128 字节容量 |
| `shared_mem_size=0` 时 STS.W | 没有共享区域不得落到 BAR2 |
| 一半线程 EBREAK，另一半抵达 BAR | 固定参与者缺席使本代无法完成 |
| 两条路径抵达不同 PC 的 BAR | 同一代必须是同一个屏障位置 |

这里的 `shared+2` 和 128 字节边界由执行中的 RV32 寄存器计算，设备在 LDS.W/STS.W 时检查地址。缺席参与者先登记并等待；当没有其它 ready 路径能使原 CTA 集合到齐时，设备返回故障。不同位置负例把奇偶 lane 分到两个 BAR 指令，要求同代 site 身份一致才释放。每项都检查错误位、错误 seqno 和完成水位，覆盖具体的故障发布路径。

> **示意片段**：说明错误派发保留失败状态，并以真实完成水位阻止假成功 Fence。

```c
completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                           GPGPU_REG_COMPLETED_SEQ_HI);
tu_dispatch_launch_geometry(ring, TU_U06_BAD_CODE,
                            TU_U06_SHARED_ARGS, 1U, 32U,
                            shared, &seqno);
tu_unit_expect_fault(ring, seqno, completed,
                     GPGPU_ERR_KERNEL_FAULT);
tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
```

这段压缩展示 `tu_u06_bad` 的顺序，真实源码逐次检查每个返回值。`completed` 必须在坏 DISPATCH 之前读取，且上传坏代码的 DMA 已完成，否则会拿错比较基线。`tu_unit_expect_fault` 既检查失败返回，也检查错误寄存器、fault seq 与完成水位。最后一次 `tu_ring_init` 含 reset 与 ring 重配置；若 reset 失败，固定测试继续返回非零，不会继续提交下一条坏命令。

## 失败收尾与复现边界

每次正向 DMA 的 staging 页由 RVOS `dma_alloc_pages(0)` 创建，内核侧 `tu_unit_copy` 只在 H2D 前写它、D2H 完成后读它。若 DISPATCH 或等待失败，程序仍会走 `tu_unit_reset_all`，逐卡尝试 reset；只要任一卡 reset 未确认，保留 staging 页并打印 cleanup 失败，而不是释放仍可能被设备访问的物理页。reset 的代际读回与 acquire 顺序属于 S03 的安全前提；本单元没有新增异步 worker join 或跨 CTA 资源池。正常通过也必须 reset 后才释放 DMA 页，因此连续跑下一单元不会继承 U06 的 IRQ/fault/共享状态。

失败时清理还有一个经常被忽略的多卡边界：即使在 card2 的数值比较处提前退出，card0、card1、card2 三条已建立的 ring 都需要尝试 reset。`tu_unit_reset_all` 会走完整个 `count`，而不是碰到第一张失败卡就停止；只有全部 reset 的 generation 读回成功才调用 `dma_free_pages`。尚未建立的 card3..5 不在本次清理集合内。这个规则既适用于正常正向路径，也适用于 card0 的故障编码循环之后；不能为了节省一次 reset 让原本的 DMA staging 页在仍可能被访问时回到内核分配器。

> **示意片段**：说明 CTA 结束后共享资源和屏障状态的清理断言。

```c
bool cleanup_ok = true;
for (u32 i = 0; i < count; ++i) {
    if (tu_ring_reset(&rings[i]) != 0)
        cleanup_ok = false;
}
if (!cleanup_ok)
    return -1; /* 保留 staging 页并报告清理失败。 */
dma_free_pages(page);
```

`tests/units/tu_test_support.c` 在失败处打印清理标记，并检查 `page` 是否已分配。`count` 随每卡 Ring 初始化更新，因此循环只处理已初始化对象。reset 确认失败时保留页并返回非零，避免设备仍访问旧物理页；该确认由当前 QEMU bottom half 与 BQL 的取消路径提供。引入独立宿主 Worker 时，还需以相应 quiet/join 条件确认释放时点。

```bash
make -C examples/tutorial run UNIT=06 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=06 PROFILE=development DEVICES=6
```

这些命令应在具备本仓库构建依赖的 Ubuntu 24.04 环境执行；前两条分别构建独立的一卡、六卡拓扑配置，运行同一个 U06 累计程序。reference 验收检查 `TU U06 CHECK cards=N CTA shared, two barriers, geometry and faults`、`TU UNIT PASS unit=06` 及外层 `TU RUN PASS unit=06 profile=reference devices=N markers=7 ...`。development 先完成 U01–U05 前驱及本单元模块，再以自己的源码摘要和运行日志验收；未实现分支保持非零或 TODO 状态。

若运行失败，按最早诊断定位：setup 查代码 blob 与 DMA fence，`positive card/block/round` 查 GPU 指令、共享 bank 和逐项结果，`kernel-irq card` 查 KERNEL_DONE mask、设备电平与 PLIC 服务，`invalid-program item` 查 fault seq、错误位及 sticky reset。单卡结果验证本卡数值，六卡结果再验证各卡 backing 与 ordinal 隔离。构建器记录 RV32 ELF、`.text`、RV64 固件和 QEMU 设备源码摘要，将数值结果绑定到实际执行字节。

U06 的一次 DISPATCH 只含一个 CTA、最多四个软件 warp，共享内存在该 CTA 内初始化并只随本次命令存活。两代同位置屏障要求原始 CTA 的全部 lane 到达同一指令位置才释放等待者；无效几何、错位到达和预算耗尽须落入明确故障分支。[U07](07-warp-scoreboard.md) 在这套多 warp 执行器中增加延迟 Load 与记分牌，观察一个 warp 等待时其它 warp 的真实前进。
