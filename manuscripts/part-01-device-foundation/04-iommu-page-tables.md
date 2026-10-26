# 第04章：IOMMU 实现：设备接入与页表

> 本章承接 [U03](03-ring-dma-irq.md) 的 DMA 路径；[U05](05-iommu-dma-faults.md) 继续检查故障与安全回收。

本章从当前 U03 开发树完成四处 U04 增量。板级系统 IOMMU、
共享 ABI、`kernel/iommu.h` 与 `support/tu_main.c` 的启动顺序已提供，
无需重写这些文件；下表中的代码块均在本章给出插入或替换位置。

| 文件 | 本章操作 |
|---|---|
| `kernel/mmio.c` | 保留已有 ECAM 映射，追加 IOMMU 控制页与 ABI include |
| `device/tu_device.c` | 加 ABI include，仅替换 `tu_dma_command` 的地址窗口条件 |
| `kernel/iommu.c` | 按顺序拼接“IOMMU 驱动文件”小节内的 C 代码块，替换占位文件 |
| `kernel/ring.c` | 加本卡租约助手，完整替换 reset、submit、wait |

## 地址与访问路径

[U03](03-ring-dma-irq.md) 的描述符已做范围检查，但 `kernel_addr` 仍是 guest 物理地址，没有 IOMMU（输入输出内存管理单元）逐页隔离。U04 先把暂存页映到设备 IOVA，只改发给设备的描述符副本；IOMMU 按 requester ID（RID）选页表与权限，独立于 CPU 的 Sv39 翻译。

| 地址 | 本章中的含义 | 谁使用 |
|---|---|---|
| `DmaBuffer.cpu_addr` | staging RAM 的 CPU 虚地址 | RVOS 经 CPU Sv39 读写 |
| `DmaBuffer.phys_addr` | 同一 staging RAM 的 guest 物理地址 | 内核申请 IOMMU 映射的 RAM 物理页 |
| 设备端 `kernel_addr` | 映射所得 IOVA；调用方请求中的同名字段仍为 PA | 设备 DMA 请求经 IOMMU 翻译 |

```text
H2D传4096字节:
  1. CPU分配staging页（物理页）
  2. CPU把4096字节数据写到staging页
  3. IOMMU把staging页映射到IOVA
  4. DMA描述符写IOVA
  5. 设备DMA读IOVA → IOMMU → staging页 → 读到数据
  6. 设备把数据写到BAR2显存
```

staging 是 RAM 暂存页；调用方 `request.kernel_addr` 保持 PA，设备副本的同名字段才变成 IOVA，`kernel_args` 始终是本卡显存 offset。按以下六个阶段区分提交、完成、IRQ 与安全回收：

```text
1. IOMMU 初始化
   tu_iommu_setup 检查 CAP，配置 DDT/CQ/FQ 并确认启用。
   为每卡建页表并按顺序发布设备上下文。
   目录/翻译失效及 IOFENCE.C 完成后标记 attached；全部卡成功才设 ready。

2. 提交与映射
   构造 GPGPUCommand（kernel_addr=staging PA）；tu_ring_submit 校验并复制请求。
   tu_iommu_prepare → tu_iommu_map，映射及失效确认后将副本地址换为 IOVA。
   分配 seqno、记录 generation，volatile 结构体赋值写 BAR2 环槽；
   release → TAIL → RING_CTRL → MMIO 屏障 → BAR4 Doorbell。

3. DMA 执行
   Doorbell 触发取命令、HEAD++、校验；HEAD 不代表完成。
   H2D：经 IOMMU 读 RAM → 设备暂存 → VRAM；
   D2H：VRAM → 设备暂存 → 经 IOMMU 写 RAM。
   成功推进 completed_seq，使能时发 INTx；fault 停 ring，不推进成功水位。

4. GPGPU DMA 完成中断
   INTx → PLIC claim → 扫描共享 IRQ 各卡已使能 pending → 逐卡 ACK；
   MMIO 屏障 → PLIC complete；循环至 claim=0，恢复寄存器并返回。

5. 等待与解除映射
   tu_ring_wait 先查代次/错误/fault，再查 completed_seq >= seqno；成功后 acquire。
   清 PTE → IOTINVAL.VMA → IOFENCE.C 完成 → 清记录，才可复用。
   故障先确认 quiet/reset 再释放；超时仍在途则 fail-stop。

6. IOMMU 故障队列
   tu_iommu_faults 读取 FQ 的 RID/IOVA/访问/原因，推进 FQH。
   FQ 是诊断而非完成；队列错误或溢出 fail-stop。
```

IRQ 是通知，不替代完成水位；安全释放还要求设备已完成或可靠停止，并撤销旧翻译。

## 已提供的接入与地址布局

板级 {download}`rscvos.c <../../tgpgpuos/hw/riscv/rscvos.c>` 接入系统 IOMMU：MMIO 基址 `0x03010000`、大小 4 KiB，中断接 PLIC 18～21，仅启用 S-stage 翻译。{download}`tu_main.c <../../examples/tutorial/support/tu_main.c>` 在 DMA 测试前调用 `tu_iommu_setup`，失败即停。

共享 {download}`riscv_iommu_abi.h <../../shared/riscv_iommu_abi.h>` 定义 IOVA 窗口从 `0x100000000` 起、大小 1 GiB，页粒度 4 KiB。RID 由 PCI BDF 编码，用于选择各卡的设备上下文与页表。

假设初始化已完成、ring 已配置，分配器返回 staging PA `0x81000000`，卡 0 当前 IOVA 窗口为空；下面展开一次 4096 字节 H2D，实际地址以 `page.phys_addr` 为准。调用方提交 PA，映射和 IOVA 替换由提交路径完成。

```text
1. 分配并填充 staging
   dma_alloc_pages 得到 page，假设 page.phys_addr = 0x81000000。
   CPU 经 page.cpu_addr 写入 4096 字节。

2. 构造请求并提交
   GPGPUCommand request = {0}；
   version = GPGPU_CMD_VERSION，opcode = GPGPU_CMD_DMA；
   kernel_addr = page.phys_addr，kernel_args = 0x2000；
   grid_dim[0] = 4096，flags = 0，其余字段保持零。
   tu_ring_submit 复制 request；
   prepare 内部调用 tu_iommu_map(0, command.kernel_addr,
       command.grid_dim[0], false, &op->map, &iova)。

3. 发布 IOMMU 映射
   map 建立 IOVA 0x100000000 → RAM PA 0x81000000 的设备可读映射。
   PTE 写入 → release → CQ: IOTINVAL.VMA → CQ: IOFENCE.C。
   确认完成后返回映射句柄与 iova = 0x100000000。

4. 完成设备描述符副本
   prepare 将 command.kernel_addr 改为 0x100000000；
   kernel_args 仍为显存 offset 0x2000，长度仍为 4096。
   submit 分配 command.seqno，并记录映射租约的 seqno/generation。

5. 发布到命令环
   CPU 以 volatile 结构体赋值将 command 写入 BAR2 环槽。
   release → 写 TAIL → 写 RING_CTRL → MMIO 屏障 → BAR4 Doorbell。

6. 设备执行 H2D
   设备取出命令，pci_dma_read 访问 IOVA 0x100000000；
   IOMMU 按卡 0 的 RID 翻译到 RAM PA 0x81000000。
   数据先进入设备暂存数组，再 memcpy 到 BAR2 显存 offset 0x2000。
```

`IOTINVAL.VMA` 失效旧地址翻译，目录失效命令 `IODIR.INVAL_DDT` 在本项目中记作 `IODIR_DDT`；`IOFENCE.C` 用于确认前述失效操作完成。普通 DMA 翻译自动进行，不必每次 DMA 都发 CQ 命令；成功仍须检查 GPU `COMPLETED_SEQ` 和设备错误。

设备访问未映射或无权限的 IOVA 时，IOMMU 拒绝 DMA，并按报告配置写入 FQ；内核读取记录，定位哪张卡、哪个地址、因何失败。设备的 PCI DMA 调用也会返回失败，本项目据此 fault 且不推进成功序号。FQ 不是成功队列；没有 FQ 记录也不证明 DMA 成功，队列状态和报告控制会影响所见记录。

以下地址仅作失效与回收顺序示例，项目按 PSCID 失效翻译，并非只清一个 IOVA 页：

```text
假设 IOVA 0x100002000 → RAM PA 0x80202000
设备已完成该 DMA 或已可靠停止
  → 清叶 PTE → release → CQ: IOTINVAL.VMA（按 PSCID）
  → CQ: IOFENCE.C 确认前述失效操作完成
  → 清软件映射记录 → 复用 IOVA / 回收 RAM 页
```

只清 PTE 时旧缓存翻译仍可能被使用；`IOFENCE.C` 不负责停止设备。设备停止或完成、翻译撤销两项条件都满足后，才可安全回收页面。

下表偏移相对 CPU MMIO 基址 `0x03010000`；CQ/FQ 槽位在 RAM，寄存器只负责定位与控制队列。`IOFENCE.C` 是 CQ 命令，不是寄存器（对照 [RISC-V IOMMU 寄存器](https://docs.riscv.org/reference/iommu/v20260222/iommu_registers.html) 与 [内存队列](https://docs.riscv.org/reference/iommu/v20260222/iommu_in_memory_queues.html)）。

| 组 | 寄存器 | 偏移 | 位宽 | 本章用途 |
|---|---|---:|---:|---|
| 能力 | `CAP` | `0x0000` | 64 | 读取 Sv39 与物理地址宽度能力 |
| 目录 | `DDTP` | `0x0010` | 64 | DDT 根、模式及 BUSY 状态 |
| CQ | `CQB` | `0x0018` | 64 | 命令队列 RAM 基址与容量 |
| CQ | `CQH` | `0x0020` | 32 | IOMMU 消费 head |
| CQ | `CQT` | `0x0024` | 32 | 内核发布 tail |
| CQ | `CQCSR` | `0x0048` | 32 | 启用、运行与错误状态 |
| FQ | `FQB` | `0x0028` | 64 | 故障队列 RAM 基址与容量 |
| FQ | `FQH` | `0x0030` | 32 | 内核消费 head |
| FQ | `FQT` | `0x0034` | 32 | IOMMU 发布 tail |
| FQ | `FQCSR` | `0x004c` | 32 | 启用、运行、溢出与内存错误 |

根与 L1 非叶项只设 `V`，L0 叶项按方向设置 `R/W/U/A/D`；每卡可复用相同数值 IOVA，但 RID 选出的根和物理页不同。修改 DC 或 PTE 后，release 只保证写入顺序，还需 CQ 的目录/翻译失效与 `IOFENCE.C` 确认。

## U04 可运行实现

### 映射 IOMMU 寄存器页

在 `examples/tutorial/development/kernel/mmio.c` 保留已有的 `tu_map_window(PCIE_ECAM_BASE, PCIE_ECAM_MAP_SIZE)`；在其后、`return 0` 前加入 IOMMU 页分支，并在文件顶端 `tu_contract.h` 后加入共享 ABI include。

```c
#include "../../../../shared/riscv_iommu_abi.h"
```

```c
#if TU_IOMMU
    if (tu_map_window(RV_IOMMU_BASE, RV_IOMMU_PAGE_SIZE) != 0)
        return -1;
#endif
```

映射失败时 `tu_mmio_map` 返回错误，启动不会继续配置未映射的寄存器。

### 设备端 DMA 地址检查

在 `examples/tutorial/development/device/tu_device.c` 现有 `shared/gpgpu_abi.h` include 后加入 ABI 头；`tu_dma_command` 的其余校验及 `pci_dma_read/write` 分支保持原样。

```c
#include "../../../shared/riscv_iommu_abi.h"
```

在函数 `if` 条件中，`!bytes || bytes > TU_DMA_PAGE ||` 之后、跨页检查之前，原 RAM 地址窗口条件只有以下两行：

```c
        guest < TU_GUEST_RAM_BASE || guest >= TU_GUEST_RAM_END ||
        bytes > TU_GUEST_RAM_END - guest ||
```

仅用下列条件分支替换这两行，其他函数正文不变：

```c
#if TU_IOMMU
        guest < RV_IOMMU_IOVA_BASE ||
        guest >= RV_IOMMU_IOVA_BASE + RV_IOMMU_IOVA_SIZE ||
        bytes > RV_IOMMU_IOVA_BASE + RV_IOMMU_IOVA_SIZE - guest ||
#else
        guest < TU_GUEST_RAM_BASE || guest >= TU_GUEST_RAM_END ||
        bytes > TU_GUEST_RAM_END - guest ||
#endif
```

该窗口检查先排除明显无效的 IOVA；真正的逐页读写权限由 IOMMU 的 DC/PTE 决定。单页、BAR2 避开 ring、PCI bus master 和成功后才写 VRAM 的原逻辑不变；失败仍由 `tu_ring_tick` 调用 `tu_fault` 停止 ring，不把映射当作成功完成回收。

### IOMMU 驱动文件

把接下来的 C 块依次拼入 `examples/tutorial/development/kernel/iommu.c`，替换该占位文件的全部内容。先定义每卡翻译域、占用位图和映射租约，再定义 fail-stop 与物理页助手。`ddt`、`cq`、`fq` 是与 IOMMU 共享的页；`occupied` 和 `maps` 只由 RVOS 管理。

```c
#include "iommu.h"
#include "tu_contract.h"
#include "../../../../shared/riscv_iommu_abi.h"
#include <rvos/mmio.h>

#define TU_CQ_ENTRIES 256U
#define TU_FQ_ENTRIES 128U
#define TU_IOVA_PAGES (RV_IOMMU_IOVA_SIZE / RV_IOMMU_PAGE_SIZE)
#define TU_MAP_SLOTS 128U
#define TU_IOMMU_SPINS 1000000U

typedef struct {
    u64 root_pa;
    u64 l1_pa;
    u64 l0_pa[512];
    u64 occupied[TU_IOVA_PAGES / 64];
    TuIommuMap maps[TU_MAP_SLOTS];
    u16 rid;
    bool attached;
    bool quarantined;
} TuIommuDomain;

static TuIommuDomain domains[TU_CARD_COUNT];
static RvIommuDeviceContext *ddt;
static RvIommuCommand *cq;
static RvIommuFault *fq;
static u32 cq_tail;
static u32 fq_head;
static u32 fault_total;
static TuIommuFault last_fault;
static bool ready;

__attribute__((noreturn)) void tu_iommu_failstop(const char *reason)
{
    __asm__ volatile("csrci sstatus, 2" ::: "memory");
    tu_puts("TU IOMMU FAILSTOP ");
    tu_puts(reason);
    tu_puts("\n");
    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}

static u64 page_alloc(void)
{
    PhysPageNum page = kalloc();
    return page.value << 12;
}

static u64 reg64(u32 offset)
{
    return *(volatile u64 *)(RV_IOMMU_BASE + offset);
}
```

`TU_IOVA_PAGES` 表示窗口容量，不会在启动时分配同量 RAM。每卡的 `l0_pa` 最多记录 512 个按需分配的末级页表，每个覆盖 2 MiB IOVA。`quarantined` 只标记同步已不可信，后面会立即 fail-stop，不能让错误域继续运行。分配器返回的物理页在当前内核布局中可由 CPU 直接初始化，也可被 IOMMU 读取。

```c
static int queue(u64 word0, u64 word1)
{
    u32 next = (cq_tail + 1U) & (TU_CQ_ENTRIES - 1U);

    if (next == mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQH) ||
        (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR) & RV_IOMMU_CQ_ERROR))
        return -1;
    cq[cq_tail].word0 = word0;
    cq[cq_tail].word1 = word1;
    mmio_release();
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_CQT, next);
    cq_tail = next;
    for (u32 spin = 0; spin < TU_IOMMU_SPINS; spin++) {
        if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR) & RV_IOMMU_CQ_ERROR)
            return -1;
        if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQH) == next) {
            mmio_acquire();
            return 0;
        }
    }
    return -1;
}

static int invalidate(u32 card, bool ddt_changed)
{
    TuIommuDomain *domain = &domains[card];

    if (ddt_changed && queue(RV_IOMMU_CMD_IODIR_DDT | RV_IOMMU_CMD_DV |
                             ((u64)domain->rid << 40), 0))
        return -1;
    if (queue(RV_IOMMU_CMD_IOTINVAL_VMA | RV_IOMMU_CMD_PSCV |
              ((u64)(card + 1U) << 12), 0))
        return -1;
    return queue(RV_IOMMU_CMD_IOFENCE_C, 0);
}

static bool used(const TuIommuDomain *domain, u32 page)
{
    return (domain->occupied[page / 64U] >> (page % 64U)) & 1ULL;
}

static void set_used(TuIommuDomain *domain, u32 page, bool present)
{
    u64 mask = 1ULL << (page % 64U);
    if (present)
        domain->occupied[page / 64U] |= mask;
    else
        domain->occupied[page / 64U] &= ~mask;
}
```

`queue` 留空一个槽以区分满与空，遇 CQ 错误或超时就返回失败。调用者已修改页表时不能把这种失败当成普通可恢复错误，因为设备可能仍持有旧翻译。位图仅约束软件再分配；真正的设备权限来自叶 PTE 和后续的失效完成。当前固定测试在单核路径中串行 map/unmap，没有宣称并发安全。

`tu_iommu_setup` 函数超过 60 行；为完整呈现初始化与失败退出路径，下面保留完整函数。队列 `LOG2SZ` 对应 `2 << LOG2SZ` 项，所以 7 和 6 分别表示 256 项 CQ 与 128 项 FQ；只有确认 `CQON/FQON` 和 DDTP 模式，才可以发布各卡上下文。

```c
int tu_iommu_setup(void)
{
    u64 ddt_pa, cq_pa, fq_pa, cap = reg64(RV_IOMMU_REG_CAP);

    if (ready || !(cap & RV_IOMMU_CAP_SV39) ||
        (cap & (1ULL << 23)) || ((cap >> 32) & 63U) < 34U ||
        !tu_device_count || tu_device_count > TU_CARD_COUNT)
        return -1;
    ddt_pa = page_alloc();
    cq_pa = page_alloc();
    fq_pa = page_alloc();
    if (!ddt_pa || !cq_pa || !fq_pa)
        return -1;
    ddt = (RvIommuDeviceContext *)ddt_pa;
    cq = (RvIommuCommand *)cq_pa;
    fq = (RvIommuFault *)fq_pa;
    mmio_write64(RV_IOMMU_BASE + RV_IOMMU_REG_CQB, (cq_pa >> 2) | 7U);
    mmio_write64(RV_IOMMU_BASE + RV_IOMMU_REG_FQB, (fq_pa >> 2) | 6U);
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR, RV_IOMMU_CQEN);
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR, RV_IOMMU_FQEN);
    for (u32 spin = 0; spin < TU_IOMMU_SPINS; spin++) {
        if ((mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR) &
             RV_IOMMU_CQON) &&
            (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
             RV_IOMMU_FQON))
            break;
        if (spin == TU_IOMMU_SPINS - 1U)
            return -1;
    }
    mmio_write64(RV_IOMMU_BASE + RV_IOMMU_REG_DDTP,
                 (ddt_pa >> 2) | RV_IOMMU_DDTP_1LVL);
    for (u32 spin = 0; spin < TU_IOMMU_SPINS; spin++) {
        u64 value = reg64(RV_IOMMU_REG_DDTP);
        if (!(value & (1ULL << 4))) {
            if ((value & 15U) != RV_IOMMU_DDTP_1LVL)
                return -1;
            break;
        }
        if (spin == TU_IOMMU_SPINS - 1U)
            return -1;
    }
    for (u32 card = 0; card < tu_device_count; card++) {
        TuIommuDomain *domain = &domains[card];
        const TuPciDevice *device = &tu_devices[card];

        if (device->bus || device->func || device->dev >= 16U)
            return -1;
        domain->root_pa = page_alloc();
        domain->l1_pa = page_alloc();
        if (!domain->root_pa || !domain->l1_pa)
            return -1;
        ((u64 *)domain->root_pa)[RV_IOMMU_IOVA_BASE >> 30] =
            (domain->l1_pa >> 2) | RV_IOMMU_PTE_V;
        domain->rid = ((u16)device->dev << 3) | device->func;
        ddt[domain->rid].iohgatp = 0;
        ddt[domain->rid].ta = (u64)(card + 1U) << 12;
        ddt[domain->rid].fsc = RV_IOMMU_FSC_SV39 |
                                (domain->root_pa >> 12);
        mmio_release();
        ddt[domain->rid].tc = RV_IOMMU_DC_VALID;
        mmio_release();
        if (invalidate(card, true)) {
            domain->quarantined = true;
            tu_iommu_failstop("directory fence");
        }
        domain->attached = true;
    }
    ready = true;
    return 0;
}
```

`tu_iommu_map` 函数超过 60 行；为完整呈现映射检查与发布顺序，下面保留完整函数。它保留物理地址的页内偏移，先查 RAM 边界，再找空租约与连续 IOVA 页；容量不足时不交出 IOVA。

```c
int tu_iommu_map(u32 card, u64 physical, u32 bytes, bool device_writes,
                 TuIommuMap **handle, u64 *iova)
{
    TuIommuDomain *domain;
    TuIommuMap *record = 0;
    u64 base = physical & ~(u64)(RV_IOMMU_PAGE_SIZE - 1U);
    u64 offset = physical - base;
    u64 page_count = (offset + bytes + RV_IOMMU_PAGE_SIZE - 1U) /
                     RV_IOMMU_PAGE_SIZE;
    u32 first = TU_IOVA_PAGES;

    if (!ready || card >= tu_device_count || !handle || !iova || !bytes ||
        physical < KERNBASE || physical >= PHYSTOP ||
        bytes > PHYSTOP - physical || !page_count ||
        page_count > TU_IOVA_PAGES)
        return -1;
    domain = &domains[card];
    if (!domain->attached || domain->quarantined)
        return -1;
    for (u32 slot = 0; slot < TU_MAP_SLOTS; slot++) {
        if (!domain->maps[slot].live) {
            record = &domain->maps[slot];
            break;
        }
    }
    for (u32 start = 0; record && start <= TU_IOVA_PAGES - page_count;) {
        u32 at = 0;
        while (at < page_count && !used(domain, start + at))
            at++;
        if (at == page_count) {
            first = start;
            break;
        }
        start += at + 1U;
    }
    if (first == TU_IOVA_PAGES)
        return -1;
    for (u32 page = first; page < first + page_count; page++) {
        u32 table = page / 512U;
        if (!domain->l0_pa[table]) {
            domain->l0_pa[table] = page_alloc();
            if (!domain->l0_pa[table])
                return -1;
            ((u64 *)domain->l1_pa)[table] =
                (domain->l0_pa[table] >> 2) | RV_IOMMU_PTE_V;
        }
    }
    for (u32 page = first; page < first + page_count; page++) {
        u32 table = page / 512U;
        u32 entry = page % 512U;
        u64 pa = base + ((u64)(page - first) << 12);
        u64 perm = RV_IOMMU_PTE_V | RV_IOMMU_PTE_R | RV_IOMMU_PTE_U |
                   RV_IOMMU_PTE_A | RV_IOMMU_PTE_D;
        if (device_writes)
            perm |= RV_IOMMU_PTE_W;
        ((u64 *)domain->l0_pa[table])[entry] = (pa >> 2) | perm;
        set_used(domain, page, true);
    }
    mmio_release();
    if (invalidate(card, false)) {
        domain->quarantined = true;
        tu_iommu_failstop("map publication fence");
    }
    *record = (TuIommuMap){.physical = physical,
                           .iova = RV_IOMMU_IOVA_BASE +
                                   ((u64)first << 12) + offset,
                           .card = card, .first_page = first,
                           .pages = (u32)page_count,
                           .device_writes = device_writes,
                           .live = true};
    *handle = record;
    *iova = record->iova;
    return 0;
}
```

L1 非叶项只设 `V`，L0 叶项才携带 `R/U/A/D`，设备写 RAM 的方向额外设 `W`。本项目的普通非 PASID DMA 在 first-stage 翻译时需要 `U`；`pa >> 2` 把物理页号编码到 PTE 的正确位。release、翻译失效和 IOFENCE 成功后才交出 IOVA。若已改 PTE 而队列同步失败，fail-stop 保留占用和 backing，不会把未证明安全的租约当作已回收。

```c
int tu_iommu_unmap(TuIommuMap *record)
{
    TuIommuDomain *domain;

    if (!record || !record->live || record->card >= tu_device_count)
        return -1;
    domain = &domains[record->card];
    if (domain->quarantined)
        return -1;
    for (u32 page = record->first_page;
         page < record->first_page + record->pages; page++)
        ((u64 *)domain->l0_pa[page / 512U])[page % 512U] = 0;
    mmio_release();
    if (invalidate(record->card, false)) {
        domain->quarantined = true;
        tu_iommu_failstop("unmap invalidation fence");
    }
    for (u32 page = record->first_page;
         page < record->first_page + record->pages; page++)
        set_used(domain, page, false);
    record->live = false;
    return 0;
}
```

`mmio_release` 让清零的叶项先于失效命令对设备可见。`IOTINVAL.VMA` 清翻译缓存，`IOFENCE.C` 确认之前的失效完成，此后 IOVA 才可重新借出。当前 fence 未要求 PR/PW，因而仍依赖 ring 在调用前证明设备不再访问。若队列失效失败，fail-stop 不返回，软件记录和 backing 都保留。

```c
u32 tu_iommu_faults(void)
{
    u32 tail;

    if (!ready)
        return 0;
    if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
        RV_IOMMU_FQ_ERROR)
        tu_iommu_failstop("fault queue overflow");
    tail = mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQT);
    mmio_acquire();
    while (fq_head != tail) {
        const RvIommuFault *fault = &fq[fq_head];
        last_fault = (TuIommuFault){.rid = (fault->header >> 40) & 0xffffffU,
                                    .access = (fault->header >> 34) & 0x3fU,
                                    .cause = fault->header & 0xfffU,
                                    .iova = fault->iova};
        tu_puts("TU IOMMU FAULT rid=");
        tu_print_hex(last_fault.rid);
        tu_puts(" iova=");
        tu_print_hex(last_fault.iova);
        tu_puts(" access=");
        tu_print_hex(last_fault.access);
        tu_puts(" cause=");
        tu_print_hex(last_fault.cause);
        tu_puts("\n");
        fault_total++;
        fq_head = (fq_head + 1U) & (TU_FQ_ENTRIES - 1U);
    }
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_FQH, fq_head);
    if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
        RV_IOMMU_FQ_ERROR)
        tu_iommu_failstop("fault queue overflow after drain");
    return fault_total;
}

u32 tu_iommu_live(u32 card)
{
    u32 count = 0;

    if (card >= tu_device_count)
        return 0;
    for (u32 slot = 0; slot < TU_MAP_SLOTS; slot++)
        count += domains[card].maps[slot].live;
    return count;
}

TuIommuFault tu_iommu_last_fault(void)
{
    return last_fault;
}
```

### 让 U03 ring 持有租约

`examples/tutorial/development/kernel/ring.c` 的现有 `tu_reg` 和 `tu_read64` 保留。在文件顶端 `#include "tu_contract.h"` 后加入下面的条件 include；这使独立 U03 构建仍能使用原来的物理 DMA。`kernel/iommu.h` 已提供句柄结构与 map/unmap 声明，无须在 ring 中复制定义。

```c
#if TU_IOMMU
#include "iommu.h"
#endif
```

租约不能放进短命的 `TuRing` 局部对象，也不能只按会回绕的 ring 槽索引。下面的本卡台账放在 `tu_read64` 后、`tu_config_command` 前；U04 一条命令只有一个直接 DMA 句柄，所以无需后续 IB 的批量数组。`card_index` 用实际枚举卡指针找域，`drop` 只有在完成或已确认静止后调用。

```c
#if TU_IOMMU
typedef struct {
    TuIommuMap *map;
    u64 seqno;
    u32 generation;
    bool active;
} TuIommuOp;

static TuIommuOp tu_iommu_ops[TU_CARD_COUNT][TU_RING_ENTRIES];

static u32 tu_card_index(const TuRing *ring)
{
    for (u32 card = 0; card < tu_device_count; card++)
        if (ring->card == &tu_devices[card])
            return card;
    return TU_CARD_COUNT;
}

static void tu_iommu_op_drop(TuIommuOp *op)
{
    if (tu_iommu_unmap(op->map))
        tu_iommu_failstop("operation unmap");
    *op = (TuIommuOp){0};
}

static TuIommuOp *tu_iommu_op_reserve(u32 card)
{
    for (u32 i = 0; i < TU_RING_ENTRIES; i++)
        if (!tu_iommu_ops[card][i].active)
            return &tu_iommu_ops[card][i];
    return 0;
}

```

```c
static void tu_ring_reap_iommu(TuRing *ring, bool after_reset)
{
    u32 card = tu_card_index(ring);
    u32 current = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    u64 completed = 0;

    if (card == TU_CARD_COUNT)
        tu_iommu_failstop("unknown card");
    if (!after_reset)
        completed = tu_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                             GPGPU_REG_COMPLETED_SEQ_HI);
    for (u32 i = 0; i < TU_RING_ENTRIES; i++) {
        TuIommuOp *op = &tu_iommu_ops[card][i];
        if (!op->active || !op->seqno)
            continue;
        if ((after_reset && op->generation != current) ||
            (!after_reset && op->generation == current &&
             completed >= op->seqno)) {
            mmio_acquire();
            tu_iommu_op_drop(op);
        }
    }
}

static bool tu_iommu_op_pending(const TuRing *ring)
{
    u32 card = tu_card_index(ring);
    if (card == TU_CARD_COUNT)
        return false;
    for (u32 i = 0; i < TU_RING_ENTRIES; i++)
        if (tu_iommu_ops[card][i].active &&
            tu_iommu_ops[card][i].seqno)
            return true;
    return false;
}
```

```c

static bool tu_ring_fault_quiet_iommu(TuRing *ring, u32 generation)
{
    u32 status;
    u32 card = tu_card_index(ring);

    if (card == TU_CARD_COUNT || ring->generation != generation ||
        *tu_reg(ring, GPGPU_REG_RESET_GENERATION) != generation)
        return false;
    status = *tu_reg(ring, GPGPU_REG_GLOBAL_STATUS);
    if ((status & (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY)) !=
        GPGPU_STATUS_ERROR ||
        !*tu_reg(ring, GPGPU_REG_ERROR_STATUS))
        return false;
    mmio_acquire();
    if (ring->generation != *tu_reg(ring, GPGPU_REG_RESET_GENERATION) ||
        (*tu_reg(ring, GPGPU_REG_GLOBAL_STATUS) &
         (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY)) != GPGPU_STATUS_ERROR ||
        !*tu_reg(ring, GPGPU_REG_ERROR_STATUS))
        return false;
    for (u32 i = 0; i < TU_RING_ENTRIES; i++) {
        TuIommuOp *op = &tu_iommu_ops[card][i];
        if (op->active && op->seqno && op->generation == generation)
            tu_iommu_op_drop(op);
    }
    return true;
}
```

`GLOBAL_STATUS` 同时含 ERROR 且不含 BUSY、`ERROR_STATUS` 非零时，设备报告命令已故障并停止执行；该状态在 acquire 前后各检查一次，且代号不能改变。确认静止后才撤销本卡本代已发布的租约，故障寄存器本身保留供调用方诊断。若状态不稳定则返回 false，让 wait 继续观察。不能仅看 fault seq 或 ring HEAD 就释放 backing。

```c

static int tu_iommu_prepare(TuRing *ring, GPGPUCommand *command,
                            TuIommuOp **prepared)
{
    u32 card = tu_card_index(ring);
    TuIommuOp *op;
    u64 iova;

    if (card == TU_CARD_COUNT)
        return -1;
    op = tu_iommu_op_reserve(card);
    if (!op || tu_iommu_map(card, command->kernel_addr,
                            command->grid_dim[0],
                            !!(command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM),
                            &op->map, &iova))
        return -1;
    op->active = true;
    command->kernel_addr = iova;
    *prepared = op;
    return 0;
}
#endif
```

用下块完整替换 U03 的 `tu_ring_reset`，其余 `tu_ring_init` 保留。reset 先写设备控制并确认 generation 恰好加一；只有这一步成功，才允许退休旧代租约。若设备没有确认且仍有已接受操作，函数 fail-stop，防止调用方在普通错误返回后释放 backing。

```c
int tu_ring_reset(TuRing *ring)
{
    u32 previous;
    if (!ring || !ring->card)
        return -1;
    previous = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    *tu_reg(ring, GPGPU_REG_GLOBAL_CTRL) = GPGPU_CTRL_RESET;
    mmio_mb();
    ring->generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    if (ring->generation != previous + 1U) {
#if TU_IOMMU
        if (tu_iommu_op_pending(ring))
            tu_iommu_failstop("reset acknowledgment");
#endif
        return -1;
    }
    mmio_acquire();
#if TU_IOMMU
    tu_ring_reap_iommu(ring, true);
#endif
    ring->tail = 0;
    ring->next_seq = ((u64)ring->generation << 32) | 1U;
    return 0;
}
```

用下块完整替换 U03 的 `tu_ring_submit`。参数和 BAR2 冲突检查保持原逻辑，新增操作只发生在空间和设备状态检查之后、写 ring 槽之前。这里 U04 仍只接受直接 DMA；后续调度、IB 或多引擎命令不属于这个函数的阶段边界。

```c
int tu_ring_submit(TuRing *ring, const GPGPUCommand *request, u64 *seqno)
{
    GPGPUCommand command;
    u32 head;
#if TU_IOMMU
    TuIommuOp *prepared = 0;
#endif

    if (!ring || !ring->card || !request || !seqno ||
        request->version != GPGPU_CMD_VERSION)
        return -1;
    if (request->opcode != GPGPU_CMD_DMA ||
        (request->flags & ~GPGPU_CMD_FLAG_DMA_FROM_VRAM) ||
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
    if (*tu_reg(ring, GPGPU_REG_RESET_GENERATION) != ring->generation ||
        *tu_reg(ring, GPGPU_REG_ERROR_STATUS))
        return -1;
    head = *tu_reg(ring, GPGPU_REG_RING_HEAD);
    if ((u32)(ring->tail - head) >= ring->entries ||
        ring->next_seq == ~(u64)0)
        return -1;
    command = *request;
#if TU_IOMMU
    tu_ring_reap_iommu(ring, false);
    if (tu_iommu_prepare(ring, &command, &prepared))
        return -1;
#endif
    command.seqno = ring->next_seq++;
#if TU_IOMMU
    prepared->seqno = command.seqno;
    prepared->generation = ring->generation;
#endif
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
```

用下块完整替换 `tu_ring_wait`。等待时只在同代、无设备错误、无 fault seq 的完成水位达到目标后返回成功。故障分支会先确认设备静止并撤销租约；代号变化按 reset 后的旧代处理。若超时而仍有已接受操作，普通错误返回不足以保证 backing 不被释放，因此 fail-stop。

```c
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

        if (generation != ring->generation) {
#if TU_IOMMU
            mmio_acquire();
            tu_ring_reap_iommu(ring, true);
#endif
            return -1;
        }
        if (error || fault) {
#if TU_IOMMU
            if (!tu_ring_fault_quiet_iommu(ring, generation))
                continue;
#endif
            return -1;
        }
        if (completed >= seqno) {
            mmio_acquire();
#if TU_IOMMU
            tu_ring_reap_iommu(ring, false);
#endif
            return 0;
        }
    }
#if TU_IOMMU
    if (tu_iommu_op_pending(ring))
        tu_iommu_failstop("wait timeout owns DMA");
#endif
    return -1;
}
```

## 编译与测试

U04 用真实 PCI DMA 检查 IOMMU 是否接在请求路径上：映射必须给出非恒等 IOVA，而不是把 guest PA 直接放进 wire 描述符。固定测试先检查句柄的原物理地址与 live 计数，再让每张卡用同一 staging 页做 H2D、清零 CPU 页、D2H，并逐字节比对 256 字节。单卡与六卡均按实际枚举数量遍历，六卡的不同字节模式还能检出域或 backing 混用。

| 输入或状态 | 固定判据 |
|---|---|
| 单卡 RID 8；六卡 RID 8、16、24、32、40、48 | 每卡 DC 与根页表按真实 BDF 区分 |
| IOVA 从 `0x100000000` 窗口分配 | IOVA 与 backing PA 不相等，句柄仍保留 PA |
| H2D 只读叶；D2H 加写权限 | 每卡 256 字节完整读回，方向权限匹配 |
| 正常完成后的映射 | 各卡 `tu_iommu_live(card)==0`，FQ 没有意外故障 |
| 失败清理 | 已初始化环逐卡 reset，映射失效确认后才释放 backing |

在服务器工作区可用以下开发版命令构建并检查一张、六张卡；它们是本章验收入口，不替代实际运行记录。

```sh
python3 examples/tutorial/build.py --unit 04 --profile development
python3 examples/tutorial/run.py --unit 04 --profile development --devices 1
python3 examples/tutorial/run.py --unit 04 --profile development --devices 6
```

预期累计输出依次包含 `TU STAGE PASS stage=03`、`TU S04 CHECK nonidentity Sv39 H2D D2H cards=N` 与 `TU STAGE PASS stage=04`。固定测试失败时先确认 DMA 完成或逐卡 reset 静止，再撤销显式与 ring 映射并完成 IOMMU 失效；任一确认失败都保留 staging backing。

## 参考资料

- [QEMU RISC-V IOMMU 系统设备说明](https://www.qemu.org/docs/master/specs/riscv-iommu.html)
- [RISC-V IOMMU 1.0 正式规范](https://docs.riscv.org/reference/iommu/v20240911/_attachments/riscv-iommu.pdf)
- [RISC-V IOMMU 设备上下文与翻译流程](https://docs.riscv.org/reference/iommu/v20260222/iommu_data_structures.html)
- [RISC-V IOMMU 内存队列](https://docs.riscv.org/reference/iommu/v20260222/iommu_in_memory_queues.html)
- [Linux 动态 DMA 映射说明](https://docs.kernel.org/core-api/dma-api-howto.html)

## 可重放的完整源码增量

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u04/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=04 path=device/tu_device.c source=examples/tutorial/chapter_sources/u04/device/tu_device.c mode=replace -->

- {download}`kernel/iommu.c <../../examples/tutorial/chapter_sources/u04/kernel/iommu.c>`（新增）。
<!-- tu-source-file unit=04 path=kernel/iommu.c source=examples/tutorial/chapter_sources/u04/kernel/iommu.c mode=create -->

- {download}`kernel/iommu.h <../../examples/tutorial/chapter_sources/u04/kernel/iommu.h>`（新增）。
<!-- tu-source-file unit=04 path=kernel/iommu.h source=examples/tutorial/chapter_sources/u04/kernel/iommu.h mode=create -->

- {download}`kernel/mmio.c <../../examples/tutorial/chapter_sources/u04/kernel/mmio.c>`（替换）。
<!-- tu-source-file unit=04 path=kernel/mmio.c source=examples/tutorial/chapter_sources/u04/kernel/mmio.c mode=replace -->

- {download}`kernel/ring.c <../../examples/tutorial/chapter_sources/u04/kernel/ring.c>`（替换）。
<!-- tu-source-file unit=04 path=kernel/ring.c source=examples/tutorial/chapter_sources/u04/kernel/ring.c mode=replace -->
