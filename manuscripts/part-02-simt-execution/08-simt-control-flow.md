# 第08章：SIMT分支与重汇合实现

配套程序：U07；运行时使用 `UNIT=07`。

## 本单元执行能力

U06 的设备解释器已经能以同一个 PC 对 32 个 lane 执行无条件整数指令，并通过真实 PCI DMA 上传程序、参数和数据，再由 fence、INTx 与 D2H 结果确认完成。U07 在这条累计构建链上增加条件分支与每 lane 的活跃路径状态，形成一份新的 RV64 固件和 `tu-device` 二进制。目标是让奇偶 lane 走不同代码、在前向汇合处重新形成完整 32-lane mask，还能在有限循环中各自迭代不同次数；早退出 lane 不应使仍活跃的其它 lane 提前结束。

这里的 lane 是软件 warp 中一个拥有私有 RV32 寄存器的执行位置，活跃 mask 指示当前指令作用的 lane，PC 指向其待执行指令的 VRAM offset。U06 的公共 PC 适用于所有 lane 同步前进；U07 保存分歧路径的下一 PC，按最小 PC 分组取指，只更新当前 mask，并在前向汇合处恢复完整 mask。固定奇偶和循环程序分别检查路径选择、早退与汇合，故障路径不得推进成功 fence。

| 前驱继续保留 | U07 新增 | 固定验证 |
|---|---|---|
| U03 ring/DMA/fence/INTx | 分支后的路径活跃集合 | 数值、fault、IRQ |
| U06 RV32 寄存器/LW/SW | 每 lane PC 与已退出状态 | lane0 早退后其它 lane 继续 |
| U06 32-lane 固定几何 | 六种 RV32 branch 比较 | signed/unsigned 差异 |
| U06 独立镜像预算 128 | U07 累计镜像所有 DISPATCH 有界 4096 issue | 无界循环故障 |
| U06 `CAPS=0` | BAR0 私有统计字 | split 与前向汇合证据 |

本单元新增受检的控制流子集；grid 固定为 1×1×1、block 为 32×1×1、shared 为 0。CTA 共享存储、浮点、scoreboard、用户流与 GPUVA 分别由后续单元接入；本章执行器按软件最小 PC 顺序运行。`examples/tutorial/development` 须逐层完成 U01–U06 前驱及本章模块，再运行同一累计程序。该程序可分别配置一张或六张卡，设备数只改变拓扑。

## 活跃路径与统计字段

本页给出 `examples/tutorial/development/device/tu_simt.h` 的一段完整文件、`device/tu_simt.c` 的六段完整文件，以及 `device/tu_device.c` 的十段旧版接线示意。解释器文件按编号拼接后替换；设备文件要保留 U04/U05 的 IOMMU 路径，以本章侧车下载的累计版本替换。U07 没有新内核提交格式，U06 的 `dispatch.c` 和 DMA ring 继续沿用；控制流是设备解释器内部的状态变化。`support/tu_device_abi.h` 已由本项目作为跨 RVOS/QEMU 的只读私有寄存器表提供，使用其中三个 U07 offset 即可，不要在两侧另外复制魔数。先给 `tu_simt.h` 的局部统计结构加两字段，使设备 reset/本次 DISPATCH 清零时有明确对象。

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
} TuSimtStats;

/* U06 runs one uniform-PC 32-lane warp. A fault may leave earlier stores,
 * but the caller must never publish a success fence after false. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats);

#endif
```
<!-- /tu-source -->

`TuSimtStats` 把本次 DISPATCH 的分歧次数、分歧后全 mask issue 次数和总 issue 次数放在同一状态对象中。执行入口接收 VRAM、命令和这块统计对象，失败返回 `false`，由设备 ring 决定故障和完成序号。这里仍只有软件解释器接口，没有新增 descriptor 字段或用户态提交路径。该完整头文件保留了 U06 的执行函数声明，因此可直接覆盖前驱同名文件。

`splits` 在一次 branch issue 中同时出现 taken 与 not-taken lane 时增长；单一路径 branch 保持计数不变。`full_mask_after_split` 在此前已分歧、当前 issue 恢复原始 32-lane 全 mask 时增长，记录模型观察到的汇合。`issues` 统计软件模型的指令分组。三个字段都属于每卡设备对象中的当前 dispatch，不能作为跨卡静态累计值。

同一设备源 `tu_device.c` 只增加头文件和 BAR0 三个只读 u32 回值，不改 U06 的成功/失败分支。U06 已经在每次 DISPATCH 与 reset 时清零整块 `simt_stats`，所以 U07 不需要再造一个“旧统计数据”清理路径。固定测试在对应 fence 成功后读取三个地址；没有这一步，数值可能来自尚未完成或下一次 dispatch。

下面十段仅展示本章设备接线差异；它们缺少前置 IOMMU 继承，不能拼接覆盖累计 `tu_device.c`。可重放的完整文件见章末下载。

> **旧版设备接线示意 1/10**：保留控制流增量，累计文件以本章侧车为准，不能覆盖既有 IOMMU 路径。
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

`TuDeviceState` 每张 PCI 卡各自保存 ring、IRQ、VRAM 指针与一块 `simt_stats`，不会把不同卡的计数混在一起。BAR0、BAR2、BAR4 的大小分别约束控制寄存器、VRAM 和 doorbell 区域；DMA 暂存页固定为 4 KiB。`tu_simt.h` 和只读设备寄存器表在这里被引用，后续读函数才会把三个统计字段映射到 BAR0。设备实例的私有状态不是共享的全局计数器。

> **旧版设备接线示意 2/10**：保留控制流增量，累计文件以本章侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_update_intx` 仅在已锁存的 IRQ 位与使能位相交时拉起 PCI INTx，ACK 或屏蔽后会重新计算电平。`tu_fault` 累加错误位、写入本次故障序号并停止 ring，再置错误 IRQ；此阶段并未承诺后续故障保留第一个序号。`tu_ring_configured` 同时检查使能、幂二容量、descriptor 对齐和 ring 在 BAR2 内的范围。三个条件分别决定中断可见性、错误停机和能否读取命令。

> **旧版设备接线示意 3/10**：保留控制流增量，累计文件以本章侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_dma_command` 从 descriptor 取 guest 地址、VRAM offset、字节数和方向位，并在访问前验证版本、序号、页边界、BAR2 范围及 PCI bus-master 许可。合法 H2D 由 `pci_dma_read` 进入 4 KiB 暂存页再写 VRAM；D2H 先拷 VRAM 到该页，再由 `pci_dma_write` 写 guest。`MEMTX_OK` 才使调用者把命令视为成功，坏范围或总线事务失败都返回 `false`。末尾的 ring 入口还会阻止在已故障或配置失效时继续取 descriptor。

> **旧版设备接线示意 4/10**：保留控制流增量，累计文件以本章侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_ring_tick` 按 head/tail 顺序从 BAR2 复制 descriptor，先推进 head，再验证版本和递增序号。DISPATCH 前清零本次 `simt_stats`，随后让解释器执行；失败记录 KERNEL_FAULT 并直接退出，不能更新成功 fence。DMA 路径使用前段校验及 PCI 传输，未知 opcode 走 INVALID_CMD。仅成功命令更新 `last_seq`、`completed_seq` 与 IRQ，因此三个统计寄存器应在对应 fence 后读取。

> **旧版设备接线示意 5/10**：保留控制流增量，累计文件以本章侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_reset` 先取消已排入 QEMU bottom half 的 ring 工作，再清空 ring 配置、序号、错误和 IRQ 状态。整个 `simt_stats` 同时归零，使新代 BAR0 统计从零开始。`reset_generation` 增一供 guest 区分设备代际，最后重算并撤销旧 INTx；VRAM 已写内容继续保留，直至明确覆盖或释放。

> **旧版设备接线示意 6/10**：保留控制流增量，累计文件以本章侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_control_read` 把 BAR0 地址映射到设备身份、ring、IRQ、错误及完成/故障序号的当前字段。三个 U07 私有地址分别只读返回 `splits`、`full_mask_after_split` 和 `issues`，不置生产 capability 位。未知读地址返回零；命令结果须由完成/故障序号与 IRQ 联合判定。各读数来自当前卡的 `simt_stats` 而非全局静态变量。

> **旧版设备接线示意 7/10**：保留控制流增量，累计文件以本章侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_control_write` 对 RESET、IRQ_ENABLE 和 IRQ_ACK 分别处理设备代际及中断电平，写 ACK 只清指定锁存位。ring base 在启用后若被改动，会记 RING_FAULT，避免消费者读到半途换址的 descriptor。低、高 32 位写入保持另一半地址不变，后续 ring 配置校验仍负责完整范围。该写路径没有允许 guest 写 U07 的三个统计寄存器。

> **旧版设备接线示意 8/10**：保留控制流增量，累计文件以本章侧车为准，不能覆盖既有 IOMMU 路径。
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

`RING_TAIL` 写入先核对 ring 已配置、现有待处理数和新增数量均在容量内，拒绝跳跃或倒退的不合理序号。已启用 ring 的控制字不能被任意改写；未知 BAR0 写入则记 INVALID_CMD。BAR4 doorbell 只接受 offset0 的 32 位数值1，在 ring 正常且未 fault 时安排 bottom half。`MemoryRegionOps` 把 BAR0 访问宽度限制为 4 字节，避免不同宽度读写绕过这些条件。

> **旧版设备接线示意 9/10**：保留控制流增量，累计文件以本章侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_doorbell_ops` 将 BAR4 的写动作接到前段 doorbell 检查，空读固定返回零，访问宽度仍是 4 字节。`tu_device_realize` 注册 BAR0 控制区、稀疏 4 GiB BAR2 RAM 和 BAR4 doorbell，取得 VRAM 指针后创建 ring bottom half。BAR2 RAM 初始化失败会通过 `errp` 返回，不能继续发布一个无 VRAM 的卡。设备退出取消并删除 bottom half，随后撤销 INTx，防止已销毁对象再被异步回调使用。

> **旧版设备接线示意 10/10**：保留控制流增量，累计文件以本章侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_device_class_init` 把 PCI realize/exit 回调、vendor/device ID 和 3D display 类别绑定到这个 QOM 设备类。`TypeInfo` 规定实例大小和 PCIe 接口，`type_init` 在 QEMU 启动时注册 `tu-device` 类型。MMIO、ring 和 SIMT 状态随每个实例创建，六卡各自拥有独立对象；完整累计 `tu_device.c` 另见章末侧车。

这些 offset 位于 BAR0 既有 1 MiB 窗口，只读计数保持私有观察用途。未知寄存器写入返回设备错误，split/full/issue 只由解释器事件更新。固定测试联合核对 counter、逐 lane 结果、faultseq 与 IRQ。每张 QOM 卡独立保存 `simt_stats`，六卡同 offset 的 MMIO 读取各自对应本卡执行。

## 同PC活跃组

下面六段按编号拼接为完整的 `examples/tutorial/development/device/tu_simt.c`，覆盖 U06 同名文件。完整源码也展示了前驱已有的小端字读写和 LW/SW 范围检查，读者不必从其它文件补齐未展示的函数。U07 的变化集中在每 lane PC、活跃组调度、B-type 解码与局部 EBREAK。它实现单 warp 的软件路径顺序，不能由代码形状推导 NVIDIA、AMD 或 Intel 的硬件重汇合时序。

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=1/6 -->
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

`TuWarp` 保留每个 lane 的 32 个寄存器、独立 PC 和活跃位图；U07 仍只建立一个 warp。字读写明确使用 VRAM 小端字节顺序，`tu_sext` 为立即数恢复符号位。`tu_word_in_vram` 同时检查四字节对齐和访问不越过 VRAM 尾端，供取指与 LW/SW 共用。六段拼接后构成完整 `tu_simt.c`，其中也保留了前驱的数据访问函数。

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=2/6 -->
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

`tu_simt_execute` 先验证 DISPATCH 的版本、opcode、地址对齐和固定 grid/block 几何，再把 32 lane 的 PC 指向代码、x10 指向参数表。预算在 U07 累计镜像中为 4096 次 issue，独立 U06 镜像仍使用原先较小限制。`split_seen` 跟踪先前分歧，`warp_count=1` 保留 U07 单 warp 范围。若所有活跃位清零，循环才返回成功；单个 lane 退出不会提前结束整条命令。

新增 4096 次 issue 预算属于整份 U07 累计镜像，连前驱 U06 固定程序也受它约束；独立 U06 镜像原 128 次规则不回写。寄存器仍是每 lane 私有、按 32 位位型运算；后续分歧不能通过直接让 lane0 跑完整程序来代替。这些控制流状态不改变共享 descriptor 的几何或 PCI DMA 路径.

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=3/6 -->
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
        case 0x2bU: /* U08 CTA-local custom-1 subset. */
            return false;
```
<!-- /tu-source -->

`ready_mask` 只包含尚未退出的 lane，解释器从中找数值最小的 PC 并形成同 PC 的 `issue_mask`。取指前检验地址，成功 issue 增加统计；已有分歧后再次出现完整 mask 才累加汇合观察值。`EBREAK` 只清当前组的活跃位，其余路径继续。LW/SW、整数运算和 CSR 编码先作类型检查，未实现的 U08 custom opcode 在这里明确拒绝。

初始化时全部 32 lane 活跃，PC 指向上传的代码，x10 指向参数表；分支可把下一 PC 分开。每次 issue 选择活跃 lane 中最小的 PC 并组成同 PC mask，取指和 decode 做一次。只有全部原参与 lane 已退出才返回成功；预算耗尽而仍有活跃 lane 则返回故障，保证 QEMU BH 有界退出。

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=4/6 -->
```c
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

EBREAK 只清当前 issue mask 的活跃位，下一轮继续处理其他 PC 的 lane。分歧之后若一次 issue mask 重新达到原始全 32 lane，才给 FULL_MASK_AFTER_SPLIT 加一。B-type immediate 按 RV32 散布位还原，六种合法 funct3 分别由后续比较处理；非法 funct3 在状态修改之前失败。U07 的指令集合以整数控制流和访存为边界，custom-1 在此返回非法指令；[U08](09-cta-shared-barrier.md) 再加入共享内存与屏障语义。

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=5/6 -->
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

<!-- tu-source unit=07 path=device/tu_simt.c mode=replace part=6/6 -->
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

## 分歧、退出与检查

U07 为每个 lane 保存自己的下一 PC 与 live 位。解释器从仍活跃的 lane 中选最小 PC，把同 PC 的 lane 合成一次 issue mask，取指译码一次，再分别更新寄存器；先到汇合点的 lane 等其它路径追上。EBREAK 只清当前 mask 的活跃位，最后一个 lane 退出后才允许 DISPATCH 成功。B-type 立即数按分散位重组并符号扩展；BLT/BGE 用有符号比较，BLTU/BGEU 用无符号比较。每次 DISPATCH 与 reset 都清统计口；4096 次 issue 预算使错误循环有界失败。

固定的 `control_flow.S` 用奇偶与嵌套 branch、有限循环、lane0 提前退出，要求每卡两轮 32 项 D2H 结果正确。另一个 `branch_probe.S` 覆盖 BEQ、BNE 和四种 signed/unsigned 比较；lane0..15 的负数位型让 BLT 与 BLTU 给出不同结果。成功 fence 后、下一次 DISPATCH 前读取 SPLITS、FULL_MASK_AFTER_SPLIT、ISSUES，分别证明路径拆分、前向汇合时完整掩码恢复和实际 issue。KERNEL_DONE 中断增长与数值检查独立，不能只看其中一项。

坏 funct3、taken 分支到 `PC+2` 和 `JAL x0,0` 应进入 KERNEL_FAULT，fault_seq 指向本次命令而成功完成水位不变。每例之后重新初始化 ring，确认 reset generation 前进，避免旧 sticky error 让后续负例假通过。固定测试持有的 staging 页只在所有已用 ring 都确认静止后释放；任一卡 reset 失败就保留该页。

## 编译与测试

完成开发版解释器后，分别运行一张卡和六张卡；累计程序仍先检查 U06 无分歧程序。两份 U07 程序要求所有 lane 的结果与公式一致，统计计数按对应 DISPATCH 采样，四条坏指令逐例检查错误与 reset。

```bash
make -C examples/tutorial run UNIT=07 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=07 PROFILE=development DEVICES=6
```

预期先出现 S00–S06 七个阶段 PASS，再有 `TU U07 CHECK cards=N divergent RV32 branches, joins, loops, IRQ and faults`、`TU UNIT PASS unit=07`，外层为 `TU RUN PASS unit=07 profile=development devices=N markers=8 serial=...`。

## 可重放的完整源码增量

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u07/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=07 path=device/tu_device.c source=examples/tutorial/chapter_sources/u07/device/tu_device.c mode=replace -->
