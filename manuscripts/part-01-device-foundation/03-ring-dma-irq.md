# U03：一条命令怎样经环、DMA 和 INTx 完成

> 本页 `tu-source mode=replace` 保留 U03 命令环、DMA 和 IRQ 的历史完整文件片段，按 `part` 重放本章状态；现行参考实现以 `examples/tutorial/reference/` 为准。

## 目标与前驱：从“地址可读写”走向“设备主动工作”

U02 已把 PCI BAR 映射为监督态 CPU 可访问窗口，并给每卡 BAR2 建了 4 GiB backing；U03 在此基础上加入设备主动读取 guest RAM 的提交/完成协议。累计程序新增内核 ring/IRQ 模块和 QEMU endpoint 的命令执行分支。内核写入 64 字节 DMA 描述符，设备经 PCI bus master 在一页 guest RAM 与本卡 BAR2 之间搬数据；成功后公布 64 位 fence，并以 INTx 通知 RVOS S 态处理程序。

命令环是在设备可见 VRAM 中反复使用的固定长度槽数组；doorbell 是内核告诉设备“再看一次 TAIL”的 BAR4 MMIO 写；fence 是成功退休命令的编号；INTx 是 PCI 电平中断线。它们不是同一个完成信号：HEAD 前进只说明设备读走槽，完成 fence 前进才说明本命令成功，IRQ 命中说明事件传到 CPU。U03 固定测试把三种观察分开，避免把“寄存器变化”误认为“数据正确”。

| 代码所有者 | 新增对象或函数 | 本阶段接口边界 |
|---|---|---|
| `development/kernel/ring.c` | reset、init、submit、wait | 用户 stream/BO/GPUVA |
| `development/kernel/irq.c` 和 `tu_irq_entry.S` | PLIC 与 S 态 ISR | 用户 Task 阻塞/唤醒 |
| `development/device/tu_device.c` | ring/BH、DMA、fence、INTx | 通用 GPU 指令执行 |
| `tests/kernel/stage03.c` | H2D/D2H 数据与 IRQ 正向 | 任意多页复制 |
| `tests/device/stage03.c` | 原始 MMIO 错误与 reset | 所有 host 总线故障注入 |

本单元在 development 源中实现 ring、IRQ 与设备命令执行逻辑。`PROFILE=reference` 是阶段对照实现，与 development 使用同一固定测试、共享 ABI 和独立机器副本。U03 的累计固件与 QEMU 设备二进制由所选 profile 构建；`DEVICES=1` 与 `DEVICES=6` 检查同一实现的两种拓扑。

## 从 U02 的文件树继续写：先补 Sv39 的 ECAM 窗口

本页每个 `tu-source` 块都给出本章目标文件的真实源码，路径相对 `examples/tutorial/development/`。本章目标为 `kernel/mmio.c` 一段、`kernel/ring.c` 四段、`kernel/irq.c` 三段、`kernel/tu_irq_entry.S` 两段、`device/tu_device.c` 十一段；同一路径的多个 part 按编号连成一份完整文件，再覆盖开发版同名文件；旁边未标记的测试节选不能混入源码。U02 的 `kernel/mmio.c` 只映射 BAR0、BAR2 前 16 MiB 与 BAR4，因而进入 Sv39 后不能直接再次访问 ECAM。U03 初始化 ring 要读写 PCI Command 的 BME 位，必须先把当前板的 1 MiB ECAM 窗口作监督态 identity 映射。

此处 `examples/tutorial/development/kernel/mmio.c` 是一段完整文件，加入 ECAM 的监督态映射后替换前驱同名文件。

<!-- tu-source unit=03 path=kernel/mmio.c mode=replace part=1/1 -->
```c
#include "tu_contract.h"
#include <rvos/os.h>

extern PageTable kernel_pagetable;

static int tu_map_window(u64 base, u64 size)
{
    if (!size || (base & (PAGE_SIZE - 1U)) ||
        (size & (PAGE_SIZE - 1U)) || base > ~0ULL - size)
        return -1;
    PageTable_map(&kernel_pagetable, virt_addr_from_size_t(base),
                  phys_addr_from_size_t(base), size, PTE_R | PTE_W);
    return 0;
}

int tu_mmio_map(const TuPciDevice *devices, u32 count)
{
    if (!devices || !count || count > TU_CARD_COUNT)
        return -1;
    for (u32 i = 0; i < count; ++i) {
        const TuPciDevice *card = &devices[i];

        if (card->bar[0].size != (1U << 20) ||
            card->bar[2].size != TU_VRAM_SIZE ||
            card->bar[4].size != (1U << 16) ||
            tu_map_window(card->bar[0].addr, card->bar[0].size) != 0 ||
            tu_map_window(card->bar[2].addr, TU_MAPPED_VRAM_SIZE) != 0 ||
            tu_map_window(card->bar[4].addr, card->bar[4].size) != 0)
            return -1;
    }
    if (tu_map_window(PCIE_ECAM_BASE, PCIE_ECAM_MAP_SIZE) != 0)
        return -1;
    return 0;
}
```
<!-- /tu-source -->

这份完整 `kernel/mmio.c` 沿用 U02 的 BAR0、BAR2 有限窗口及 BAR4 映射，并在循环结束后增加板级 ECAM 窗口。`tu_map_window` 先拒绝空长度、未按页对齐和地址溢出，再用监督态读写 PTE 做 identity 映射，不给用户态设备权限。ECAM 失败会让函数返回非零，ring 初始化不得继续尝试 PCI Command 配置。BAR2 的逻辑 4 GiB 容量仍只有首 16 MiB 被 CPU 页表覆盖。

新增的 ECAM PTE 给监督态 CPU 提供配置空间的专用地址翻译。PCI 配置访问仍由 `tu_pci_discover` 和下面的 `tu_config_command` 根据 BDF 算地址，而 BAR2 4 GiB 容量与首 16 MiB CPU 映射范围保持分离。PLIC 使用另一片中断控制器窗口，由后续 `irq.c` 单独映射；ECAM 与 PLIC 必须分别完成映射检查。

## 写完整的内核环模块

把以下四块按 `part=1/4` 到 `4/4` 顺序拼接，完整替换 `development/kernel/ring.c`。第一块统一把 BAR0 寄存器读写定位到本卡，64 位 fence 采用“高、低、高”的稳定读取；reset 读回 generation 增量并执行 acquire 后，才允许释放或复用 DMA 页。此文件只支持 U03 的单页物理 DMA，不提前放入 U04 的 DISPATCH 分支。

这里的 `examples/tutorial/development/kernel/ring.c` 共四段，按序拼接后替换同名文件。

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

`tu_reg` 把共享 ABI 中的 offset 解释为当前卡 BAR0 内的 MMIO 寄存器，不是 CPU 普通数组。`tu_read64` 防止两次 32 位读跨过设备更新点时拼出不存在的 fence，后续 wait 以它读 fault 和 completed。`tu_config_command` 的 BDF 地址现在可以通过前述 ECAM PTE 访问，若遗漏该映射就会在 Sv39 下页故障。`tu_ring_reset` 把新 generation 放在 seqno 高半，旧代 wait 因而能在任何 completed 比较之前被拒绝。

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

环容量为二的幂才可用位掩码定位槽，base 必须 64 字节对齐并完整落在 CPU 当前映射的 BAR2 前 16 MiB。初始化先 reset 并确认 generation，然后开启 PCI BME、读回，再配置 base/size/control/IRQ，不能在旧命令仍可能有效时直接覆写槽。U03 只启用 DMA_DONE 与 ERROR 两种中断原因，KERNEL_DONE 留到真正可执行 RV32 的 U04。最后的 MMIO 屏障和 size 读回检查配置可观察性；它们不代替一次真正的 PCI DMA 数据验证。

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

这一半提交函数先拒绝超长、跨页、越过 guest 物理 RAM、越过 BAR2 或踩中环数组的物理 DMA。`GPGPU_CMD_VERSION=1` 是命令结构版本，不能与即将分配的 seqno 混用；只有一个 DMA opcode，VM flag 与 DISPATCH 都在本阶段被拒绝。检查 `TAIL-HEAD<entries` 是空槽判断，不是完成判断；HEAD 即使因错误前进，也不能据此宣布复制成功。设备还会对不可信 descriptor 再检一次，防止原始 MMIO 绕过内核包装。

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

64 字节描述符先写入本卡 VRAM 槽，release 保证槽先于 TAIL 发布，随后 MMIO 屏障保证 TAIL/CTRL 先于 doorbell；这不是 CPU 自己复制数据。`tu_ring_wait` 先读同代 generation、sticky error 与 fault，再接受 `completed>=target`，成功前 acquire 才能消费 D2H 写回页。当前 wait 有界轮询，没有把 Task 挂起，超时也不能自动推出 DMA 页已可释放。下面设备 reset 的确认步骤才给失败收尾提供可回收边界。

## 把电平中断接入 S 态而不代替 fence

把下面三块拼为完整的 `development/kernel/irq.c`。PLIC 把外设 IRQ 送给指定 Hart 权限上下文，INTx 则是设备保持的电平，设备 ACK 后才会撤。当前板把 priority window 起点配置为 `PLIC_PRIORITY_BASE=0x04`，因此 priority 地址是 `PLIC_BASE+PLIC_PRIORITY_BASE+irq*4`。本章中断处理范围为监督态外部中断，用户 Task 等待由后续调度章节接入。

这里的 `examples/tutorial/development/kernel/irq.c` 共三段，拼接后作为完整的监督态中断模块。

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

初始化开始先关 `sstatus.SIE`，再映射 PLIC、刷新地址翻译并安装 `stvec`，避免处理中断时访问尚未映射的控制器。PCI slot 与 pin 决定 route；当前 ordinal 0/4 对应 PCI dev1/5、pin1，二者都路由 IRQ15。priority 窗口的 `+0x04` 是本项目板的实际配置，不是可移植 PLIC 常量。每张卡有独立命中计数，另有一次 claim 同时服务多卡的计数。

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

PLIC 的 enable 位可能同一 IRQ 被多卡重复设置，所以先读原值再 OR，不抹掉其它来源。阈值写零、MMIO 屏障后才开启 `sie.SEIE` 和全局 SIE；如果提前开中断，刚装一半的 route 表会被 handler 消费。trap 入口拒绝非 S 态外部中断，避免把未知异常误当设备完成。读取 claim 有状态副作用，只在真正 ISR 中使用，失败诊断应只读 pending/enable/设备 status。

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

一次 PLIC claim 只给 IRQ 号，不给 `TuPciDevice` 指针，故 handler 必须扫描所有同 route 的卡。它先写设备 BAR0 ACK，让每张卡的 INTx 电平撤下，再对 PLIC complete 写该 IRQ 号；顺序反转可能让同一电平立即重新触发。`serviced>1` 只在一次 claim 内确实处理两张卡时计数，不能把六卡存在本身算共享中断命中。ISR 不写成功 fence，也不替设备做 DMA，因此 IRQ 到达与数据正确需要分别断言。

接着完整替换 `development/kernel/tu_irq_entry.S`。这里保存 x1 和 x3–x31 的通用寄存器，x0 恒为零而 sp 在退出时由 `addi` 复原；当前路径不开嵌套中断。`scause` 由硬件 CSR 读取并作为 C 函数参数，`sepc/sstatus` 没有软件压入这个栈帧，最后 `sret` 使用硬件维护的返回状态。两段拼接后是一个连续入口，不是两个独立函数。

这里的 `examples/tutorial/development/kernel/tu_irq_entry.S` 共两段，拼接后才是完整入口。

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

这段在改写 `a0` 为 `scause` 前保存原 `a0`，C handler 改动 caller-saved 寄存器后仍能恢复被中断现场。256 字节栈帧覆盖所列 GPR 保存位，x2 作为栈指针由固定增量恢复。`tu_irq_trap` 处理 S 态 external interrupt 编号 9，其他原因进入显式故障路线。这里保存的是中断现场，Task 上下文切换由后续调度章节处理。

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

恢复顺序与保存槽逐项对应，不需要依靠 C 函数主动保护 caller-saved 寄存器。设备 ACK/PLIC complete 已在返回前完成，`sret` 才重新进入原内核指令流。这里没有把 `sepc` 或 `sstatus` 另存到软件栈，也没有定义嵌套中断所需的第二层栈帧。U03 的 IRQ 固定测试只证明当前外部中断和共享线 fan-out，不外推到定时器或用户陷入。

## 在 U02 设备文件上增加 ring、PCI DMA 与 INTx

下面十一个 part 按编号拼成完整的 `development/device/tu_device.c`，覆盖 U02 留下的同名文件。本章文件保留 PCI 身份与三 BAR，同时加入每卡 ring 状态、单页 PCI DMA、命令 BH、控制寄存器、门铃及退出清理。每个片段只是一段连续源码，不能单独当成设备文件；最后一个 part 的类型注册也是 QEMU 找到该设备的必要条件。U03 还没有 RV32 指令解释器，不能把后续 reference 的执行逻辑提前混入此文件。

这里的 `examples/tutorial/development/device/tu_device.c` 共十一段，按序拼接成完整 QEMU 设备文件。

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

首段在 `TuDeviceState` 内为每张卡分别保存 ring 几何、HEAD/TAIL、完成与故障序号、IRQ 位和 reset generation。`ring_bh` 是设备稍后调度命令消费的底半部，`dma_page` 是单次最多 4 KiB 的 QEMU 暂存页，不是客体共享页指针。客体 RAM 的受检地址范围和三 BAR 容量在这里固定，后续 DMA 函数据此拒绝越界描述符。结构只声明状态，真正的 PCI DMA 和完成 fence 必须由后续 part 执行。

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

`tu_update_intx` 按本卡 `irq_status & irq_enable` 置起或撤下 PCI 电平线，屏蔽中断不等于清除已记录的原因。`tu_fault` 写错误位、故障序号并禁止当前 ring 继续执行，同时把 ERROR 原因交给同一 INTx 更新路径。`tu_ring_configured` 要求控制位启用、槽数处于上下界且为二的幂、基址按 64 字节对齐，并让整条环落在 BAR2 内。它只证明配置形状合法；具体命令的版本、地址和 DMA 成败由下一段继续判断。

开头增加 QEMU bottom-half 所需头文件、物理 RAM 的当前受检范围，以及每卡私有 ring 字段。`TuDeviceState` 由 PCI QOM 实例拥有，六卡的 HEAD、fault 和 IRQ 状态分别保存在本卡对象。U03 沿用 U01/U02 的身份与稀疏 BAR2 RAM，描述符仅接受当前共享结构的 DMA 子集，CAPS 仍为零。RV32 解释器由后续 U04 接入。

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

`tu_dma_command` 从描述符取 guest 物理页、BAR2 offset、长度与方向，先核版本、opcode、单调 seqno 和必须为零的非 DMA 字段。它还拒绝跨 4 KiB 页、越出当前受检 guest RAM 或 BAR2、碰到环槽本身以及未启用 PCI bus master 的请求。H2D 用 `pci_dma_read` 从客体读入本卡暂存页，只有成功才写 BAR2；D2H 反向用 `pci_dma_write` 写回客体。返回真只表示这次 PCI DMA 成功，命令级 completed fence 要等下一段的 ring tick 发布。

`tu_update_intx` 只依据本卡 `irq_status & irq_enable` 维持 PCI 电平，屏蔽 IRQ 不会撤销已经完成的 fence。`tu_fault` 把错误位累积到当前设备状态并置 `ring_faulted`，令后续 ring tick 停止；此阶段尚未承诺后来所有非法 MMIO 都保持首个 `fault_seq` 不变。`tu_ring_configured` 同时要求环启用、大小为有效二次幂、64 字节对齐和完整落在 BAR2。DMA 校验从命令结构版本与单调 seqno 开始，而不是信任内核包装已经检查过。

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

设备 BH `tu_ring_tick` 先拒绝已故障、配置失效或 TAIL 与 HEAD 差值超容量的环。它按环大小掩码定位 64 字节槽，把描述符复制到局部对象后推进 HEAD；HEAD 前进还不能说明数据已搬完。DMA 成功才更新 `last_seq`、`completed_seq` 和 DMA_DONE 中断原因，再刷新 INTx 电平。非法 opcode 或 DMA 失败记录故障并立刻停在该槽，不会退休后续命令。

设备对原始 MMIO 送来的 descriptor 再查未用字段、单页 guest 物理窗口、VRAM 边界、环重叠和 PCI Command 的 Bus Master 位。H2D 通过 `pci_dma_read` 把 guest RAM 读入本卡暂存页，成功才复制进 BAR2；D2H 先从 BAR2 暂存，再用 `pci_dma_write` 写回 guest RAM。局部 `memcpy` 不会取代 PCI DMA API，只有 `MEMTX_OK` 可以让命令成功。接着 BH 从本卡 ring 取槽，故障后不得继续消费。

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

`tu_reset` 先取消本卡待执行 BH，再清空环配置、HEAD/TAIL、完成与故障序号和 IRQ/错误状态。它递增 `reset_generation`，因此旧高半代际的 fence 不能误认新环的完成水位。最后刷新 INTx 使先前挂起的电平撤下；这不是对已搬 DMA 数据的事务回滚。下一段的 BAR0 读入口会让内核重新观察这些清零后的寄存器。

`tu_ring_tick` 先把 64 字节槽复制到局部 descriptor，然后推进 HEAD，接着才校验与执行；HEAD 前进本身不是成功证据。DMA 成功时先置完成原因，再更新 last/completed seq，最后刷新对外 INTx 电平。非法 opcode 或 DMA 失败立即记录 fault 并退出，不退休更高 seq。reset 取消待执行 BH、清除队列与 IRQ、增长 generation 并撤线，使旧代 fence 失效。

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

BAR0 的 `tu_control_read` 先返回设备身份、阶段版本、显存容量及当前 ring/IRQ/错误状态。完成和故障序号拆为低、高 32 位寄存器；内核用高低高读法取得一致的 64 位观察值。U03 的 `GLOBAL_STATUS` 报告 READY 或故障 ERROR，供 DMA 命令的提交者判定状态。下一段接上 reset generation 与默认读零分支，并定义写入口；读取本身不会推进 HEAD 或清 IRQ。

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

读入口的尾部公布 `reset_generation`，未知 BAR0 offset 返回零；写入口则把 reset、IRQ mask/ACK 和 ring 配置分开。写 `GLOBAL_CTRL` 的 RESET 位才执行设备复位，`IRQ_ACK` 只清对应中断原因，不清完成序号。已启用的 ring 不允许被改写 BASE 低半或高半；若值变化，设备记录 RING_FAULT 并保留旧基址。下一段继续处理 SIZE/TAIL/CTRL 的边界，不能仅复制本段形成可用写入口。

BAR0 读取把实际 ring、IRQ、fault 与 64 位完成序号拆成 32 位寄存器，给内核轮询和失败诊断使用。这里的 `DEV_VERSION` 仍按当前 TU_STAGE 编译，`CAPS=0` 不发布未来功能位。高低半寄存器的读取者要用稳定高低高顺序，不能把单次低半读当完整 fence。状态读只报告设备当前事实，不偷偷推进 HEAD 或修改 IRQ。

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

写 `RING_TAIL` 前再次确认环形状、现有占用和新增槽数，拒绝倒退或超过空位的推进。启用后的 SIZE 与 CTRL 也不能随意改变，否则设备会将 RING_FAULT 留在 BAR0，而不是让已有槽按新几何重解释。未识别的写 offset 进入 INVALID_CMD 错误路径；这里不会替提交者合成成功 fence。下一段的 BAR4 doorbell 只安排实际 BH，不绕开本段的 TAIL 检查。

控制写把 reset、IRQ mask/ACK 和环配置分开处理；设备 ACK 只清中断原因，不抹完成 fence。即使 IRQ 被屏蔽，已经成功的 DMA 也应在 `COMPLETED_SEQ` 中可见。BASE/SIZE 在启用后不能被直接 MMIO 改成另一个值，否则当前槽可能被重新解释。原始写入口的校验属于设备信任边界，不依赖 `tu_ring_submit` 的友好输入。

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

BAR4 `tu_doorbell_write` 只接受 offset0、四字节宽度、值1且尚未 fault 的合法 ring。通过后它调度本卡 `ring_bh`，并不在 MMIO 回调中直接宣布 DMA 完成；任一条件失败则记录 RING_FAULT 和 INVALID_CMD。`MemoryRegionOps` 把 BAR0 读写与 BAR4 门铃限定为四字节 little-endian 访问，未背书的 BAR4 读取仍返回零。下一段 `realize` 才把这些回调实际注册为 PCI BAR。

TAIL 接受前检查当前占用和新增距离，拒绝倒退、超容量与失效配置；32 位计数自然回绕不等于倒退。CTRL 在已启用时拒绝改变控制状态，doorbell 还核对宽度、值和故障状态，才安排 BH。未知控制写留下明确错误，不能静默给出成功 fence。固定设备测试绕过内核包装直接写这些寄存器，正是为了验证这一层校验。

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

`tu_device_realize` 为每张 PCI 实例建立 BAR0、稀疏 BAR2 与 BAR4，并把本卡 BAR2 host backing 指针交给设备内部 DMA 路径。它在 RAM region 创建失败时直接经 `errp` 返回，不留下看似已注册的 BAR2；成功后才创建处理环槽的 BH。`tu_device_exit` 取消并删除该实例的 BH，再撤下 INTx，避免销毁设备后仍有回调访问旧状态。QOM 的 vendor/device/class 与 exit hook 在最后一段注册。

控制与 doorbell 的 MemoryRegionOps 保持四字节 little-endian 接口，BAR2 继续沿用 U02 的稀疏 RAM backing。`memory_region_get_ram_ptr` 只给 QEMU 设备访问本卡 backing，不给 RVOS 内核一个可跨地址空间解引用的 host 指针。realize 建立本卡 BH，并把 BAR4 从未支持区域转为受检门铃。RAM region 仍以当前 QOM 对象为 owner，不能误称六卡共用一块静态显存。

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

最后一段将 `realize` 与 `exit` 接到 PCI 类，并保留既有厂商、设备和显示类身份。`TypeInfo` 把 `TuDeviceState` 作为每卡实例大小，`type_init` 才在 QEMU 启动时注册这类设备。类型注册本身不消耗命令环；每卡 backing、BH 与 IRQ 状态仍由实例化和退出函数分别拥有。至此十一个 part 构成可复制的完整 `device/tu_device.c`，而不是另需合入的零散片段。

设备退出时取消并删除本卡 BH，撤去可能尚置位的 INTx；这条路径负责 PCI 对象销毁，命令 reset 负责运行中重新建环。PCI class 增设 exit hook，保留 vendor/device/class 和三个 BAR 布局。当前验证覆盖固定一/六卡拓扑与受检 DMA 错误；[U04](04-rv32-simt.md) 会在同一命令环上加入 RV32 DISPATCH。

## 三种地址必须先写在纸上

`dma_alloc_pages(0,&page)` 返回 `DmaBuffer`：`cpu_addr` 供 RV64 内核读写，`phys_addr` 交给 QEMU PCI DMA API；`bar[2].addr+offset` 是 CPU 访问本卡 BAR2 的地址，而 DMA descriptor 只存相对 BAR2 的 offset。三者虽然都是数值，解释它们的主体和访问权限完全不同。S02 的 Sv39 BAR 映射没有自动把 CPU 指针变成设备物理地址，也没有创建 GPU 虚拟地址。

> **示意片段**：说明 Ring DMA 测试为命令页准备可寻址缓冲。

```c
DmaBuffer page = {0};
if (dma_alloc_pages(0, &page) != 0)
    return -1;
u8 *bytes = page.cpu_addr;
/* descriptor.kernel_addr = page.phys_addr; */
/* descriptor.kernel_args = 0x20000U; */
```

这段体现 `tests/kernel/stage03.c` 的地址关系，而不是完整的失败出口。`page.cpu_addr` 是 CPU 用于填模式、清零和检查的那一页；`page.phys_addr` 才能让设备发起 PCI bus-master 访问。`0x20000` 位于已映射的 BAR2 前 16 MiB，但它在 descriptor 中只表示设备 VRAM 偏移。命令一旦可能在途，不能直接释放这页，失败出口必须先确认所有触达环完成 reset。

共享 `shared/gpgpu_abi.h:GPGPUCommand` 固定 64 字节，`GPGPU_CMD_VERSION=1U` 标识结构版本，seqno 标识提交次序。DMA opcode 下，`kernel_addr` 是 guest 物理 RAM 地址，`kernel_args` 是本卡 VRAM 偏移，`grid_dim[0]` 是复制字节数，`DMA_FROM_VRAM` 决定 D2H，否则为 H2D。其余 grid/block/shared 字段须为零，VM 标志被拒绝；GPUVA 与用户态 UAPI 在后续章节加入。

> **示意片段**：示意命令字段初始化与 Ring 提交之间的关系。

```c
GPGPUCommand command = {0};
command.version = GPGPU_CMD_VERSION;
command.opcode = GPGPU_CMD_DMA;
command.kernel_addr = page.phys_addr;
command.kernel_args = 0x20000U;
command.grid_dim[0] = 256U;
command.flags = from_vram ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0;
```

零初始化让未用字段明确为零，设备有理由拒绝非零的其它模式。`seqno` 不在这里手填，`tu_ring_submit` 依据当前 reset generation 给每个请求严格递增的编号。数据长度还受单页约束：不超过 4096 字节，且 `bytes <= 4096-(phys_addr & 4095)`，不能跨页。设备再次独立检查 RAM 上下界、BAR2 越界、与命令环重叠以及 Bus Master Enable，不能只信内核曾校验过。

## 环状态：HEAD 不等于成功 fence

本实例在 BAR2 offset `0x10000` 放四个 64 字节槽，占区间 `[0x10000,0x10100)`。内核持有 `TuRing.tail`，设备 BAR0 持有 `RING_HEAD` 和 `RING_TAIL`；占用量以 32 位无符号差值计算。槽地址是 `ring_base + (tail & (entries-1))*64`，所以 entries 必须是二的幂。固定测试连续提交六个单字节命令，在四槽下标边界外再次使用槽 0/1，不能靠前四次碰巧正确就通过。

```text
used = (u32)(TAIL - HEAD)
submit_allowed = used < entries
slot_offset = ring_base + (TAIL & (entries - 1)) * 64
device_can_take = HEAD != TAIL && configured && !faulted
```

这里 TAIL 的逻辑值不是 `seqno`，HEAD 也不是成功命令计数。`tu_ring_tick` 从槽复制 descriptor 到 QEMU 局部结构，然后推进 HEAD，再校验/执行 DMA；若失败，HEAD 可以新而 `COMPLETED_SEQ` 仍旧。只有真实 `pci_dma_read/write` 返回 `MEMTX_OK`，设备才让完成 fence 前进。错误 sticky 后不能继续处理更高序号来掩盖较早故障，因此 wait 必须先看 generation/error/fault 再看 completed。

U03 的内核 `tu_ring_init` 先发 RESET、核对 `RESET_GENERATION` 增一；然后经 S02 额外映射的 ECAM 访问 PCI Command，启用 `MEM_SPACE` 与 `BUS_MASTER`，读回 BME，最后写 ring base/size/control 与 IRQ enable。不能把这些步骤反过来：S02 开 Sv39 后若不映射 ECAM，后来打开 BME 的配置写可能页故障；若 reset 未确认就复用旧槽，旧 fence 有机会被当成本次完成。PLIC CPU MMIO 同样须映射后才可配置中断。

> **示意片段**：说明 Ring HEAD 前进与 Fence 成功发布分属两个完成阶段。

```c
if (tu_ring_reset(ring) != 0)
    return -1;
command = tu_config_command(card);
tu_set_config_command(card, command | PCI_CMD_MEM_SPACE |
                             PCI_CMD_BUS_MASTER);
if (!(tu_config_command(card) & PCI_CMD_BUS_MASTER))
    return -1;
*tu_reg(ring, GPGPU_REG_RING_SIZE) = entries;
*tu_reg(ring, GPGPU_REG_RING_CTRL) = GPGPU_RING_ENABLE;
```

这是 `reference/kernel/ring.c:tu_ring_init` 的关键顺序，完整函数还写 base 高低位、IRQ enable、MMIO 屏障并读回 size。设备端 `tu_ring_configured` 检查 size 在共享范围且为二的幂、base 64 字节对齐、槽数组不越过 4 GiB BAR2。直接 MMIO 负例让一个未消费槽存在时修改 base/size，设备必须置 ring fault 而不是把既有槽重新解释。配置有效与可执行命令是两层条件，不能以读回 size 正确代替 DMA 结果。

## 发布的三个写入与设备的真实复制

内核提交前检查参数、环占用、同代际和 sticky error，填 `command.seqno` 后先写 BAR2 槽，再写 BAR0 TAIL，最后写 BAR4 doorbell。`mmio_release()` 约束描述符先于 TAIL 被观察，`mmio_mb()` 约束 TAIL/CTRL 写先于 doorbell。doorbell 值 1 是通知，不是本次复制长度；设备收到空环 doorbell 可以不退休命令，也不得凭空发布 fence。

> **示意片段**：说明描述符、TAIL 与 doorbell 的发布次序及设备 DMA 读取点。

```c
*slot = command;
mmio_release();
*tu_reg(ring, GPGPU_REG_RING_TAIL) = ++ring->tail;
*tu_reg(ring, GPGPU_REG_RING_CTRL) = GPGPU_RING_ENABLE;
mmio_mb();
doorbell[0] = 1U;
```

这段节选自 `tu_ring_submit`，先后关系比写入具体常量更重要。若先敲门，QEMU bottom half 可能读到旧槽；若只增加私有 `ring->tail` 而不写 BAR0，设备不会看到新请求。设备 `tu_doorbell_write` 还要验证访问宽度、值、ring 配置与 `TAIL-HEAD<=SIZE`，再安排 `tu_ring_tick`。原始负例从 MMIO 绕过内核包装，正是为了防止设备把内核检查当作唯一信任边界。

设备 H2D 经 `pci_dma_read(PCI_DEVICE(card),guest,buffer,bytes)` 从 guest 物理 RAM 取数据，返回 `MEMTX_OK` 后才把暂存页复制到 BAR2。D2H 先从 BAR2 取数据，再经 `pci_dma_write` 写回 guest RAM；总线返回成功才发布完成 fence。代码中的 `memcpy` 连接设备内部暂存页与 BAR2 backing，跨 PCI 的读写则由 `pci_dma_read/write` 完成。

> **示意片段**：说明设备按命令描述符地址读取客体 DMA 内容。

```c
result = pci_dma_read(PCI_DEVICE(card), guest,
                      card->dma_page, bytes);
if (result == MEMTX_OK)
    memcpy(card->vram_ptr + offset, card->dma_page, bytes);
return result == MEMTX_OK;
```

这段是 `reference/device/tu_device.c:tu_dma_command` 的 H2D 主干。`guest` 已经检查落在当前开发版内核可接受 RAM 窗口，bytes 限在一页内，offset 不越过 BAR2 且不踩环区域。设备还直接读 PCI Command 的 BME，关闭该位的原始负例必须失败。当前固定矩阵未给所有 QEMU host `MemTxResult` 异常做故障注入，所以正常 PASS 不能扩大成所有总线失败方式均已验证。

## 等待、IRQ 与共享线路各给一份独立证据

成功 DMA 的当前设备源码先置 DMA 完成原因，随后更新 `last_seq/completed_seq`，最后调用 `tu_update_intx` 更新对外中断电平；不能把外部 INTx 电平说成早于成功 fence。`tu_ring_wait` 轮询 generation、error、fault 和高低 32 位完成 seq，只有同代无错且 `completed>=target` 才 `mmio_acquire()` 返回 0。这个 acquire 使随后 CPU 读取 D2H 页遵守完成先于消费的顺序；等待方式仍是早期有界轮询，不是用户任务睡眠/唤醒。

```c
if (generation != ring->generation || error || fault)
    return -1;
if (completed >= seqno) {
    mmio_acquire();
    return 0;
}
```

这段是 `tu_ring_wait` 的判断核心。64 位 MMIO fence 被拆成两次 32 位读，参考实现用高、低、高重读，避免跨越更新点时拼出撕裂值。故障检查先于完成比较，避免错误后较高 seq 掩盖较早失败；reset 后高 32 位 generation 不同，旧 target 直接拒绝。轮询超时只说明预算内未观察到成功，不能据此安全释放可能仍在设备使用的 DMA 页。

IRQ 另有一条路径：QEMU 的 `irq_status & irq_enable` 非零才 assert INTx，PLIC 向 S 态报告源号。`reference/kernel/irq.c` 先映射 PLIC，安装 `tu_irq_entry.S` 到 `stvec`，配置 priority/enable/threshold，做 MMIO 屏障后打开 `sie.SEIE` 与 `sstatus.SIE`。汇编保存 x1 与 x3–x31，再调用 `tu_irq_trap(scause)`，恢复寄存器后 `sret`；它没有把 `sepc/sstatus` 手工压栈，当前路径不开嵌套中断。

本仓库板级 PLIC 的 priority window 起点为 `PLIC_BASE+PLIC_PRIORITY_BASE`，其中 `PLIC_PRIORITY_BASE=0x04` 由 QEMU `rscvos` 板传给 `sifive_plic_create`。源号路由是 `14+((PCI dev+pin-1)%4)`；发现数组序号 0/4 对应 PCI dev1/5、pin1，二者实际都走 IRQ15。PLIC 只给源号，不直接给卡号，所以 ISR 在一次 claim 内扫描同线所有卡，先写每卡设备 ACK 撤 INTx，再写 PLIC complete；只服务第一张会漏掉第二张。

> **示意片段**：说明等待结果与 IRQ pending 在共享线路上的独立验收。

```c
pending = control[GPGPU_REG_IRQ_STATUS / 4U] &
          control[GPGPU_REG_IRQ_ENABLE / 4U];
if (pending) {
    control[GPGPU_REG_IRQ_ACK / 4U] = pending;
    tu_irq_hits[i]++;
}
mmio_mb();
mmio_write32(claim, irq);
```

这段来自 `tu_irq_trap` 的关键顺序，完整代码会遍历所有与 claim 路由相同的卡。设备 ACK 到 PLIC complete 之间的屏障让电平先撤下，否则同一源可能再次触发。六卡测试先屏蔽 SIE 和两卡 IRQ enable，待两张卡的 DMA status 都 pending 后再使能，从而稳定要求第零/第四张卡的 hit 和共享处理计数增长。读 PLIC claim 本身会改变状态，所以失败诊断只读 priority、pending、enable、`sie/sip/sstatus`，不拿 claim 当无副作用探针。

## 数据断言、错误矩阵与释放时机

固定内核测试对每张实际卡在同一 `0x20000` 偏移写不同模式：第 i 张卡第 j 字节为 `(u8)(17*i+j)`，H2D 后清空 CPU 页，再 D2H 回来检查全部 256 字节。六卡同偏移不同值能暴露意外共用 BAR2 backing；只看返回码或只比第一个字节不能证明复制完整。第零卡另做六次一字节命令跨越四槽下标，并要求 HEAD 至少达到 8，和前面的两次大复制对应。

| 固定观察 | 条件 | 排除的假通过 |
|---|---|---|
| 逐字节 H2D→清零→D2H | 256 项吻合 | 只改 fence 不搬数据 |
| 6 次小命令 | 四槽下标复用 | 仅首轮槽正确 |
| IRQ mask 0 后再开启 | fence 先成功、ISR 后到达 | 把完成与中断混同 |
| 六卡第 0/4 同线 | 两卡 hit 和 shared hit 增长 | ISR 只查一张卡 |
| 原始错误请求 | error/fault、完成 fence 不新 | 内核预校验替设备挡错 |

原始设备负例包含 ring size=3、TAIL 倒退/超容量、未消费时改 base/size、seq0、VRAM 越界、VM 标志和关闭 BME。每例先记录完成 fence，提交坏命令后要求错误且 fence 不增长，再 reset 到新 generation；不能让旧 sticky error 替下一例“自动通过”。`GPGPU_CMD_FLAG_VM` 在 U03 明确不支持，不能写成已覆盖 GPUVA 权限。某些坏命令被设备读走后 HEAD 会进，而 `completed_seq` 保持旧值，这正是两种状态不能互相替代的原因。

`tu_ring_reset` 取消待执行 bottom half，清 ring/error/IRQ、递增 generation，并去断言 INTx；内核读回增量并 acquire 后，旧 seq wait 失败。固定测试在一次提交后主动 reset，确认在途访问结束。统一出口逐张 reset 所有已初始化 ring，全部确认后才 `dma_free_pages`；任一 reset 失败就打印 cleanup FAIL 并保留页。这个取消合同依赖当前 QEMU BH/BQL 执行模型，后续独立 Worker 需另有 quiet/join 边界。

## 从状态例子反推实现顺序

假设四槽环 HEAD=0、TAIL=0，内核准备提交第一条 DMA。它先向 BAR2 offset `0x10000` 写完整 64 字节 descriptor，发布 TAIL=1，再敲门；设备取槽后 HEAD=1。若总线复制成功，设备先置 DMA 完成原因，随后更新 `last_seq/completed_seq`，最后更新对外 INTx；若 BME 被关闭，设备仍可能已经把 HEAD 推到 1，但完成 seq 保持旧值、error/fault 指向失败请求。于是“环空了”与“任务成功”在这条负例里同时不能互相替代。

```text
事件                         HEAD  TAIL  completed     error
reset 后                     0     0     0             0
descriptor 发布              0     1     0             0
设备取槽、BME 拒绝           1     1     0             DMA_FAULT
内核 wait 同代且看到 error    1     1     0             返回非零
下一次 reset                 0     0     0             0，新 generation
```

这张状态表说明 `tu_ring_wait` 为什么先检查 generation/error/fault，再比较完成数值。成功路径的 HEAD 与 completed 可能很快连续更新，失败路径则允许 HEAD 已前进而 completed 保持旧值。设备先把 descriptor 复制到局部对象，随后 ring 覆盖也不会改变在途请求字段。固定门禁覆盖列出的状态转移；额外 PCI host 故障注入需要单独构造输入。

ring 大小为 4 时，逻辑槽序号 4 会再次使用槽 0，但它必须等待设备 HEAD 已经放开该槽。代码用 `(u32)(TAIL-HEAD)` 判断占用，不能写 `TAIL<HEAD` 就认定倒退，因为 32 位计数允许自然回绕。当前固定测试确实让四槽下标回绕一次，却没有实际运行 2³² 条命令；对 32 位大回绕的完整动态覆盖属于后续可增加的测试。提交序号的高 32 位同时携带 reset generation，解决的是“旧 fence 与新一代重名”而非槽下标取模。

> **示意片段**：说明 Ring 从设备寄存器获取当前 generation，防止复用旧票据。

```c
ring->generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
ring->tail = 0;
ring->next_seq = ((u64)ring->generation << 32) | 1U;
if ((u32)(target_seq >> 32) != ring->generation)
    return -1;
```

这段把 `tu_ring_reset` 与 `tu_ring_wait` 的相关行放在一起看，强调两端使用同一代际编号。设备 reset 把 completed/fault/last seq 清零，而内核仅在读回 generation 增一后更新本地状态。旧命令的目标 seq 高位与新 `ring->generation` 不同，wait 在轮询前便拒绝。把 reset 只当“清寄存器”而不使旧等待者失效，会在错误清理时留下悬挂完成假象。

实现 development 的 `tu_ring_init` 时，可按四个可观察点推进：先确认 reset generation，再确认 PCI Command 的 Bus Master 位，再读回 ring size，最后允许提交。`tu_ring_submit` 要先完整拒绝坏物理地址、跨页长度和 ring 重叠，随后检查当前 HEAD、写槽与内存顺序。`tu_ring_wait` 则只处理这次提交的同代 seq、设备错误和完成，不要在 wait 里偷偷完成设备本该做的复制。把 S03 代码写成“调用现有生产 `tgpuMemcpy` 再打印 PASS”会绕开本单元所有信任边界。

设备 `tu_device.c` 要保留 U01 的 PCI identity/BAR 属性以及 U02 的 BAR2 RAM backing，再增私有 ring 状态与 QEMU BH。第一步让 BAR0 的 base/size/head/tail/reset/IRQ 寄存器响应当前实例，第二步让 doorbell 严格校验后安排 BH，第三步在 BH 中执行真实 `pci_dma_read/write`，最后才发布 fence 与中断。把 `ring_head`、`last_seq` 或 `irq_status` 放在文件静态全局变量里，单卡可能过关，六卡却会相互覆盖。QOM 每卡实例是这些状态的所有者。

| 设备写入口或事件 | 正常转移 | 必须拒绝的边界 |
|---|---|---|
| RESET | 清状态、generation+1、INTx 撤下 | 未确认就复用 DMA 页 |
| BASE/SIZE/CTRL | 形成对齐且有界的环 | 已启用时改不同配置 |
| TAIL | 增加占用但不超过空位 | 倒退、超容量 |
| BAR4 doorbell | 调度 BH 看新 TAIL | 非法值/宽度或 faulted 环 |
| DMA BH | `pci_dma_read/write` 成功后退休 | BME 关闭、地址/长度越界 |
| IRQ ACK | 清设备原因并撤电平 | 只写 PLIC complete |

这组转移对应 `reference/device/tu_device.c` 的接纳、执行与完成顺序。每次失败留下可定位的 error/fault seq，设备在非法 descriptor 后停止退休更高 seq。`tests/device/stage03.c` 直接写原始 MMIO，验证设备端也执行字段和状态检查。capabilities 为 0，版本标识当前开发阶段。

## 清理不是测试末尾的形式动作

内核测试申请一页后，在统一 `done` 记录 `ring_count`，它只覆盖本轮已经设置 card 指针的环。失败可能发生在第一张卡的 ring 初始化、六卡中途 DMA、原始负例或 IRQ 检查，因而不能只 reset 最近提交的一张。每个 reset 必须确认 `RESET_GENERATION` 增一并执行 acquire；只有所有相关卡都确认后，才能释放 staging 页。如果任何一张卡确认失败，返回失败同时保留页，比让设备写回已交还分配器的物理页安全。

> **示意片段**：示意逐卡 Ring 验证各设备独立提交与完成状态。

```c
for (u32 i = 0; i < ring_count; ++i)
    if (tu_ring_reset(&tu_rings[i]) != 0)
        cleanup_ok = false;
if (!cleanup_ok) {
    tu_puts("TU S03 CLEANUP FAIL: DMA page retained\n");
    return -1;
}
if (page.cpu_addr)
    dma_free_pages(&page);
```

这段来自 `tests/kernel/stage03.c` 的统一退出路线，成功与失败都要经过它。`tu_ring_reset` 会取消 QEMU BH、清队列并去断言 INTx；当前 QEMU 的 BH/BQL 模型使 reset 确认可作为本阶段停止 DMA 的边界。不能把一次 `tu_ring_wait` 超时直接等同 reset，也不能把这段用在未建立的并发 worker 终止模型。设备固定测试也采用先逐环 reset、再释放它自己 staging 页的同一原则。

## 复现一个程序的两种拓扑

在阅读运行结果前，可以用“谁能够改变哪一个状态”反查自己的实现。CPU 只能在 descriptor 尚未交给设备前改槽；设备负责 HEAD、fault、完成 fence 和 IRQ status；ISR 只 ACK IRQ 并计数，不替设备补完成 fence。`tu_ring_wait` 是观察者，不应在循环里偷偷写 `COMPLETED_SEQ`。若这些职责交叉，单张卡的 H2D/D2H 也许仍能凑出正确字节，但 reset 和原始 MMIO 负例会把状态不一致暴露出来。

| 写入者 | 正常可写状态 | 不能代写的状态 |
|---|---|---|
| 内核提交者 | 槽、TAIL、CTRL、doorbell | HEAD、设备完成 fence |
| 设备 BH | HEAD、error/fault、completed、IRQ status | 内核自己的 `ring->tail` |
| S 态 ISR | 设备 IRQ ACK、PLIC complete、hit 计数 | DMA 字节、成功 fence |
| reset 双方 | 新 generation 的本地/设备状态 | 旧代等待目标的成功结果 |

这张表也决定了失败诊断的采样顺序：先读无副作用的状态，再考虑是否要 reset，绝不为“查原因”去读会改变 PLIC 状态的 claim。假设 descriptor 错误时出现 `HEAD=TAIL`、`fault_seq=target`、`completed<target`，这是可解释的失败而不是“环已经清空所以等一等就会成功”。若 `COMPLETED_SEQ` 已越过 target 但 generation 不符，同样必须拒绝；数值大小不能跨 reset 代际比较。`tests/device/stage03.c` 的原始写入正是从内核包装之外检查这些边界。

开发版内核实施时，先让单卡 reset/init 读回稳定，再加入一条 256 字节 H2D；接着在同一页 D2H 回读并逐字节比对，最后开启 PLIC/INTx 及六卡共享线检查。这些步骤归入同一个 U03 累计程序的完成条件。若数据正确而 ISR hit 不增，检查 `IRQ_STATUS & IRQ_ENABLE`、priority window 和 SIE；若 IRQ hit 增而数据错，检查 DMA 方向、physical address、BAR2 offset 和完成前消费顺序。完成态与中断态分别观察，最终要求两者同时成立。

### 为什么本阶段仍是内核单页 DMA

内核借 `dma_alloc_pages(0, ...)` 获得一页可提交给设备的物理 RAM，并由固定测试全程持有。U03 还没有 pin 用户页、为进程建立 GPUVA 或提供异步 stream，所以不能把 `page.phys_addr` 换成 U 态缓冲区指针。设备端即使拿到数字也不能按 CPU 虚拟地址翻译，只能通过 PCI DMA 读写受检的 guest physical RAM。单页约束使长度和页末边界可直接检查，也给 reset 后再释放的所有权证明一个明确对象。

后续若扩为多页传输，需要说明每页如何固定、每段 descriptor 如何失败回收以及部分成功如何报告；U03 当前既没有该接口，也没有其固定断言。这里的 256 字节测试和六次单字节槽复用，只证明当前页内路径、环下标复用与中断交付。即便 QEMU 的 BAR2 容量有 4 GiB，也不能把它等同无限制 DMA 长度。把支持范围写小，便于对照源码观察确切可用的边界。

[Linux DMA 指南](https://docs.kernel.org/core-api/dma-api-howto.html)区分 CPU 虚拟地址、物理地址和设备 DMA 地址，并要求考虑访问顺序与缓冲寿命。本项目借鉴地址域分离、发布/消费顺序和停止设备访问后回收的原则；当前无 IOMMU 映射接口，受检 guest 物理地址经 QEMU PCI DMA 使用，不能把这一路径等同 Linux `dma_map_*` 或通用缓存一致性保证。[AMDGPU 核心设施](https://docs.kernel.org/gpu/amdgpu/driver-core.html)可对照 ring、doorbell、fence 概念，但这里描述符在本卡 VRAM、仅单页 DMA 且 wait 有界轮询，不实现 AMDGPU 调度器或用户 Task 唤醒。

在本项目 fork 的 Ubuntu 24.04 环境中，从仓库根目录分别运行一张卡和六张卡；两次选择同一个 `UNIT=03` 累计程序，设备数量不同。`PROFILE=reference` 运行已实现的对照模块；`PROFILE=development` 须完成 U01/U02 前驱及本章 TODO，未完成时保持非零失败。设备源码以 `TU_STAGE=3` 编译本阶段子集，外层 `UNIT=03` 选择累计程序。

```bash
make -C examples/tutorial run UNIT=03 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=03 PROFILE=development DEVICES=6
```

guest 串口需要依次给出 S00–S03 四个 `TU STAGE PASS stage=NN`，还应有 `TU DEVICE S03 CHECK faults, IRQ mask and shared line` 与 `TU S03 CHECK cards=N ring DMA fence INTx`。外层运行器再核对卡数、BDF、BAR2 及本轮标记顺序；不能只看到 BUILD PASS 就说中断到达。若只在六卡失败，先看 card-local 数据模式、高位 BAR2 和共享 IRQ15；若单卡都失败，先看最早的 `irq-init/ring-init/submit/wait/data` 诊断，而不是先调大等待预算。

| 最早诊断 | 先查状态 | 不应立即假定 |
|---|---|---|
| `ring-init card=N` | reset generation、ECAM/BME、size | DMA 数据错 |
| `submit card=N` | ring 占用、物理页、VRAM offset | QEMU 已执行命令 |
| `wait card=N seq=...` | error、fault_seq、completed | 只有 ISR 延迟 |
| `data card=N index=J` | H2D/D2H 方向、逐卡 backing | PLIC priority 错 |
| `irq-count` | IRQ status/mask、priority/pending/enable | DMA 没有搬数据 |
| `device-matrix` | 对应原始 MMIO 负例 | 正向路径也必然错 |

U03 的单/六卡累计运行以 S00–S03 标记、逐卡 DMA 数据、完成 fence 和 INTx 为验收结果。内核在 reset 后确认环与 DMA 静止，再释放 staging 页，避免旧设备访问命中新所有者。记录当次串口、源码指纹和设备数，可将通过标记绑定到实际构建；[U04](04-rv32-simt.md) 接着在同一 DMA、ring 和完成链上上传 RV32 指令，并增加受限 DISPATCH。
