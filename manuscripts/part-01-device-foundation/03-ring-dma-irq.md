# 第03章：命令环、DMA、Fence与IRQ实现

## 本单元要完成什么

本章把 U02 的 CPU 读写设备窗口扩展为设备主动 DMA 搬运。`mmio.c` 补充 ECAM 映射，使内核能开启 BME；`ring.c` 负责复位、配置命令环、写入描述符和敲门铃，并检查完成序号与错误。`tu_device.c` 实现 QEMU 侧取命令、双向 DMA、更新 Fence 和触发 INTx，执行内核提交的请求。

`irq.c` 配置 PLIC，遍历共享 IRQ 的同线设备，先 ACK 再 complete；`tu_irq_entry.S` 保存寄存器、调用 ISR 并恢复现场，避免中断破坏原程序。最终验证单卡/六卡复制、环槽复用、共享中断和故障复位。

## 补充ECAM映射

ECAM 是 PCIe 标准的配置空间访问机制：CPU 读写平台指定的物理窗口，PCIe 主桥按总线、设备、功能号把访问送到相应设备。RVOS 平台将窗口起点设为 `0x30000000`；每个功能占 4 KiB、每台设备最多 8 个功能、每条总线最多 32 台设备，因此每台设备占 32 KiB，每条总线占 1 MiB，本章只映射 bus 0。ECAM 用于枚举和配置设备，BAR0 控制寄存器与 BAR2 显存的数据访问则走已分配的 BAR 地址，不经过 ECAM。本章在 Sv39 模式下运行，因此 BAR 地址分配完成并启用 PCI Memory Space 后，还要映射对应窗口，CPU 才能通过页表访问 BAR0 和 BAR2。

1. 通过 ECAM 读取配置空间，枚举设备并为 BAR 分配地址。
2. 通过 BAR0 读取 `DEV_ID`，确认这是目标 GPGPU。
3. 通过 BAR0 读取 `DEV_VERSION`，确认设备接口版本与当前 `TU_STAGE` 阶段匹配。
4. 合并 BAR0 的 `VRAM_SIZE_LO` 和 `VRAM_SIZE_HI`，得到显存容量。
5. 通过 BAR2 访问显存数据。

U02 的 `examples/tutorial/development/kernel/mmio.c` 已映射每卡 BAR0、BAR2 前 16 MiB 和 BAR4。U03 只需在 `tu_mmio_map()` 的设备循环结束后、最后的 `return 0` 前插入下面两行；其余 U02 代码保持不变。

```c
    if (tu_map_window(PCIE_ECAM_BASE, PCIE_ECAM_MAP_SIZE) != 0)
        return -1;
```

该调用把板级 1 MiB ECAM 配置窗口加入监督态 Sv39 页表。内核随后可按 BDF 读取并修改 PCI Command，把设备的 BME 打开后再读回确认。映射失败时返回 `-1`，不得继续初始化命令环。

## 内核命令环

将下面四个 `part` 按顺序拼接，完整写入 `examples/tutorial/development/kernel/ring.c`。该文件负责复位、配置、提交和等待，不由 ISR 代替设备执行复制。

<!-- tu-source unit=03 path=kernel/ring.c mode=replace part=1/4 -->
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

`tu_reg` 将共享寄存器偏移定位到本卡 BAR0，`tu_read64` 用高、低、高三次读避免拼出撕裂的 64 位序号。`tu_config_command` 按 BDF 计算 ECAM 地址，供下一段读写 PCI Command。`tu_ring_reset` 要求设备代际确实加一，再清本地 TAIL 并把新代际写入后续 seqno 的高 32 位；失败时旧槽不能复用。

<!-- tu-source unit=03 path=kernel/ring.c mode=replace part=2/4 -->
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
                                          GPGPU_IRQ_ERROR;
    mmio_mb();
    return *tu_reg(ring, GPGPU_REG_RING_SIZE) == entries ? 0 : -1;
}
```
<!-- /tu-source -->

`tu_ring_init` 检查槽数为有效的二的幂、基址按 64 字节对齐，且整个环位于 CPU 已映射的 BAR2 范围内。它先确认 reset，再开启 PCI MEM 与 BME 并读回 BME，随后写环基址、大小、控制和 IRQ 使能。最后用屏障及 `RING_SIZE` 读回确认配置；BME 未生效或读回不符都返回错误。

<!-- tu-source unit=03 path=kernel/ring.c mode=replace part=3/4 -->
```c
int tu_ring_submit(TuRing *ring, const GPGPUCommand *request, u64 *seqno)
{
    GPGPUCommand command;
    u32 head;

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
```
<!-- /tu-source -->

固定测试分配的 `DmaBuffer` 中，`cpu_addr` 供 CPU 填写或读取数据，`phys_addr` 才写入描述符的 `kernel_addr`；`kernel_args` 是 BAR2 相对偏移，`grid_dim[0]` 是字节数。设置 `DMA_FROM_VRAM` 表示 D2H，否则为 H2D，未用字段应为零。`tu_ring_submit` 还拒绝跨单页、越出客体 RAM 或 BAR2、踩到环槽的请求，并用 `TAIL-HEAD<entries` 判断是否有空槽；HEAD 释放槽位并不证明 DMA 成功。

<!-- tu-source unit=03 path=kernel/ring.c mode=replace part=4/4 -->
```c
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
    return -1;
}
```
<!-- /tu-source -->

顺序保证：命令数据写完 → release 屏障 → 写 TAIL/CTRL → MMIO 屏障 → 敲 BAR4 门铃；设备接到通知时可读取完整命令。轮询先检查代际、错误和故障，同代无错误且 `completed >= seqno` 才成功。确认完成后，acquire 屏障保证 CPU 后续读取 D2H 数据不会越过完成检查。

D2H 流程：

```text
CPU 侧：复制命令、填写 seqno、写 BAR2 环槽 → release → 写 TAIL/CTRL → MMIO 屏障 → BAR4 门铃
GPU 侧：收到门铃、读 TAIL → DMA 将结果写入客体 RAM 缓冲区 → 更新 COMPLETED_SEQ
CPU 侧：检查代际/错误/完成序号 → acquire → 读取 D2H 缓冲区
```

## 中断处理

### PLIC 结构

PLIC 汇集外设的 IRQ 源，每个源的 priority 和 pending 是所有 context 共享的全局状态。IRQ 0 保留，claim 读到 0 表示当前 context 没有可领取的中断。context 由平台按 hart（硬件线程）和特权级组合配置，各自维护 enable、threshold 和 claim/complete，下面仅示意一种布局。

```text
PLIC
├─ 全局中断源状态（所有 context 共享）
│  ├─ IRQ 1：priority、pending
│  ├─ IRQ 2：priority、pending
│  ├─ …
│  └─ IRQ 15
│     ├─ priority：该源的优先级
│     └─ pending：该源是否待处理
└─ context（平台配置的 hart 与特权级组合，各自独立）
   ├─ Hart 0 / M
   │  ├─ enable 位图、threshold、claim/complete
   │  └─ 中断通知 → CPU mip.MEIP
   ├─ Hart 0 / S ← 本章使用
   │  ├─ enable 位图、threshold、claim/complete
   │  └─ 中断通知 → CPU sip.SEIP
   ├─ Hart 1 / M：enable 位图、threshold、claim/complete
   └─ Hart 1 / S：enable 位图、threshold、claim/complete
```

同一个 IRQ 源可同时被多个 context 使能，满足各自阈值条件时，PLIC 可向多个 hart 发出中断通知。通知并不为某个 hart 预留 IRQ；其中一个 context 先读 claim，会原子地领取该源并清除其全局 pending。其他 hart 随后读取 claim 时，若已无其他可领取的源，就得到 0，领取结果由实际读 claim 的先后决定。

```text
设备触发 INTx → PLIC 对应 IRQ 源 pending=1
↓
PLIC 查看该源 priority
↓
检查各 context：enable 该 IRQ 且 priority > threshold
↓
通知符合条件的 context（U03：Hart 0 S）
↓
CPU 响应 S 态外部中断 → ISR 读 claim 获得 IRQ，同时原子清除 PLIC pending；claim=0 则退出
↓
ISR 处理同线设备 → 写 ACK 清除设备 IRQ 状态
↓
MMIO 屏障 → 向 PLIC complete 写回同一 IRQ
```

claim 领取的是 PLIC 中的 IRQ 源，并清除该源的全局 pending；它不会替设备清除产生中断的状态。ISR 必须检查同线设备并写 ACK 清除设备 IRQ 状态，然后把领取的 IRQ 号写入 PLIC complete，告知网关这次处理已结束。如果电平触发的设备在 complete 后仍保持中断有效，该源可能再次进入 pending 并触发通知。

### context 对应中断目标

本章的 `PLIC_HART0_S_CONTEXT=1` 指向 Hart 0 的 S 态中断目标。每个 context 分别管理以下设置：

- `enable`：选择该目标接收哪些 IRQ 源。
- `threshold`：已使能、待处理且优先级高于阈值的 IRQ 才向该目标发出通知。
- `claim/complete`：读取该目标已使能、待处理中优先级最高的 IRQ，并原子清除该源的全局 pending；处理后把同一 IRQ 号写回表示完成。claim 选择 IRQ 不受该目标的 threshold 限制，threshold 只控制通知。

将下面三个 `part` 依次拼接为 `examples/tutorial/development/kernel/irq.c`。PLIC 向 S 态报告的是 IRQ 源号，不是设备指针；同一源号可能对应多张卡。

<!-- tu-source unit=03 path=kernel/irq.c mode=replace part=1/3 -->
```c
#include "tu_contract.h"
#include <rvos/os.h>
#include <rvos/mmio.h>
#include <rvos/plic.h>

extern PageTable kernel_pagetable;
extern void tu_irq_entry(void);

static const TuPciDevice *tu_irq_cards;
static u32 tu_irq_card_count;
static volatile u64 tu_irq_hits[TU_CARD_COUNT];
static volatile u64 tu_irq_shared_hits;

static u64 tu_plic_context(void)
{
    return PLIC_BASE + PLIC_CONTEXT_BASE +
           (u64)PLIC_HART0_S_CONTEXT * PLIC_CONTEXT_STRIDE;
}

int tu_irq_init(const TuPciDevice *cards, u32 count)
{
    if (!cards || !count || count > TU_CARD_COUNT)
        return -1;
    __asm__ volatile("csrc sstatus, %0" :: "r"(1ULL << 1) : "memory");
    PageTable_map(&kernel_pagetable,
                  virt_addr_from_size_t(PLIC_BASE),
                  phys_addr_from_size_t(PLIC_BASE),
                  PLIC_SIZE, PTE_R | PTE_W);
    __asm__ volatile("sfence.vma" ::: "memory");
    tu_irq_cards = cards;
    tu_irq_card_count = count;
    __asm__ volatile("csrw stvec, %0" :: "r"((u64)tu_irq_entry) : "memory");
    for (u32 i = 0; i < count; ++i) {
        u32 pin = cards[i].int_pin;
        u32 irq;
        u64 enable;
        u32 bits;

        if (pin < 1U || pin > 4U)
            return -1;
        irq = PCIE_IRQ_BASE + ((cards[i].dev + pin - 1U) % 4U);
        mmio_write32(PLIC_BASE + PLIC_PRIORITY_BASE +
                     (u64)irq * 4U, 1U);
```
<!-- /tu-source -->

`tu_irq_init` 先关 S 态中断，再映射 PLIC、刷新地址翻译并安装 `stvec`，避免中断处理程序访问未映射寄存器。它按每卡 PCI slot 和 pin 计算 IRQ，并写该源的 priority。当前板上第 0、4 张卡分别位于 dev1、dev5，pin1，两者都路由到 IRQ15。

<!-- tu-source unit=03 path=kernel/irq.c mode=replace part=2/3 -->
```c
        enable = PLIC_BASE + PLIC_ENABLE_BASE +
                 (u64)PLIC_HART0_S_CONTEXT * PLIC_ENABLE_STRIDE +
                 (irq / 32U) * 4U;
        bits = mmio_read32(enable);
        mmio_write32(enable, bits | (1U << (irq & 31U)));
        tu_irq_hits[i] = 0;
    }
    tu_irq_shared_hits = 0;
    mmio_write32(tu_plic_context(), 0U);
    mmio_mb();
    __asm__ volatile("csrs sie, %0" :: "r"(1ULL << 9) : "memory");
    __asm__ volatile("csrs sstatus, %0" :: "r"(1ULL << 1) : "memory");
    return 0;
}

void tu_irq_trap(u64 cause)
{
    u64 claim = tu_plic_context() + 4U;

    if (cause != ((1ULL << 63) | 9U)) {
        tu_puts("TU IRQ unexpected trap cause=");
        tu_print_hex(cause);
        tu_puts("\n");
        for (;;)
            __asm__ volatile("wfi");
    }
    for (;;) {
        u32 irq = mmio_read32(claim);
        u32 serviced = 0;

        if (!irq)
            break;
        for (u32 i = 0; i < tu_irq_card_count; ++i) {
            const TuPciDevice *card = &tu_irq_cards[i];
            u32 route = PCIE_IRQ_BASE +
                        ((card->dev + card->int_pin - 1U) % 4U);
            volatile u32 *control = (volatile u32 *)card->bar[0].addr;
            u32 pending;

            if (route != irq)
                continue;
```
<!-- /tu-source -->

PLIC enable 使用读改写保留已有来源，阈值和路由准备好后才打开 `sie.SEIE` 与全局 SIE。`tu_irq_trap` 只接受 S 态外部中断，读取 claim 后扫描所有同路由的卡。claim 读取会改变 PLIC 状态，故诊断时不能把它当普通只读状态寄存器。

<!-- tu-source unit=03 path=kernel/irq.c mode=replace part=3/3 -->
```c
            pending = control[GPGPU_REG_IRQ_STATUS / 4U] &
                      control[GPGPU_REG_IRQ_ENABLE / 4U];
            if (!pending)
                continue;
            control[GPGPU_REG_IRQ_ACK / 4U] = pending;
            tu_irq_hits[i]++;
            serviced++;
        }
        if (serviced > 1U)
            tu_irq_shared_hits++;
        mmio_mb();
        mmio_write32(claim, irq);
    }
}

u64 tu_irq_count(u32 ordinal)
{
    return ordinal < tu_irq_card_count ? tu_irq_hits[ordinal] : 0;
}

u64 tu_irq_shared_count(void)
{
    return tu_irq_shared_hits;
}
```
<!-- /tu-source -->

ISR 读 claim 取得 IRQ → 遍历所有路由匹配的卡 → 读 `IRQ_STATUS & IRQ_ENABLE` 确认触发者 → 对每张触发卡写 ACK 清除 pending → 遍历结束后执行 MMIO 屏障 → 向 PLIC complete 写回同一 IRQ → 继续 claim，直到返回 0。

将下面两个 `part` 按顺序拼接为 `examples/tutorial/development/kernel/tu_irq_entry.S`，作为 `stvec` 使用的完整汇编入口。

<!-- tu-source unit=03 path=kernel/tu_irq_entry.S mode=replace part=1/2 -->
```asm
.section .text
.align 2
.global tu_irq_entry
tu_irq_entry:
    addi sp, sp, -256
    sd x1,   0(sp)
    sd x3,   8(sp)
    sd x4,  16(sp)
    sd x5,  24(sp)
    sd x6,  32(sp)
    sd x7,  40(sp)
    sd x8,  48(sp)
    sd x9,  56(sp)
    sd x10, 64(sp)
    sd x11, 72(sp)
    sd x12, 80(sp)
    sd x13, 88(sp)
    sd x14, 96(sp)
    sd x15,104(sp)
    sd x16,112(sp)
    sd x17,120(sp)
    sd x18,128(sp)
    sd x19,136(sp)
    sd x20,144(sp)
    sd x21,152(sp)
    sd x22,160(sp)
    sd x23,168(sp)
    sd x24,176(sp)
    sd x25,184(sp)
    sd x26,192(sp)
    sd x27,200(sp)
    sd x28,208(sp)
    sd x29,216(sp)
    sd x30,224(sp)
    sd x31,232(sp)
    csrr a0, scause
    call tu_irq_trap
```
<!-- /tu-source -->

入口先分配栈帧并保存 x1、x3–x31，然后把 `scause` 交给 C 处理函数。x2 是栈指针，通过固定栈帧增量恢复；x0 恒为零，无须保存。这样 C 函数使用 caller-saved 寄存器时，不会破坏被中断代码的现场。

<!-- tu-source unit=03 path=kernel/tu_irq_entry.S mode=replace part=2/2 -->
```asm
    ld x1,   0(sp)
    ld x3,   8(sp)
    ld x4,  16(sp)
    ld x5,  24(sp)
    ld x6,  32(sp)
    ld x7,  40(sp)
    ld x8,  48(sp)
    ld x9,  56(sp)
    ld x10, 64(sp)
    ld x11, 72(sp)
    ld x12, 80(sp)
    ld x13, 88(sp)
    ld x14, 96(sp)
    ld x15,104(sp)
    ld x16,112(sp)
    ld x17,120(sp)
    ld x18,128(sp)
    ld x19,136(sp)
    ld x20,144(sp)
    ld x21,152(sp)
    ld x22,160(sp)
    ld x23,168(sp)
    ld x24,176(sp)
    ld x25,184(sp)
    ld x26,192(sp)
    ld x27,200(sp)
    ld x28,208(sp)
    ld x29,216(sp)
    ld x30,224(sp)
    ld x31,232(sp)
    addi sp, sp, 256
    sret
```
<!-- /tu-source -->

返回前按原槽恢复通用寄存器，收回栈帧并执行 `sret`。设备 ACK 和 PLIC complete 已由 C 处理函数完成，汇编入口不修改成功 fence。此阶段没有嵌套中断栈帧，也不把 `sepc`、`sstatus` 另压入软件栈。

## 设备命令执行

将下面十一个 `part` 按顺序拼接，完整写入 `examples/tutorial/development/device/tu_device.c`。每张 PCI 设备各有自己的环、DMA 暂存页、错误、代际和 IRQ 状态，不能用文件级全局变量共用这些字段。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=1/11 -->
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
```
<!-- /tu-source -->

`TuDeviceState` 保存本卡的 ring 基址、HEAD/TAIL、完成与故障序号，以及 IRQ 和 reset 状态。`dma_page` 是 QEMU 内部最多 4 KiB 的暂存区，不是 guest 的 CPU 指针。后续命令还必须受当前客体 RAM 范围和 BAR2 容量约束，声明字段本身不会执行 DMA。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=2/11 -->
```c
};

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

`tu_update_intx` 只按本卡 `irq_status & irq_enable` 决定 PCI 电平，屏蔽中断不清除已完成的 fence。`tu_fault` 记录错误和故障序号，标记 ring 停止并设置 ERROR 原因。`tu_ring_configured` 要求环启用、槽数合法、基址对齐且整个槽数组落在 BAR2 内；它不替单条命令验证 DMA 地址。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=3/11 -->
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
```
<!-- /tu-source -->

`tu_dma_command` 在设备侧校验描述符版本、DMA opcode、严格大于上次成功值的 seqno，
并要求 flags 只表示传输方向、未用字段全部为零。它还检查传输长度非零且不超过一页、
客体地址和长度落在 RAM 范围内且不跨页、BAR2 偏移及长度不越过显存，也不与环槽重叠。
内核提交前已有预检，但设备不能信任它：原始 MMIO 请求可以绕过内核，内核有误时也可能提交非法命令。
设备因此重复上述校验并直接检查 PCI Command 的 BME，任一条件不满足即返回 `false`。

H2D 先用 `pci_dma_read` 将客体 RAM 内容读入设备暂存页，只有返回 `MEMTX_OK` 才将暂存页复制到 BAR2 显存，
读取失败不会写入显存。D2H 先将 BAR2 显存内容复制到暂存页，再用 `pci_dma_write` 写入客体 RAM；
写入失败时不能保证客体 RAM 中已写部分回滚。两个方向都只在 PCI DMA 返回 `MEMTX_OK` 时返回成功，
否则返回 `false`，由调用者记录 fault 并停止处理后续环槽。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=4/11 -->
```c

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
    while (card->ring_head != card->ring_tail) {
        GPGPUCommand command;
        uint64_t at = card->ring_base +
                      (card->ring_head & (card->ring_size - 1U)) *
                      GPGPU_CMD_SIZE;

        memcpy(&command, card->vram_ptr + at, sizeof(command));
        card->ring_head++;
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

`tu_ring_tick` 先把槽复制为局部描述符并推进 HEAD，随后才验证和执行，所以 HEAD 可以领先于成功完成数。只有 DMA 成功才设置 DMA_DONE、更新 `last_seq` 和 `completed_seq`，最后刷新 INTx。非法 opcode 或 PCI DMA 失败会记录 fault 并停止，后续槽不得被当作成功完成。

### 命令描述符怎么到 QEMU

```text
RVOS CPU 构造 GPGPUCommand（64 字节描述符）
  → tu_ring_submit：volatile 结构体赋值（不是 DMA）
  → BAR2 命令环槽 → release → TAIL/CTRL → MMIO 屏障 → BAR4 门铃
  → QEMU ring_bh → tu_ring_tick
  → memcpy：环槽到局部 command（不是 DMA）
  → tu_dma_command：按字段验证并搬运数据
```

描述符的 64 字节记录地址、长度、方向和序号，待搬运的数据并不装在描述符里。
RVOS 内核用 volatile 结构体赋值把它写进 BAR2 环槽，QEMU 用 `memcpy` 把环槽内容读入局部 `command`；
这两次命令传递都不是 PCI DMA。release 屏障先发布完整描述符，再写 TAIL/CTRL 并敲 BAR4 门铃；
门铃调度 QEMU 的 `ring_bh`，其回调 `tu_ring_tick` 随后处理该命令。

### DMA 传的是什么

```text
H2D（未设置 DMA_FROM_VRAM）：
  guest RAM[kernel_addr] → pci_dma_read → QEMU dma_page
  QEMU dma_page → memcpy → BAR2 显存[kernel_args]
D2H（设置 DMA_FROM_VRAM）：
  BAR2 显存[kernel_args] → memcpy → QEMU dma_page
  QEMU dma_page → pci_dma_write → guest RAM[kernel_addr]
两向长度：grid_dim[0] 字节
```

`kernel_addr` 在 U03 是客体 RAM 物理地址，后续 IOMMU 单元才引入地址翻译；
`kernel_args` 是本卡 BAR2 显存的相对偏移，并非 CPU 映射基址。
`grid_dim[0]` 指定两个方向复制的字节数，`DMA_FROM_VRAM` 决定方向。
H2D 只有在 `pci_dma_read` 返回 `MEMTX_OK` 后才写显存；D2H 则先暂存显存内容，再调用 `pci_dma_write` 写客体 RAM。
PCI DMA 未返回 `MEMTX_OK` 时，设备记录 fault 并停止后续环槽，不更新成功完成序号。

打开完成 IRQ 后，一次 DMA 从内核提交到 CPU 恢复执行依次经过命令环、设备、PLIC 和陷阱入口：

1. `tu_ring_submit` 给命令填写 seqno，用 volatile 结构体赋值将描述符写入 BAR2 环槽（并非 DMA），
   然后执行 release 屏障、写 TAIL/CTRL、
   执行 MMIO 屏障并敲 BAR4 门铃。门铃安排设备的 `ring_bh`，由 `tu_ring_tick` 读取环槽并处理命令。
2. `tu_ring_tick` 用 `memcpy` 从环槽取出描述符（并非 DMA），随后 `tu_dma_command` 校验并执行数据 DMA。
   成功时设备设置 DMA_DONE，
   把 `last_seq` 和 `completed_seq` 都设为该命令的 `seqno`，再由 `tu_update_intx` 在 IRQ 使能时拉起 INTx；
   失败则记录 fault，且不更新成功完成序号。
3. PCI INTx 按 slot/pin 路由到 PLIC 源；源已使能且 priority 高于 threshold 时，PLIC 向 Hart 0 的 S 态 context 报告中断。
   本板卡序号 0/4 共用 IRQ15，1/5 共用 IRQ16，因而一个 IRQ 号可能对应多张卡。
4. CPU 允许中断后跳到 `stvec` 指向的 `tu_irq_entry`，入口保存需要恢复的通用寄存器状态，
   读取 `scause` 并调用 `tu_irq_trap`。若 CPU 原本就在 S 态，处理该中断不要求再次切换特权级。
5. `tu_irq_trap` 领取 IRQ，扫描所有路由到该源的卡，读取各卡的 `IRQ_STATUS & IRQ_ENABLE`，
   对有 pending 的卡写 ACK 并更新该卡的 IRQ 计数，多卡被服务时也更新共享计数。
   扫完后执行 MMIO 屏障，再向 PLIC complete 写回同一 IRQ，并继续 claim 直到读到 0；
   随后汇编入口恢复寄存器与栈，执行 `sret`。
6. `tu_ring_wait` 轮询设备状态，先排除代际变化、错误和 fault，再以 `completed_seq >= seqno` 判断成功，
   最后执行 acquire 屏障，使后续 D2H 客体 RAM 读取排在完成检查之后。

IRQ 是完成通知，ACK 只清除待处理中断，不代表该命令成功；成功依据仍是完成序号以及无错误、无 fault 的状态。
因此 `tu_ring_wait` 可以在 ISR 执行前观察到成功完成，即使 IRQ 被屏蔽也能靠轮询完成。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=5/11 -->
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
    card->reset_generation++;
    tu_update_intx(card);
}
```
<!-- /tu-source -->

`tu_reset` 取消待执行的本卡 BH，再清环配置、序号、错误和 IRQ 状态，并使 `reset_generation` 加一。旧代 seqno 因高 32 位不同，不能误认新环中的完成序号。复位最后撤下 INTx；它确认本阶段执行路径静止，但不会回滚已经写入的数据。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=6/11 -->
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
```
<!-- /tu-source -->

`tu_control_read` 从 BAR0 返回设备身份、版本、容量及当前 ring/IRQ/错误状态。完成和故障 seqno 分为高低两个 32 位寄存器，内核必须用稳定读取组合成 64 位值。读状态不会推进 HEAD，也不会 ACK 中断。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=7/11 -->
```c
    case GPGPU_REG_RESET_GENERATION:
        return card->reset_generation;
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

读入口还提供 `RESET_GENERATION`；写入口用 `GLOBAL_CTRL` 的 RESET 位触发设备复位。`IRQ_ACK` 只清指定中断原因，不抹完成序号，`IRQ_ENABLE` 则决定哪些原因可拉起 INTx。已启用环的 BASE 不能改成另一值，否则设备记录 RING_FAULT 并保留旧配置。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=8/11 -->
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
```
<!-- /tu-source -->

`RING_TAIL` 写入会检查环配置、当前占用和新增槽数，拒绝倒退或超过容量的推进。已启用的 SIZE/CTRL 也不能改写为另一种配置，否则旧槽会被错误解释。未知控制寄存器写入留下 INVALID_CMD，不能假装命令已完成。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=9/11 -->
```c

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
```
<!-- /tu-source -->

BAR4 门铃只接受 offset0、四字节写和值1，并要求环已配置且未故障。合法写只调度本卡 BH，不在 MMIO 回调内发布完成 fence；非法写记录错误。BAR0 与 BAR4 的 `MemoryRegionOps` 都限定四字节 little-endian 访问。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=10/11 -->
```c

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

`tu_device_realize` 为本卡注册 BAR0、稀疏 RAM BAR2 和 BAR4，并为设备侧 DMA 获取本卡 BAR2 backing 指针。创建 RAM 失败即通过 `errp` 退出；成功后创建 ring BH，退出时取消并删除 BH、撤下 INTx。这个 QEMU host 指针只供设备内部使用，不能当作 RVOS 客体 CPU 地址。

<!-- tu-source unit=03 path=device/tu_device.c mode=replace part=11/11 -->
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

最后把 `realize` 与 `exit` 接入 PCI 类，并保留厂商、设备和显示类身份。`TypeInfo` 指定每卡实例类型及大小，`type_init` 才让 QEMU 注册 `tu-device`。注册本身不执行 DMA；每卡状态由各自实例初始化和清理。

## 编译与测试

本章固定测试分别验证单卡和六卡的数据复制、命令环与中断。关键检查如下：

| 检查 | 预期结果 |
|---|---|
| 每卡 H2D、清空 CPU 页、D2H | 逐字节读回全部 256 字节 |
| 第 0 卡连续六条一字节命令 | 复用四个槽，HEAD 至少达到 8 |
| IRQ mask 与六卡共享线 | mask 不影响成功 fence；第 0、4 卡共享 IRQ15 且均被服务 |
| 原始 MMIO 错误与提交后 reset | 错误不推进成功 fence；旧代 seqno 的 wait 失败 |

完成 U01、U02 和本章代码后，在仓库根目录分别运行单卡和六卡测试：

```bash
make -C examples/tutorial run UNIT=03 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=03 PROFILE=development DEVICES=6
```

预期 guest 串口依次包含 S00–S03 四个 `TU STAGE PASS stage=NN`，以及 `TU DEVICE S03 CHECK faults, IRQ mask and shared line` 和 `TU S03 CHECK cards=N ring DMA fence INTx`。固定测试失败清理会逐张 reset 已初始化的环，全部确认后才释放 DMA 页；任一 reset 失败则保留该页。

## 可重放的完整源码增量

- {download}`kernel/mmio.c <../../examples/tutorial/chapter_sources/u03/kernel/mmio.c>`（替换）。
<!-- tu-source-file unit=03 path=kernel/mmio.c source=examples/tutorial/chapter_sources/u03/kernel/mmio.c mode=replace -->
