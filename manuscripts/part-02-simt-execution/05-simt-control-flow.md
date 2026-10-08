# U05：一个软件 warp 怎样走过分歧、汇合与有限循环

> 本页 `tu-source mode=replace` 保留 U05 分歧与汇合执行器的历史完整文件片段，按 `part` 重放本章程序；现行参考实现以 `examples/tutorial/reference/` 为准。

## 本单元新增的可执行事实

U04 的设备解释器已经能以同一个 PC 对 32 个 lane 执行无条件整数指令，并通过真实 PCI DMA 上传程序、参数和数据，再由 fence、INTx 与 D2H 结果确认完成。U05 在这条累计构建链上增加条件分支与每 lane 的活跃路径状态，形成一份新的 RV64 固件和 `tu-device` 二进制。目标是让奇偶 lane 走不同代码、在前向汇合处重新形成完整 32-lane mask，还能在有限循环中各自迭代不同次数；早退出 lane 不应使仍活跃的其它 lane 提前结束。

这里的 lane 是软件 warp 中一个拥有私有 RV32 寄存器的执行位置，活跃 mask 指示当前指令作用的 lane，PC 指向其待执行指令的 VRAM offset。U04 的公共 PC 适用于所有 lane 同步前进；U05 保存分歧路径的下一 PC，按最小 PC 分组取指，只更新当前 mask，并在前向汇合处恢复完整 mask。固定奇偶和循环程序分别检查路径选择、早退与汇合，故障路径不得推进成功 fence。

| 前驱继续保留 | U05 新增 | 固定验证 |
|---|---|---|
| U03 ring/DMA/fence/INTx | 分支后的路径活跃集合 | 数值、fault、IRQ |
| U04 RV32 寄存器/LW/SW | 每 lane PC 与已退出状态 | lane0 早退后其它 lane 继续 |
| U04 32-lane 固定几何 | 六种 RV32 branch 比较 | signed/unsigned 差异 |
| 独立 UNIT=04 镜像预算 128 | UNIT=05 累计镜像所有 DISPATCH 有界 4096 issue | 无界循环故障 |
| U04 `CAPS=0` | BAR0 私有统计字 | split 与前向汇合证据 |

本单元新增受检的控制流子集；grid 固定为 1×1×1、block 为 32×1×1、shared 为 0。CTA 共享存储、浮点、scoreboard、用户流与 GPUVA 分别由后续单元接入；本章执行器按软件最小 PC 顺序运行。`examples/tutorial/development` 须逐层完成 U01–U04 前驱及本章模块，再运行同一累计程序。该程序可分别配置一张或六张卡，设备数只改变拓扑。

## 从 U04 产物精确增加活跃路径与统计字段

本页给出 `examples/tutorial/development/device/tu_simt.h` 的一段完整文件、`device/tu_device.c` 的十段完整文件，以及 `device/tu_simt.c` 的六段完整文件；同一路径片段按编号拼接后覆盖该文件。U05 没有新内核提交格式，U04 的 `dispatch.c`、U03 的 DMA ring 继续沿用；控制流是设备解释器内部的状态变化。`support/tu_device_abi.h` 已由本项目作为跨 RVOS/QEMU 的只读私有寄存器表提供，使用其中三个 U05 offset 即可，不要在两侧另外复制魔数。先给 `tu_simt.h` 的局部统计结构加两字段，使设备 reset/本次 DISPATCH 清零时有明确对象。

<!-- tu-source unit=05 path=device/tu_simt.h mode=replace part=1/1 -->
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
} TuSimtStats;

/* U04 runs one uniform-PC 32-lane warp. A fault may leave earlier stores,
 * but the caller must never publish a success fence after false. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats);

#endif
```
<!-- /tu-source -->

`TuSimtStats` 把本次 DISPATCH 的分歧次数、分歧后全 mask issue 次数和总 issue 次数放在同一状态对象中。执行入口接收 VRAM、命令和这块统计对象，失败返回 `false`，由设备 ring 决定故障和完成序号。这里仍只有软件解释器接口，没有新增 descriptor 字段或用户态提交路径。该完整头文件保留了 U04 的执行函数声明，因此可直接覆盖前驱同名文件。

`splits` 在一次 branch issue 中同时出现 taken 与 not-taken lane 时增长；单一路径 branch 保持计数不变。`full_mask_after_split` 在此前已分歧、当前 issue 恢复原始 32-lane 全 mask 时增长，记录模型观察到的汇合。`issues` 统计软件模型的指令分组。三个字段都属于每卡设备对象中的当前 dispatch，不能作为跨卡静态累计值。

同一设备源 `tu_device.c` 只增加头文件和 BAR0 三个只读 u32 回值，不改 U04 的成功/失败分支。U04 已经在每次 DISPATCH 与 reset 时清零整块 `simt_stats`，所以 U05 不需要再造一个“旧统计数据”清理路径。固定测试在对应 fence 成功后读取三个地址；没有这一步，数值可能来自尚未完成或下一次 dispatch。

`examples/tutorial/development/device/tu_device.c` 共十段，拼接后保留原设备路径并加入本章控制流状态。

<!-- tu-source unit=05 path=device/tu_device.c mode=replace part=1/10 -->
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

`TuDeviceState` 每张 PCI 卡各自保存 ring、IRQ、VRAM 指针与一块 `simt_stats`，不会把不同卡的计数混在一起。BAR0、BAR2、BAR4 的大小分别约束控制寄存器、VRAM 和 doorbell 区域；DMA 暂存页固定为 4 KiB。`tu_simt.h` 和只读设备寄存器表在这里被引用，后续读函数才会把三个统计字段映射到 BAR0。设备实例的私有状态不是共享的全局计数器。

<!-- tu-source unit=05 path=device/tu_device.c mode=replace part=2/10 -->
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

`tu_update_intx` 仅在已锁存的 IRQ 位与使能位相交时拉起 PCI INTx，ACK 或屏蔽后会重新计算电平。`tu_fault` 累加错误位、写入本次故障序号并停止 ring，再置错误 IRQ；此阶段并未承诺后续故障保留第一个序号。`tu_ring_configured` 同时检查使能、幂二容量、descriptor 对齐和 ring 在 BAR2 内的范围。三个条件分别决定中断可见性、错误停机和能否读取命令。

<!-- tu-source unit=05 path=device/tu_device.c mode=replace part=3/10 -->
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

`tu_dma_command` 从 descriptor 取 guest 地址、VRAM offset、字节数和方向位，并在访问前验证版本、序号、页边界、BAR2 范围及 PCI bus-master 许可。合法 H2D 由 `pci_dma_read` 进入 4 KiB 暂存页再写 VRAM；D2H 先拷 VRAM 到该页，再由 `pci_dma_write` 写 guest。`MEMTX_OK` 才使调用者把命令视为成功，坏范围或总线事务失败都返回 `false`。末尾的 ring 入口还会阻止在已故障或配置失效时继续取 descriptor。

<!-- tu-source unit=05 path=device/tu_device.c mode=replace part=4/10 -->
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

`tu_ring_tick` 按 head/tail 顺序从 BAR2 复制 descriptor，先推进 head，再验证版本和递增序号。DISPATCH 前清零本次 `simt_stats`，随后让解释器执行；失败记录 KERNEL_FAULT 并直接退出，不能更新成功 fence。DMA 路径使用前段校验及 PCI 传输，未知 opcode 走 INVALID_CMD。仅成功命令更新 `last_seq`、`completed_seq` 与 IRQ，因此三个统计寄存器应在对应 fence 后读取。

<!-- tu-source unit=05 path=device/tu_device.c mode=replace part=5/10 -->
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

`tu_reset` 先取消已排入 QEMU bottom half 的 ring 工作，再清空 ring 配置、序号、错误和 IRQ 状态。整个 `simt_stats` 同时归零，使新代 BAR0 统计从零开始。`reset_generation` 增一供 guest 区分设备代际，最后重算并撤销旧 INTx；VRAM 已写内容继续保留，直至明确覆盖或释放。

<!-- tu-source unit=05 path=device/tu_device.c mode=replace part=6/10 -->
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
    default:
        return 0;
    }
```
<!-- /tu-source -->

`tu_control_read` 把 BAR0 地址映射到设备身份、ring、IRQ、错误及完成/故障序号的当前字段。三个 U05 私有地址分别只读返回 `splits`、`full_mask_after_split` 和 `issues`，不置生产 capability 位。未知读地址返回零；命令结果须由完成/故障序号与 IRQ 联合判定。各读数来自当前卡的 `simt_stats` 而非全局静态变量。

<!-- tu-source unit=05 path=device/tu_device.c mode=replace part=7/10 -->
```c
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

`tu_control_write` 对 RESET、IRQ_ENABLE 和 IRQ_ACK 分别处理设备代际及中断电平，写 ACK 只清指定锁存位。ring base 在启用后若被改动，会记 RING_FAULT，避免消费者读到半途换址的 descriptor。低、高 32 位写入保持另一半地址不变，后续 ring 配置校验仍负责完整范围。该写路径没有允许 guest 写 U05 的三个统计寄存器。

<!-- tu-source unit=05 path=device/tu_device.c mode=replace part=8/10 -->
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

`RING_TAIL` 写入先核对 ring 已配置、现有待处理数和新增数量均在容量内，拒绝跳跃或倒退的不合理序号。已启用 ring 的控制字不能被任意改写；未知 BAR0 写入则记 INVALID_CMD。BAR4 doorbell 只接受 offset0 的 32 位数值1，在 ring 正常且未 fault 时安排 bottom half。`MemoryRegionOps` 把 BAR0 访问宽度限制为 4 字节，避免不同宽度读写绕过这些条件。

<!-- tu-source unit=05 path=device/tu_device.c mode=replace part=9/10 -->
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

`tu_doorbell_ops` 将 BAR4 的写动作接到前段 doorbell 检查，空读固定返回零，访问宽度仍是 4 字节。`tu_device_realize` 注册 BAR0 控制区、稀疏 4 GiB BAR2 RAM 和 BAR4 doorbell，取得 VRAM 指针后创建 ring bottom half。BAR2 RAM 初始化失败会通过 `errp` 返回，不能继续发布一个无 VRAM 的卡。设备退出取消并删除 bottom half，随后撤销 INTx，防止已销毁对象再被异步回调使用。

<!-- tu-source unit=05 path=device/tu_device.c mode=replace part=10/10 -->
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

`tu_device_class_init` 把 PCI realize/exit 回调、vendor/device ID 和 3D display 类别绑定到这个 QOM 设备类。`TypeInfo` 规定实例大小和 PCIe 接口，`type_init` 在 QEMU 启动时注册 `tu-device` 类型。MMIO、ring 和 SIMT 状态随每个实例创建，六卡各自拥有独立对象。十个相邻片段按编号组成同一 `tu_device.c` 文件。

这些 offset 位于 BAR0 既有 1 MiB 窗口，只读计数保持私有观察用途。未知寄存器写入返回设备错误，split/full/issue 只由解释器事件更新。固定测试联合核对 counter、逐 lane 结果、faultseq 与 IRQ。每张 QOM 卡独立保存 `simt_stats`，六卡同 offset 的 MMIO 读取各自对应本卡执行。

## 把单公共 PC 改成真实同 PC 活跃组

下面六段按编号拼接为完整的 `examples/tutorial/development/device/tu_simt.c`，覆盖 U04 同名文件。完整源码也展示了前驱已有的小端字读写和 LW/SW 范围检查，读者不必从其它文件补齐未展示的函数。U05 的变化集中在每 lane PC、活跃组调度、B-type 解码与局部 EBREAK。它实现单 warp 的软件路径顺序，不能由代码形状推导 NVIDIA、AMD 或 Intel 的硬件重汇合时序。

<!-- tu-source unit=05 path=device/tu_simt.c mode=replace part=1/6 -->
```c
#include "qemu/osdep.h"
#include "tu_simt.h"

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

`TuWarp` 保留每个 lane 的 32 个寄存器、独立 PC 和活跃位图；U05 仍只建立一个 warp。字读写明确使用 VRAM 小端字节顺序，`tu_sext` 为立即数恢复符号位。`tu_word_in_vram` 同时检查四字节对齐和访问不越过 VRAM 尾端，供取指与 LW/SW 共用。六段拼接后构成完整 `tu_simt.c`，其中也保留了前驱的数据访问函数。

<!-- tu-source unit=05 path=device/tu_simt.c mode=replace part=2/6 -->
```c

/* Issue the minimum active PC group once, with private registers per lane.
 * A bad lane may leave earlier stores visible, but never a done fence. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats)
{
    TuWarp warps[TU_WARPS] = {0};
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
    if (command->block_dim[0] != TU_LANES || command->shared_mem_size)
        return false;
    warp_count = 1;
    for (uint32_t warp = 0; warp < warp_count; ++warp) {
        warps[warp].live_mask = UINT32_MAX;
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            warps[warp].pc[lane] = (uint32_t)command->kernel_addr;
            warps[warp].regs[lane][10] = (uint32_t)command->kernel_args;
        }
    }

    for (uint32_t step = 0; step < budget; ++step) {
        uint32_t ins, opcode, rd, rs1, rs2, funct3, funct7, next_pc;
        uint32_t pc = UINT32_MAX, issue_mask = 0;
        uint32_t imm = 0;
        uint32_t selected = warp_count, ready_mask = 0;
        TuWarp *warp;

        for (uint32_t attempt = 0; attempt < warp_count; ++attempt) {
            uint32_t candidate = (next_warp + attempt) % warp_count;
            uint32_t ready = warps[candidate].live_mask;
            if (ready) {
                selected = candidate;
                ready_mask = ready;
                break;
            }
        }
        if (selected == warp_count) {
            for (uint32_t peer = 0; peer < warp_count; ++peer) {
                if (warps[peer].live_mask)
                    return false;
            }
```
<!-- /tu-source -->

`tu_simt_execute` 先验证 DISPATCH 的版本、opcode、地址对齐和固定 grid/block 几何，再把 32 lane 的 PC 指向代码、x10 指向参数表。预算在 U05 累计镜像中为 4096 次 issue，独立 U04 镜像仍使用原先较小限制。`split_seen` 跟踪先前分歧，`warp_count=1` 保留 U05 单 warp 范围。若所有活跃位清零，循环才返回成功；单个 lane 退出不会提前结束整条命令。

新增 4096 次 issue 预算属于整份 U05 累计镜像，连前驱 U04 固定程序也受它约束；独立 U04 镜像原 128 次规则不回写。寄存器仍是每 lane 私有、按 32 位位型运算；后续分歧不能通过直接让 lane0 跑完整程序来代替。这些控制流状态不改变共享 descriptor 的几何或 PCI DMA 路径.

<!-- tu-source unit=05 path=device/tu_simt.c mode=replace part=3/6 -->
```c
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
            return false;
```
<!-- /tu-source -->

`ready_mask` 只包含尚未退出的 lane，解释器从中找数值最小的 PC 并形成同 PC 的 `issue_mask`。取指前检验地址，成功 issue 增加统计；已有分歧后再次出现完整 mask 才累加汇合观察值。`EBREAK` 只清当前组的活跃位，其余路径继续。LW/SW、整数运算和 CSR 编码先作类型检查，未实现的 U06 custom opcode 在这里明确拒绝。

初始化时全部 32 lane 活跃，PC 指向上传的代码，x10 指向参数表；分支可把下一 PC 分开。每次 issue 选择活跃 lane 中最小的 PC 并组成同 PC mask，取指和 decode 做一次。只有全部原参与 lane 已退出才返回成功；预算耗尽而仍有活跃 lane 则返回故障，保证 QEMU BH 有界退出。

<!-- tu-source unit=05 path=device/tu_simt.c mode=replace part=4/6 -->
```c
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
```
<!-- /tu-source -->

`B-type` 的立即数按 RV32 分散位恢复符号扩展，只接受六种比较 funct3；JAL 另行校验目标四字节对齐。每个 lane 只在自己的活跃组内读取寄存器并执行，不会替未选 lane 改 PC。此段开始进入逐 lane LW/SW，访问地址先经同一个 VRAM 范围函数检查。非法指令或地址返回失败，上一 lane 已完成的写入不被伪装成事务回滚。

EBREAK 只清当前 issue mask 的活跃位，下一轮继续处理其他 PC 的 lane。分歧之后若一次 issue mask 重新达到原始全 32 lane，才给 FULL_MASK_AFTER_SPLIT 加一。B-type immediate 按 RV32 散布位还原，六种合法 funct3 分别由后续比较处理；非法 funct3 在状态修改之前失败。U05 的指令集合以整数控制流和访存为边界，custom-1 在此返回非法指令；[U06](06-cta-shared-barrier.md) 再加入共享内存与屏障语义。

<!-- tu-source unit=05 path=device/tu_simt.c mode=replace part=5/6 -->
```c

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
                value = lane;
                break;
            }
            if (opcode != 0x23U && opcode != 0x63U &&
                !(opcode == 0x2bU && funct3 == 2U) && rd != 0U)
                r[rd] = value;
            r[0] = 0U;
            if (opcode != 0x63U)
                warp->pc[lane] = next_pc;
        }
```
<!-- /tu-source -->

逐 lane 执行时，SW 只写当前 lane 算出的 VRAM 地址，ALU 和 CSR 结果也只回写其私有寄存器。BEQ/BNE、带符号与无符号比较分别计算 taken；taken PC 要通过对齐检查，未 taken 走 `pc+4`。x0 每轮强制为零，未被选中的 lane 仍保留自己的 PC 和寄存器。若后续 lane 触发故障，先前 SW 可见，但设备 ring 不得发布成功完成序号。

执行循环只遍历当前 issue mask 对应的 lane，未被选中的寄存器与 PC 保持原值。BEQ/BNE 与 signed BLT/BGE、unsigned BLTU/BGEU 分别用正确比较口径，特别是负数位型不能共用一个宿主比较。taken 的新 PC 用当前 PC 加 B-type 偏移并验四字节对齐，fallthrough 走 PC+4。某 lane 的访问或目标错误可留下先前 SW，但整个命令不得发布成功 fence。

<!-- tu-source unit=05 path=device/tu_simt.c mode=replace part=6/6 -->
```c
        if (taken_seen && not_taken_seen) {
            stats->splits++;
            split_seen[selected] = true;
        }
    }
    for (uint32_t warp = 0; warp < warp_count; ++warp) {
        if (warps[warp].live_mask)
            return false;
    }
    return true;
}
```
<!-- /tu-source -->

同一次 issue 同时出现 taken 和 not-taken 才增加 `splits` 并记下本 Warp 曾经分歧。预算耗尽后仍有活跃 lane 时返回失败，全部 lane 经局部 EBREAK 退出后才返回 `true`。设备 ring 只在 `true` 后更新完成序号与 KERNEL_DONE；这些 BAR0 计数描述软件调度器的分支与 issue 状态。

非 branch 指令在本组 lane 执行后写同一个下一 PC；branch 则已经为各 lane 分别写 taken/fallthrough 地址。一次 issue 中两种结果都出现才累计 SPLITS，并记住后续可观察全 mask 的前置条件。循环退出时再查所有活跃位为零，否则是预算耗尽而非成功。解释器仍只返回 bool，故障 seq、sticky error 与中断由上一单元的设备 ring 统一维护。

## 源码入口与两份真正执行的 RV32 程序

固定入口 `tests/units/u05.c:tu_test_unit05` 由 `support/tu_main.c` 在 S00–S04 均返回 0 后调用。`control_flow.S` 与 `branch_probe.S` 编成 RV32I+Zicsr ELF32，构建器抽取 `.text` 并嵌入 RV64 内核只读对象。U05 通过 `tu_dispatch_upload` 将字节以 PCI DMA 送入各卡 BAR2，再由 `tu_dispatch_launch` 提交 DISPATCH。设备端 `tu_simt.c` 执行分支并写出结果，guest C 负责 D2H 后比较目标数组。

> **示意片段**：说明 U05 入口按阶段启用分歧与汇合两份 RV32 程序。

```c
#if TU_STAGE >= 5
status = tu_test_unit05();
if (status) {
    tu_puts("TU UNIT FAIL unit=05\n");
    goto halt;
}
tu_puts("TU UNIT PASS unit=05\n");
#endif
```

这是 `support/tu_main.c` 的 U05 累计入口；原 `TU STAGE PASS stage=00..04` 标记保留，新增单元的结果使用 `TU UNIT PASS/FAIL unit=05`。测试返回非零就进入统一停驻，不会为了生成标记偷偷调用生产 GPGPU 驱动。运行器必须核对 S00–S04 前驱顺序和 U05 新标记，而不是只搜索 `unit=05` 这串文本。后续单元若继续累计，也应保持相同的前驱门禁，而不是把 U05 单独抽成不依赖 U03 DMA 的主机算法。

两份 RV32 程序各自定义 `_start`，分别生成上传的指令字。`a0` 初始是 BAR2 中参数表的相对 offset；`csrrs ...,mhartid,x0` 在本设备模型里返回 lane 0..31。程序使用 U04 已有 LW/SW、ADDI/ANDI/SLLI/ADD/JAL/EBREAK，再增加 U05 所需 branch。设备按实际 opcode 解码，第二份比较程序与坏编码负例共同检查该路径。

| 本卡 BAR2 offset | 内容 | 由谁使用 |
|---:|---|---|
| `0x80000` | `control_flow` 指令字 | 设备取指 |
| `0x81000` | 输入/输出两个 offset | 每 lane 初始 `a0` |
| `0x82000` / `0x83000` | A / C 各 32 个 u32 | RV32 LW/SW |
| `0x84000` | `branch_probe` 指令字 | 六比较测试 |
| `0x85000` / `0x86000` | probe 参数/输出 | bias 与结果 |
| `0x87000` | 每轮坏指令字 | 设备 fault 测试 |

这些值都是同一卡 BAR2 内部偏移，避开 `0x10000` 的 U03 命令环，也落在 U02 当前 CPU 已映射的首 16 MiB。正向代码与数组经 H2D/D2H PCI DMA 搬运；负例在已上传代码区直接注入坏指令，专门检查设备拒绝。每卡偏移相同但 backing 独立，因此六卡按 ordinal 加不同输入基数发现错误别名。descriptor 的 `kernel_addr` 在 DISPATCH opcode 下表示代码 VRAM offset，在 DMA opcode 下表示 guest 物理地址。

## 控制流状态：谁还活着，谁待在哪个 PC

条件 branch 对当前活跃组的每个 lane 独立比较寄存器，taken 与 fallthrough lane 得到不同的下一 PC。解释器保留每 lane PC 和退出状态，下一轮选择仍活跃 lane 中数值最小的 PC，把同 PC 的 lane 组成当前 mask，统一取指、解码一次，再只对该 mask 执行。`EBREAK` 只退出当前 mask，不能在第一个 lane 到达时直接返回整个 dispatch 成功。只有所有 lane 都退出，命令才可发布成功 fence 和 KERNEL_DONE；坏编码、越界或预算耗尽则必须走 KERNEL_FAULT。

```text
while (there is an active lane):
    pc = min(next_pc[lane] for active lanes)
    mask = lanes where active && next_pc[lane] == pc
    ins = load_and_decode_one_rv32_word(pc)
    execute ins once for every lane in mask
    update each selected lane's next_pc or mark it exited
```

这段给出本项目的路径调度不变量：取指和 decode 对同 PC 的一组做一次，lane 私有寄存器各自更新。最小 PC 决定软件模型的路径推进顺序。某 lane 若先到前向汇合点，就等待低 PC 路径完成；两边回到同一 PC 时，当前 mask 重新包含全部活跃 lane。实际设备源码还在这套调度外执行地址、编码与预算检查。

独立 `UNIT=04` 镜像以 `TU_STAGE=4` 编译解释器，保持 128 步预算；`UNIT=05` 累计镜像以 `TU_STAGE=5` 编译，同镜像中的所有 DISPATCH（包括先跑的 U04 固定程序）都使用 4096 次有界 issue 预算。这个界限让 `jal x0,0` 或循环条件编码错误有界返回 KERNEL_FAULT。一次 issue 指一个 PC 与一组活跃 lane 的指令执行；`ISSUES` 计数核对模型取指分组。预算耗尽留下 fault seq 且不推进成功 fence，已写过的 VRAM 内容可部分保留。

### 用三组 PC 推演一次前向汇合

假设奇 lane 走较低地址的 fallthrough，偶 lane 跳到更高地址 `.Leven`。奇组执行加 11 后用 JAL 把下一 PC 设成更后面的 `.Lparity_join`；此时偶组的 `.Leven` PC 比汇合点小，最小 PC 规则先处理偶组。偶组内部再被 `lane&3` 分成两路；两路完成以后，其待执行 PC 都到 `.Lparity_join`。在没有 lane 退出的这一刻，32 个 lane 的 PC 相同，当前 mask 可以重新成为 `0xffffffff`，而不是先到者独自越过汇合点。

```text
初始           32 lane: PC=P, live=0xffffffff
奇偶 branch    odd: P+4; even: .Leven
odd JAL 后     odd: .Lparity_join; even: .Leven
even 内嵌后    even 的两组逐次推进到 .Lparity_join
汇合处         32 lane: PC=.Lparity_join, mask=0xffffffff
```

当前程序使用前向地址关系：按最小 PC 调度使较低地址的未完路径先推进，直到它们与已等待组共享一个 PC。设备统计只在曾发生 split 之后观察到完整原始 mask 才增加 `FULL_MASK_AFTER_SPLIT`。若实现只会选第一组并丢弃另一组，数值、统计和完成三重断言都会失败。若实现把每个 lane 从头到尾独立跑完，即使 C 数值碰巧正确，也不符合“一次当前 mask 取指/解码”的源设计。

U05 的比较与算术仍遵守 RV32 位型：寄存器为 32 位，ADDI 的 12 位 immediate 要符号扩展，branch 的 B-type immediate 要按其散布位重组再符号扩展为 13 位。`BLT/BGE` 把两端按有符号 32 位解释，`BLTU/BGEU` 按无符号解释；不能用同一宿主比较表达式处理四种。branch taken 后目标以当前 PC 加偏移计算，必须四字节对齐并落在取指允许的显存范围；not-taken 则取 `PC+4`。坏 funct3 应在修改任一 lane PC 前拒绝，避免错误程序部分推进后误入成功 EBREAK。

```c
imm = tu_sext(((ins >> 31) << 12) |
              (((ins >> 7) & 1U) << 11) |
              (((ins >> 25) & 0x3fU) << 5) |
              (((ins >> 8) & 0xfU) << 1), 13U);
```

这段是 `reference/device/tu_simt.c` 的 B-type immediate 还原式，低位恒为零；`tu_sext` 在 32 位位型上做符号扩展。固定坏指令 `0x00000163` 的 BEQ 为所有 lane taken，目标 `PC+2`，因当前设备只接受 32 位未压缩指令而必须 fault。若不检查目标对齐，解释器下一轮可能从半个指令位置读取随机字节，故障点会晚于真正原因。正常前向 branch 与后向有限循环都复用这条公式，不能为了让测试通过对某个 label 特判。

### 活跃 mask、退出与 32 位移位的边界

32-lane warp 的完整参与者 mask 是 `0xffffffff`，不能在 C 中写 `(1U<<32)-1`，因为左移等于类型宽度未定义。每个 lane 的 bit 用 `1U<<lane`，其中 lane 只取 0..31；退役时清对应 bit，直到 live_mask 为零才允许 `tu_simt_execute` 返回 true。`EBREAK` 不改已退出 lane 的寄存器或 PC，也不再让它参与后续最小 PC 选择。这样 lane0 提前结束后，其他 31 个 lane 仍需完成尾部 SW，固定测试的 `+1` 差异会观察到。

| 活跃状态 | 当前指令处理 | 完成语义 |
|---|---|---|
| 32 lane 同 PC | 一次 decode，mask 全开 | 尚未结束 |
| 奇偶两个 PC | 先执行较小 PC 组 | 保留另一组 |
| lane0 到 EBREAK | 只清 bit0 | 其它 lane 继续 |
| 最后一个活跃组 EBREAK | live mask 归零 | 可返回 success |
| 任一组 fault | 停止 dispatch | 不发布完成 fence |

这张表将“路径暂停”“局部退出”和“全 warp 成功”分开。若某一组在循环内多次回到低 PC，另一组可能暂时等待较高 PC，但预算保证这种等待有界；本阶段不保证公平并行调度或硬件延迟。若一个坏 lane 在其它 lane 写 VRAM 之后才 fault，部分写可以保留；成功 fence 仍必须保持旧值，调用者才能把结果视为失败。正是这种非事务性边界，要求失败后 reset 确认再释放 DMA staging 页。

## 正向程序让分歧、嵌套和早退都影响结果

`control_flow.S` 先从参数表取 A/C 偏移，用 `mhartid` 计算每 lane 的四字节元素位置，并读取自己的 A 值。第一层以 lane 奇偶分支：奇 lane 加 11，偶 lane 加 3；偶路径内部再以 `lane&3` 分支，四的倍数额外加 7，其余偶 lane 额外加 5。两层前向路径最终到同一标签，再进入 `(lane&3)+1` 次的有限循环，每次加 2。它先把中间值 SW 到 C，然后 lane0 经较低 PC 的 EBREAK 退出，其他 lane 再加 1 并第二次 SW；早退出错误会使非零 lane 留在旧值。

> **示意片段**：示意 SIMT 分支条件如何分成活跃 lane 掩码。

```asm
andi t3, t0, 1
beq  t3, x0, .Leven
addi t2, t2, 11
jal  x0, .Lparity_join
.Leven:
addi t2, t2, 3
andi t3, t0, 3
beq  t3, x0, .Lmultiple_four
addi t2, t2, 5
jal  x0, .Lnested_join
.Lmultiple_four:
addi t2, t2, 7
```

这段来自 `tests/gpu/control_flow.S` 的两层前向分支，第二层只在偶 lane 路径上出现，故不是两个互不相干的 if。奇 lane 跳到 `.Lparity_join`，偶 lane 在内部再次拆分后落到同一汇合点；完整程序还含有限循环与早退出尾部。条件跳转的 immediate 是相对当前指令 PC 的 RV32 B-type 编码，设备需独立检查目标对齐与代码范围。程序一旦成功执行，BAR0 的私有 `FULL_MASK_AFTER_SPLIT` 应在构造的前向汇合处大于零。

固定测试对每卡跑两轮，A 值是 `ordinal*1000 + round*137 + lane*9`，C 先被设为 `0xdeadbeef`。输出公式是 `A + (odd?11:3+(lane%4==0?7:5)) + 2*((lane&3)+1) + (lane!=0)`，按 u32 运算；全部 32 项都要由 D2H 读回比较。ordinal 和 round 改变基数，lane 改变输入、分支与循环次数，不能用一个常数填满结果。lane0 的最后一项没有 `+1`，其余 lane 有，明确区分“局部 EBREAK”与“整个 warp 提前返回”。

| card/round/lane | A | 路径增量 | 循环与尾部 | 预期 C |
|---|---:|---:|---:|---:|
| 0/1/0 | 137 | 3+7 | 2+0 | 149 |
| 0/1/1 | 146 | 11 | 4+1 | 162 |
| 0/1/2 | 155 | 3+5 | 6+1 | 170 |
| 5/2/31 | 5553 | 11 | 8+1 | 5573 |

表中的 lane31 A 可由 `5000+274+279=5553` 直接复核，其它行也按同一公式计算。固定代码比较每轮每张卡全部 32 项；表中四项帮助定位数值不符。若第一层 parity 写反，lane1 与 lane2 的差异会变；若循环次数全当 1，lane3/31 会错；若 EBREAK 把整个 warp 当成功，非零 lane 尾部少 1。多个条件分别影响结果，使同一个 PASS 有明确的因果覆盖。

## 第二程序把六种 branch 比较分开

`branch_probe.S` 以 `t3=lane-16` 生成正负边界，逐一执行 BEQ、BNE、BLT、BGE、BLTU、BGEU。后四者使用同一 `t3` 却按 signed 或 unsigned 比较：lane0..15 的 `t3` 在 signed 视角为负数，在 unsigned 视角接近 `2^32`。每条 taken 路径给输出累加不同权重 1、2、4、8、16、32，最后再加参数表中的 per-card/per-round bias。这样任何一类 branch 被误解成另一类，至少一个 lane 的输出会不同。

| lane 范围 | BEQ/BNE | BLT/BGE | BLTU/BGEU | flag 总和 |
|---|---|---|---|---:|
| lane 0 | 1 / 0 | 4 / 0 | 0 / 32 | 37 |
| lane 1..15 | 0 / 2 | 4 / 0 | 0 / 32 | 38 |
| lane 16..31 | 0 / 2 | 0 / 8 | 16 / 0 | 26 |

实际输出还要加 `bias=ordinal*4096 + round*101`，故单卡两轮与六卡不同 ordinal 都不会被同一常数蒙混。表中的比较权重来自真实 RV32 `branch_probe.S`，不由 host 在设备执行路径上直接填 C；host 只在 D2H 后计算预期。`BLTU` 对负数位型的比较结果正好与 `BLT` 不同，是此程序最重要的 signed/unsigned 证据。它与第一程序共用同一 U03 ring、DMA 与 U05 分组解释器，仍是一份 U05 累计程序中的两段固定 GPU 代码。

## 私有统计、fence 与 IRQ 各证明一层

`support/tu_device_abi.h` 在 BAR0 现有 1 MiB 内保留三个只读 u32 字：`0xF0000` 为 SPLITS，`0xF0004` 为 FULL_MASK_AFTER_SPLIT，`0xF0008` 为 ISSUES。它们在每次 DISPATCH 和设备 reset 时清零，是 U05 私有观察口，不设置生产 capability 位。内核在 control-flow dispatch 成功 fence 后、下一次 DISPATCH 前读取三项，要求都大于零；probe 至少要求 SPLITS 与 ISSUES 大于零。若过早读取，可能拿到上一次程序的值；若等第二程序执行后再读，第一程序的前向汇合证据会被覆盖。

```c
mmio_acquire();
if (!*tu_u05_reg(ring, TU_REG_SIMT_SPLITS) ||
    !*tu_u05_reg(ring, TU_REG_SIMT_FULL_MASK_AFTER_SPLIT) ||
    !*tu_u05_reg(ring, TU_REG_SIMT_ISSUES))
    return -1;
```

这是 `tests/units/u05.c` 在第一程序之后的统计断言，读回之前已等对应 seq 的成功 fence。SPLITS>0 说明模型至少区分过不同下一 PC，FULL_MASK_AFTER_SPLIT>0 说明构造的前向路径再次形成原始 32-lane mask，ISSUES>0 说明确实发生取指分组。三项不能替代逐项结果；一个错误解释器也可能把计数加对却把 C 写错。统计口不度量硬件并行性或收益，单次计数不应被换算成 NVIDIA SM occupancy。

每卡正向开始前，测试 ACK 代码上传的 DMA_DONE，只 enable KERNEL_DONE|ERROR，然后记 ISR hit。两轮 control-flow 与 probe 均经真实 DISPATCH，最后要求该卡 hit 增长；这样不能把先前代码 H2D 的 DMA 中断当作 kernel 完成。即使有 IRQ hit，仍要要求同代成功 fence、32 项结果和统计项；INTx、fence、数值分别来自不同层。U05 仍沿用 U03 的有界轮询 wait 与 S 态 ISR，不是已实现用户 Task 睡眠/唤醒。

## 四种错误程序不能推进成功 fence

固定负例把四个真实 RV32 指令字依次经 H2D 上传到 `0x87000`，再提交格式合法的 DISPATCH。两条 branch 使用未定义的 funct3=2/3；一条 `BEQ x0,x0,+2` 必然 taken 但目标未按四字节对齐；最后 `JAL x0,0` 由 U05 的 4096 issue 上限终止。每例先记成功 `COMPLETED_SEQ`，随后要求 `GPGPU_ERR_KERNEL_FAULT`、`FAULT_SEQ` 等于本次 seq、完成值保持、`tu_ring_wait` 非零。负例由 ring 接纳合法 descriptor 后进入设备解释器，再由设备发布故障。

| 坏指令字 | 失败原因 | 预期设备结果 |
|---:|---|---|
| `0x00002063` | branch funct3=2 | KERNEL_FAULT，不完成 |
| `0x00003063` | branch funct3=3 | KERNEL_FAULT，不完成 |
| `0x00000163` | BEQ taken +2 | 目标未按 4 字节对齐 |
| `0x0000006f` | JAL 到自身 | 有界预算耗尽 |

每例失败后重新 `tu_ring_init`，它先 reset 并确认 generation 增长，再重新配置环；统计三字也应读回零。若不 reset，首例留下的 sticky error 可能让后三例不执行就返回失败，形成假通过。若 reset 确认失败，统一收尾保留尚可能被设备访问的 DMA staging 页并报 cleanup FAIL，不能因测试期待负例而忽略所有权。解释器允许故障前部分 VRAM store 已发生，但绝不允许发布本错误命令的成功 fence。

### 统一收尾为何先逐卡 reset，再归还一页 RAM

`tu_test_unit05` 持有一个 `DmaBuffer` staging 页，正向 H2D 和 D2H 反复复用它；程序上传 helper 另有自己的短生命周期页。测试在进入某卡初始化前设置该卡的 `ring->card` 并记录 ring_count，因此中途失败也知道哪些 ring 可能触达这页。统一 `done` 遍历所有已关联的 ring，逐卡 `tu_ring_reset`，只有全部确认 generation 变化并完成 acquire 后，才 `dma_free_pages`。任何一张卡 reset 失败就保留页并打印 cleanup FAIL，而不为了“无内存泄漏”造成设备写已释放页。

> **示意片段**：示意逐卡 Ring 验证各设备独立提交与完成状态。

```c
for (u32 i = 0; i < ring_count; ++i)
    if (tu_ring_reset(&tu_u05_rings[i]) != 0)
        cleanup_ok = false;
if (!cleanup_ok) {
    tu_puts("TU U05 CLEANUP FAIL: DMA page retained\n");
    return -1;
}
dma_free_pages(&page);
```

这是 `tests/units/u05.c` 的失败与成功共同出口。`tu_ring_wait` 超时后先执行 U03 reset，确认 QEMU BH 已取消、错误与 IRQ 清除、generation 前进，再回收 DMA 页。程序上传 helper 若自身 DMA wait 失败，也按它持有的页单独执行这套收尾；外层测试页由测试函数负责。若 reset 无法确认设备静止，页继续保留并返回清理失败。

### 自行实施时沿哪些函数边界推进

先在开发版 `tu_simt.c` 保留 U04 无分歧程序的数值和错误语义，再为 U05 累计镜像增每 lane PC、live mask 与统一 4096 issue 预算；独立 `UNIT=04` 镜像仍编出 128 步配置。随后实现 B-type 还原及六种 funct3，在一次 branch 中只按当前 issue mask 更新各 lane PC；下一个最小 PC 从仍活跃的 lane 中选择。完成局部 EBREAK 与全体退役后，再加三个 BAR0 只读计数，确保每次 DISPATCH/reset 清零。`tu_device.c` 在解释器 true 时更新 completed/KERNEL_DONE，在 false 时记录 KERNEL_FAULT 并停止当前 ring；fence 的唯一发布点仍在设备环。

| 开发版函数或对象 | 必须维持的输入约束 | 失败出口 |
|---|---|---|
| `tu_simt_execute` | version、几何、code/args 范围 | false，不完成 |
| B-type decode | funct3、immediate、对齐 | KERNEL_FAULT |
| min-PC 选择 | 仅活跃 lane、同 PC 合组 | 预算耗尽 fault |
| 局部 EBREAK | 只退出当前 mask | peers 仍运行 |
| `tu_control_read` | 只读 u32 统计地址 | 未支持写不成功 |
| ring 成功尾部 | 全部 lane 退出 | completed 后 IRQ |

这些边界与固定测试各有对应断言：两份程序集正向数值、三个统计项、四条坏指令、KERNEL_DONE hit 与 reset 清零。若只写 branch decode 而保留 U04 的单一 PC，奇偶路径无法同时存在；若只实现 lane PC 而忽略共同取指，统计可能看似有 split 但违反当前模型定义。固定测试为开发版提供可复核的输出，不会代替源码中的所有错误检查。每次修改后应在同一 U05 累计构建中重跑 U04 前驱，确认新增分歧没有破坏旧无分歧程序。

### RV32 分支编码与软件活跃 mask

[RISC-V RV32I 规范](https://docs.riscv.org/reference/isa/v20260120/unpriv/rv32.html)给出 B-type immediate 布局以及 BEQ/BNE、signed BLT/BGE 和 unsigned BLTU/BGEU 的语义；U05 按这些编码规则解释当前指令字。[NVIDIA CUDA Programming Guide](https://docs.nvidia.com/cuda/cuda-programming-guide/01-introduction/programming-model.html)提供 warp lane 与活跃 mask 的概念参照。U05 的实际路径顺序由软件最小 PC 调度定义，受检指令集合以 `tu_simt.c` 的译码和固定负例为准。硬件重汇合或吞吐分析属于另一种执行口径。

固定测试中的 `FULL_MASK_AFTER_SPLIT` 记录曾发生 split 后、某次 issue mask 恰好回到原始 `0xffffffff` 的次数。若一个 lane 提前退出，余下 31 lane 即使同 PC 执行，也不满足这个完整掩码条件。`control_flow.S` 先汇合、后早退，因此这一计数为该固定程序的顺序提供独立证据；它不作为任意控制流的后支配点判定。

对开发版的实现验收可按“源字节、执行状态、结果、错误、回收”五层记录：两份 RV32 blob 及其编译来源、split/full/issue 当前值、32 项输出、四例 faultseq/完成水位，以及所有卡 reset 后 staging 页释放。任何一层缺失都不能由另一个层的 PASS 文本补上。若发现反例，只定位这一层并保留本轮 serial/source fingerprint，不更改独立 U04 的 128 步配置，也不削弱 U05 累计镜像里旧程序仍须 fault 的判断。这份记录仍属于一个 U05 程序的可复现证据，而非五个独立“任务完成”标记。

## 在同一个 U05 程序上看两种拓扑

先在自己的 Ubuntu 24.04 fork 中完成 development 的前驱 TODO、当前 U05 设备控制流模块，再用一张卡和六张卡复现。`PROFILE=reference` 选择对照实现，可用于判断固定测试本身与公开依赖是否正常；development 未完成时必须非零，不能悄悄回退到 reference 或生产设备。内部设备选择宏仍为 `TU_STAGE=5`，外层 `UNIT=05` 选择这份累计固件与独立 QEMU 端点，不把五个前驱阶段分别算作五个新程序。

```bash
make -C examples/tutorial run UNIT=05 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=05 PROFILE=development DEVICES=6
```

U05 首次 source-built reference 快照已在一张和六张卡真实通过，日志分别位于 `build/tutorial-system/u05.reference.devices1.first.log` 与 `u05.reference.devices6.first.log`，其 source fingerprint 是 `bbba2231924af538`；这是首轮验证快照，不保证未来修改后仍是最新哈希。串口先有 S00–S04 五个 guest 阶段 PASS，再有 `TU U05 CHECK cards=N divergent RV32 branches, joins, loops, IRQ and faults` 与 `TU UNIT PASS unit=05`；外层为 `TU RUN PASS unit=05 profile=reference devices=N markers=6 serial=...`。运行器还核对设备数量、BDF、完整标记顺序与 QEMU 状态；BUILD PASS 单独不能说明 branch 真执行。单卡与六卡使用同一源码，差异只是实际挂载卡数与 ordinal 输入。

首次快照中，构建记录还列出 U05 两份 GPU `.text` 原始字节与相应 ELF 的来源，QEMU 编译来源限定为 `tu_device.c`、`tu_simt.c`。检查本轮 `gpu-blobs.json` 比背诵固定字节数更可靠，因为任何汇编指令改动都必须重建并更新哈希。若在自己的 fork 修改 `control_flow.S`，应同时重新推导 C 侧期望公式，并以新 source fingerprint 重新跑单卡及六卡；不能引用此处首轮 PASS 代替当前改动。若只修改设备分组算法，也要重跑 U04 前驱和四个 U05 故障例，防止旧几何或 fault 语义回退。

一次可复核的正向样本是单卡第一轮 lane0 输出 149、lane1 输出 162，六卡末卡第二轮 lane31 输出 5573。前两项显示同一数组的奇偶路径不同，最后一项还包含 card ordinal、round、loop 次数和晚退出尾部。若实际值是哨兵 `0xdeadbeef`，先看 H2D 参数/输出初始化与 RV32 SW；若只少 1，先看早退出之后其它 lane 是否继续执行。样本数值便于定位，但固定测试真正要求的是每卡每轮全部 32 项，不可把三项人工核对当成完整通过。

| 运行观察 | 应保存的额外值 | 对应层次 |
|---|---|---|
| flow 首轮 | splits、full mask、issues | 路径调度 |
| probe 首轮 | signed/unsigned lane 分组 | RV32 branch decode |
| bad-code 第三例 | target seq、fault seq、completed 前后 | 故障退休 |
| 所有卡收尾 | reset generation、cleanup 标记 | DMA 页寿命 |

这张记录表不会生成新的设备功能，只让当前固定断言可被人手复核。尤其第三负例的 `BEQ +2` 必须在 taken 目标处拒绝，而不是先执行一条未对齐字后报一个无关 opcode 错误。若 reset generation 没变却释放 staging 页，内核的生命周期证明不成立，即使此轮 QEMU 没立即崩溃。各层证据要与同一 source fingerprint 和同一串口路径绑定。

| 最早失败 | 先查 | 对应的状态边界 |
|---|---|---|
| U04 前驱失败 | 旧 RV32/DMA/ring 回归 | U05 branch 必错 |
| `flow` 某 lane 数值错 | 奇偶/嵌套/循环/早退 | 所有卡 backing 错 |
| `branches` 0..15 错 | signed/unsigned 比较 | PCI identity 错 |
| 统计项为零 | 当前 mask 与清零时点 | 结果一定也错 |
| KERNEL_DONE hit 不增 | IRQ enable/ACK/PLIC | 数值一定没写 |
| 负例完成值增长 | fault 与成功尾部分叉 | 只是日志顺序差异 |

U05 的两份整数程序分别验证奇偶路径、嵌套分支、有限循环与故障边界，成功时 lane 的最终数值和活跃 mask 都对应同一轮 source 与 RV32 blob。若只在六卡失败，应核对每卡私有 next-PC、寄存器和 BAR2 backing；同一 lane 在全部卡出错，则优先检查分支编码及该 lane 的预期式。[U06](06-cta-shared-barrier.md) 在这一 warp 控制流上扩为一至四个 warp 的 CTA，增加 CTA 私有共享内存与同位置屏障。
