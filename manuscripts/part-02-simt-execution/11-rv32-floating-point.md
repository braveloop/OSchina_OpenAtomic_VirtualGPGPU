# 第11章：RV32浮点指令实现

配套程序：U10；运行时使用 `UNIT=10`。

U09 的整数记分牌已使延迟 LW 与其它 warp 前进有可观察顺序；U10 在同一设备取指路径中增加受检 RV32 FP32 子集。`device/tu_fp.h/.c` 用 SoftFloat 计算并映射异常标志，`tu_simt.c` 与 `tu_device.c` 按本章范围处理 FLW、FSW、位搬运及整数寄存器交互；固定 `fp_arith.S`、`fp_probe.S` 和 `tests/units/u10.c` 核对原始位型与响应顺序。构建器只对两份新 GPU 程序选择 RV32IF+Zicsr，前驱程序仍使用各自受检 ISA 子集。

## 前驱与观察结果

U10 沿用 U03 的 ring/DMA 与 U08 的 32/64/128-thread 几何，给每个 lane 增加 32 个 FP32 原始位寄存器。两份新 GPU 程序按 RV32IF+Zicsr 编译为 ELF32，再抽 `.text` 上传本卡 BAR2；既有整数程序仍用原 ISA 配置。同步 `FLW/FSW` 访问 BAR2，不计入 U09 的延迟整数 `LOAD_COMPLETIONS`；每次 DISPATCH 与 reset 清本卡只读 `FP_FLAGS`，而 DMA 不清它。

> **旧版设备接线示意 1/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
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

`TuDeviceState` 每卡保存 BAR0 控制、BAR2 VRAM、BAR4 doorbell 以及本次 `simt_stats`。U10 的 FP 异常位也属于该统计对象，不能设成进程全局浮点状态。4 KiB DMA 暂存页继续服务 PCI 传输，和解释器逐 lane 的 FLW/FSW 不混用。下面十段是旧版设备接线示意；包含前置 IOMMU 租约的完整累计 `tu_device.c` 见章末下载。

> **旧版设备接线示意 2/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_update_intx` 仅在锁存 IRQ 与使能位相交时拉起 PCI INTx，ACK 后重新计算电平。`tu_fault` 累积错误、记录本次故障序号并停 ring；故障字段保存当前停环命令的诊断状态。`tu_ring_configured` 验证使能、容量幂二、descriptor 对齐及 BAR2 内的范围。浮点译码在合法 DISPATCH 到达解释器后起作用。

> **旧版设备接线示意 3/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_dma_command` 检查 descriptor、序号、单页 guest RAM、VRAM offset 与 PCI bus-master 许可。H2D/D2H 经 4 KiB 暂存页调用真实 PCI DMA，`MEMTX_OK` 才表示总线传输成功。ring 入口在配置无效或故障锁存时不继续取命令。U10 的 FP 访存是后续解释器访问 BAR2，不是另一类 PCI DMA descriptor。

> **旧版设备接线示意 4/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_ring_tick` 按 head/tail 取 descriptor，先核版本和递增 seqno。DISPATCH 前清零整块 `simt_stats`，因此 FP_FLAGS 不会继承上一条程序的异常；解释器失败记 KERNEL_FAULT。DMA 成功锁存 DMA_DONE，DISPATCH 成功锁存 KERNEL_DONE。只有成功命令更新 completed_seq，故障后的早期显存写入不构成成功完成。

> **旧版设备接线示意 5/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_reset` 取消已排队的 ring bottom half，并清 ring 配置、IRQ、错误、序号及所有 SIMT/FP 计数。`reset_generation` 前进后，guest 可区分旧完成水位与新设备代。INTx 随已清的状态撤销，但 VRAM 未被逐字清空。FP 寄存器属于单次解释器调用，不应在这里维护跨命令的全局副本。

> **旧版设备接线示意 6/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_control_read` 从本卡返回设备身份、ring、错误、IRQ、完成/故障序号及既有 SIMT 计数。U09 的 LOAD_COMPLETIONS 等观察口继续对应解释器统计，而非 PCI DMA 次数。新增 FP_FLAGS 会在后续同一 switch 中返回真实 `simt_stats.fp_flags`。读 BAR0 不推进指令执行，也不能代替 fence 成功确认。

> **旧版设备接线示意 7/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
```c
    case TU_REG_SCOREBOARD_WAITS:
        return card->simt_stats.scoreboard_waits;
    case TU_REG_OTHER_WARP_PROGRESS:
        return card->simt_stats.other_warp_progress;
    case TU_REG_MODEL_CYCLES:
        return card->simt_stats.model_cycles;
    case TU_REG_FP_FLAGS:
        return card->simt_stats.fp_flags;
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

`FP_FLAGS` 是本卡当前 DISPATCH 的只读异常位，和 SCOREBOARD_WAITS 等现有字段一起暴露在 BAR0。RESET、IRQ_ENABLE/ACK 与 ring 配置仍是独立写路径，guest 不能写入或清除 FP 算术结果。ring base 在启用后若被改动仍记 RING_FAULT。固定测试应在相应 fence 后读取 FP_FLAGS，下一次 DISPATCH 会将其清零。

> **旧版设备接线示意 8/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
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

`RING_TAIL` 更新前检查队列容量及序号推进，非法值会记 RING_FAULT。BAR4 doorbell 只接受 offset0 的 32 位1，并要求 ring 配置有效且未故障。BAR0 `MemoryRegionOps` 将读写宽度限定为四字节，FP_FLAGS 因而是一个 32 位只读观察值。此处没有新增可由软件控制的浮点舍入寄存器。

> **旧版设备接线示意 9/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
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

`tu_device_realize` 注册控制、稀疏 VRAM 和 doorbell 三个 PCI BAR，初始化 VRAM 后创建 ring bottom half。空读 doorbell 返回零；exit 取消并删除 BH，再撤销 INTx。VRAM RAM 初始化失败会走 `errp`，不继续发布没有后备存储的设备。U10 FP 寄存器和 SoftFloat 临时状态不在设备 realize 时分配全卡共享实例。

> **旧版设备接线示意 10/10**：保留本章执行增量，累计文件以侧车为准，不能覆盖既有 IOMMU 路径。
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

PCI 类绑定 realize/exit、vendor/device ID 与 3D 显示类别，`type_init` 注册 `tu-device` QOM 类型。多个设备实例分别拥有自己的 MMIO、VRAM 和统计对象。章末侧车保留前驱 ring 和 IOMMU 路径，只在读观察口里公开 FP 异常位；这个注册动作本身不执行任何 RV32 浮点指令。

这个私有偏移使用已提供的 `TU_REG_FP_FLAGS=0xF001C`，位于现有 BAR0 的受检控制窗口。内核在本条 DISPATCH 的 fence 成功后读取它，DMA 命令既不产生 FP 异常也不清上一条统计。若非法指令触发 fault，计数可以反映之前实际执行的操作，但不代表命令成功退休。复位后应读回零，再提交已知正确的程序证明下一代没有沿用旧异常。

## 指令编码接入

### 解释器FP增量

下面十一段按编号拼接成完整的 `examples/tutorial/development/device/tu_simt.c`，覆盖 U09 同名文件。每次 DISPATCH 的 `TuWarp` 保存原始 FP32 寄存器位，原有整数 pending LW、分歧、CTA shared 与两代屏障仍在同一解释器中。这里只加入列明的 FP 指令和跨域 GPR RAW/WAW 关系，不预装其它 RISC-V F 指令。reference 的既有单/六卡结果不能替代本页 development 源码的独立验证。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=1/11 -->
```c
#include "qemu/osdep.h"
#include "tu_simt.h"
#include "tu_cta.h"
#include "tu_device_abi.h"
#include "tu_scoreboard.h"
#include "tu_fp.h"

#define TU_LANES 32U
#define TU_REGS 32U
#define TU_MAX_INSTRUCTIONS 128U
#define TU_MAX_ISSUES_U05 4096U
#define TU_CSR_MHARTID 0xf14U
#define TU_WARPS (TU_STAGE >= 6 ? 4U : 1U)

typedef struct TuWarp {
    uint32_t regs[TU_LANES][TU_REGS];
    uint32_t fp_regs[TU_LANES][TU_REGS];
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

`TuWarp` 保留每 lane 的 GPR/PC/live mask 与 pending 整数 LW，并新增每 lane 32 个原始 FP 位寄存器。小端字读写和取指边界检查仍供普通显存路径使用。FP 值以 `uint32_t` 保存，避免用宿主 C `float` 偷换位模式。十二段同路径源码拼接成完整 `tu_simt.c`，包含前驱的分歧、CTA 与记分牌逻辑。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=2/11 -->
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

`tu_issue_group` 按 ready lane 的最小 PC 形成当前掩码，使分歧路径只执行自己的指令。`tu_instruction_use` 从指令字识别真实 GPR 读写用途，后续 FP opcode 只把与整数地址/搬运相关的 GPR 标入记分牌。一个 FP 寄存器编号与 GPR 编号数值相同，并不自动构成整数 RAW/WAW。用途表不改变寄存器内容，只约束选择候选 warp。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=3/11 -->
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
    case 0x07U: /* FLW reads an integer address, writes only an FP register. */
    case 0x27U: /* FSW reads an integer address and an FP register. */
        use.reads_rs1 = true;
        break;
    case 0x53U: /* Only the two bitwise moves touch integer registers. */
        if ((ins >> 25) == 0x78U)
            use.reads_rs1 = true;
        else if ((ins >> 25) == 0x70U)
            use.writes_rd = true;
        break;
    }
    return use;
}
```
<!-- /tu-source -->

`FLW` 读整数地址寄存器但写 FP rd，`FSW` 读整数地址寄存器及 FP rs2，不把后者误列为 GPR 源。三种 FP 算术只读写 FP 数组；`FMV.W.X` 读 GPR，`FMV.X.W` 写 GPR，因此跨域搬运仍受整数 pending LW 的依赖约束。BAR/EBREAK 继续排空同 warp 在途整数响应。该用途描述不使非法浮点编码变合法，实际解码仍要单独验证。

先引入 SoftFloat helper，并为每个 lane 增加 32 个原始 FP 位寄存器。`TuInstructionUse` 对 FLW/FSW 只标记真实的整数地址寄存器，算术 opcode 不凭偶然相同的编号碰 GPR scoreboard。FMV.W.X 读 GPR 而写 FP，FMV.X.W 读 FP 而写 GPR，因此 U09 的 RAW/WAW 仍保护 t4/t5。`f0` 可写，不能沿用整数 `x0` 的恒零特殊处理。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=4/11 -->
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

`tu_simt_execute` 仍验证 DISPATCH 几何、VRAM 地址和 shared 上限，再为本次 CTA 初始化 warp。到期整数 LW 响应先写回，候选指令随后接受记分牌判定。FP 寄存器随 `TuWarp` 归属于本次解释器调用，不能跨卡或跨 DISPATCH 共享。FP 算术异常由每 lane 执行时送入 `stats`，而不是在创建 warp 时预设。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=5/11 -->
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

候选扫描继续区分真实 GPR RAW/WAW、pending 槽容量与 BAR drain；只有依赖才计 `scoreboard_waits`。没有可运行 warp 但存在待完成响应时，逻辑时钟跳到最早 ready cycle。选中其它 warp 真正 issue 才计 `other_warp_progress`。FP opcode 只通过其真实 GPR 用途参与此记分牌，不凭 FP 编号冻结整个 CTA。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=6/11 -->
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
        case 0x07U: /* FLW */
        case 0x27U: /* FSW */
            if (funct3 != 2U)
                return false;
            imm = opcode == 0x07U ? tu_sext(ins >> 20, 12U) :
                tu_sext(((ins >> 25) << 5) | ((ins >> 7) & 31U), 12U);
            break;
        case 0x53U: /* RNE-only FADD/FSUB/FMUL and raw FP/GPR moves. */
            if (funct3 != 0U ||
                (funct7 != 0x00U && funct7 != 0x04U &&
                 funct7 != 0x08U && funct7 != 0x70U &&
                 funct7 != 0x78U) ||
                ((funct7 == 0x70U || funct7 == 0x78U) && rs2 != 0U))
                return false;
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

取指地址有效后才计 issue 并解析 opcode/寄存器字段，当前 mask 中的 lane 共用一次译码。EBREAK 只退出当前组，整数 LW/SW、shared 与分支子集保留前驱校验。FP 指令将进入后段新增的明确 opcode 分支。未支持的编码不能因为 FP helper 存在就绕过默认故障出口。

译码层按 opcode、funct3、funct7、rs2 与显式 RNE 字段筛选当前子集。FLW/FSW 使用有符号十二位立即数与 GPR 基址，FADD/FSUB/FMUL 只接受 rm000；动态或保留舍入字段都不得被默认按 RNE 执行。FMV 的非零 rs2 也必须失败，不能只看 funct7 就搬运。错误返回 false 后，外层 ring 保留 fault seq 而不发布成功 fence。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=7/11 -->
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

`FLW/FSW` 要求各自 opcode 与 funct3 的合法组合，并恢复有符号十二位地址偏移。`FADD.S`、`FSUB.S`、`FMUL.S` 只接受显式 rm=RNE，`FMV` 还要求 rs2 为零。动态舍入或 FDIV 不属于当前子集，译码直接失败。此处先筛编码；逐 lane 地址与算术结果仍在执行路径完成。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=8/11 -->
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
        if (opcode == 0x03U) {
            uint32_t values[TU_LANES] = {0};

            /* Check each lane before sampling its local value; only a fully
             * valid group publishes pending architectural load state. */
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                uint32_t at;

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
            bool writes_integer = true;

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
```
<!-- /tu-source -->

`BAR` 继续登记本代同 PC 到达，等待 warp 不会越过屏障；整数 LW 仍先校验整组地址才安装 pending。FP 的 FLW 不占这条整数 pending 槽，不能混入 U09 LOAD_COMPLETIONS。前驱分支/CTA 语义与浮点新指令共处同一个执行循环。错误返回不能发布成功 seqno。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=9/11 -->
```c
            case 0x23U: { /* SW */
                uint32_t at = r[rs1] + imm;

                if (!tu_word_in_vram(vram_size, at))
                    return false;
                tu_write_word(vram, at, r[rs2]);
                break;
            }
            case 0x07U: { /* FLW: synchronous raw-bit FP load. */
                uint32_t at = r[rs1] + imm;

                if (!tu_word_in_vram(vram_size, at))
                    return false;
                warp->fp_regs[lane][rd] = tu_read_word(vram, at);
                writes_integer = false;
                break;
            }
            case 0x27U: { /* FSW: synchronous raw-bit FP store. */
                uint32_t at = r[rs1] + imm;

                if (!tu_word_in_vram(vram_size, at))
                    return false;
                tu_write_word(vram, at, warp->fp_regs[lane][rs2]);
                writes_integer = false;
                break;
            }
            case 0x53U:
                if (funct7 == 0x78U) {
                    warp->fp_regs[lane][rd] = r[rs1];
                    writes_integer = false;
                } else if (funct7 == 0x70U) {
                    value = warp->fp_regs[lane][rs1];
                } else {
                    uint32_t flags;

                    if (!tu_fp_binary(funct7, warp->fp_regs[lane][rs1],
                                      warp->fp_regs[lane][rs2], &value,
                                      &flags))
                        return false;
                    warp->fp_regs[lane][rd] = value;
                    stats->fp_flags |= flags;
                    writes_integer = false;
                }
                break;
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

逐 lane 执行时，FLW/FSW 用原始 32 位字访问 BAR2，地址仍经四字节对齐与范围校验。FMV 只复制位，保留 NaN payload 与负零；f0 可以作为真实目的寄存器。三种算术才调用 `tu_fp_binary`，并把本次 lane 的异常位 OR 入 `fp_flags`。这些 FP 同步访问不产生 U09 整数 pending 响应。

执行层让 FLW/FSW 使用原始 `u32` 位型访问 BAR2，地址仍须四字节对齐且完整位于显存范围。FMV 两个方向只复制位，不让 NaN payload 经过 SoftFloat 算术归一化；f0 是合法目的。真正的 FP 算术才调用 `tu_fp_binary`，按 active lane 的结果逐项 OR `stats->fp_flags`。这些 FP 同步访存不安装 U09 整数 pending LW，也不增加 `LOAD_COMPLETIONS`。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=10/11 -->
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
            if (writes_integer && opcode != 0x23U && opcode != 0x63U &&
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

普通整数 ALU、分支及 `mhartid` 仍只改当前 issue mask 对应的 GPR 与 PC。FP store 不应落到通用 GPR 写回条件，FMV.X.W 则可把 FP 原始位交给非 x0 的 GPR。分支 taken/not-taken 继续按每 lane 更新 PC，混合结果才计 split。故障前较早 store 可见，但 ring 不会推进故障命令的完成 fence。

<!-- tu-source unit=10 path=device/tu_simt.c mode=replace part=11/11 -->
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

循环末要求所有 warp 退出，并检查 CTA 屏障等待位与整数 pending 槽均已清空。FP 访问本阶段是同步的，无第二套需要跨命令保存的 pending 队列。只有解释器返回成功，设备才会锁存 KERNEL_DONE 与 completed_seq。异常标志本身可伴随正常 FP 算术结果，不等同 KERNEL_FAULT。

收尾写回条件需要把 FP store 与整数 store 一起排除在 GPR 通用写回之外。否则 FSW 的位段会被误认为整数 rd，污染原有寄存器状态。FMV.X.W 仍可以写普通 GPR，目的若是 x0 则维持前驱的零寄存器规则。故障前其它 lane 的部分显存写入依旧可能可见，但完成 fence 的拒绝边界不变。

上一章的 `TuSimtStats` 已公开整数 Load 计数；本章只添一个 `fp_flags`，由解释器在真正执行 FP 算术的 lane 上 OR。每次 DISPATCH 开始仍由原设备分支清空整个统计结构，DMA 不触碰它。下面的增量不能替代上一页头文件，也不能把 `fp_flags` 错放到 64 字节命令描述符里。

下面 1 段是完整的 `examples/tutorial/development/device/tu_simt.h`，包含前驱声明与本章新增字段。

<!-- tu-source unit=10 path=device/tu_simt.h mode=replace part=1/1 -->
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
    uint32_t fp_flags;
} TuSimtStats;

/* U06 uses a uniform PC, U07 groups lanes by PC, and U08 schedules up to
 * four independent warps with CTA-local shared state. Stores before a fault
 * may be visible, but a failed dispatch has no success fence. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats);

#endif
```
<!-- /tu-source -->

`TuSimtStats` 在已有 split/issue/整数 load 统计后增加 `fp_flags`，保存本次 DISPATCH 各 lane FP 算术异常位的 OR 结果。`tu_fp_binary` 每次返回一条操作的结果和异常，解释器才累计到此字段。FLW/FSW/FMV 原样位搬运不调用算术 helper，不能凭输入是 NaN 就预置异常。设备 reset 或下次 DISPATCH 清整块结构，避免跨命令污染。

`fp_flags` 是本次 dispatch 的 OR 结果，不是当前 lane 的 SoftFloat status；helper 返回单操作 flag 后，解释器才把它累入这里。对正常四组精确分数它应为零，对同一命令中多 lane 的异常则按位合并。整数 `LOAD_COMPLETIONS` 仍只统计 U09 的延迟 LW，FP 同步 FLW 不改变这个字段。下一步需要在实际 opcode 译码和寄存器使用表里把整数、浮点读写明确分开。

`tests/gpu/fp_arith.S` 和 `tests/gpu/fp_probe.S` 的入口均为 `_start`，按 RV32 设备指令编码。DISPATCH 的 `kernel_args` 把参数首地址传入整数 `a0`，参数头保存 BAR2 偏移；每个 lane 通过设备约定的 `mhartid` 取得 CTA-local 序号并乘四，定位自己的 `u32`。本阶段 `grid=1,block<=128`，`(warp<<5)|lane` 位于 `0..block-1`；代码、参数和数组固定在已映射的 BAR2 前 16 MiB。

| 指令 | 必须检查的编码 | 实际寄存器/存储变化 |
|---|---|---|
| `FLW` | opcode `0x07`、funct3 `2` | 读整数 rs1 地址、写 FP rd 的原始位 |
| `FSW` | opcode `0x27`、funct3 `2` | 读整数 rs1 地址、读 FP rs2、写 BAR2 |
| `FADD.S` | funct7 `0x00`、rm `000` | 读两 FP 源、按 RNE 写 FP rd |
| `FSUB.S` | funct7 `0x04`、rm `000` | 同上，但执行减法 |
| `FMUL.S` | funct7 `0x08`、rm `000` | 同上，但执行乘法 |
| `FMV.W.X` | funct7 `0x78`、rs2/funct3 为零 | 原位复制 GPR rs1 到 FP rd |
| `FMV.X.W` | funct7 `0x70`、rs2/funct3 为零 | 原位复制 FP rs1 到 GPR rd |

在设备译码器里，opcode/funct7/funct3/rm 是外部上传代码的信任边界。`rm=001..100` 虽在更完整的 F 规范中有其它舍入意义，这个镜像仍要明确 fault，`rm=111` 动态模式也没有 FCSR 可依赖；保留编码 `101/110` 同样拒绝。`FMV` 要求 `rs2=0`，不能把任意高位忽略后仍搬运。非法编码的命令应报告 KERNEL_FAULT 与本次 fault_seq，不能推进成功 completed_seq。

`FLW/FSW` 的有效地址使用整数寄存器 rs1 与有符号十二位立即数相加，先按明确的 32 位地址语义处理，再检查四字节对齐和 BAR2 范围。FP 寄存器索引来自指令相应字段，不能因为 `FLW` 的 rd 位段与整数指令相同就写进 GPR 数组。若同一次 issue 有多条活动 lane，检查应覆盖该 issue 将访问的全部 lane；出现非法地址时不应发布本条命令的成功水位。此时已完成的更早指令可能留下局部 store，故错误路径不是整个 dispatch 的事务回滚。

对于 `FMV.X.W rd,fs1`，整数 rd 为 x0 时目标写回会被丢弃，但 FP 源仍要按编码读取；对于 `FMV.W.X fd,rs1`，源 rs1 为 x0 时读到整数零，而 fd 为 f0 时仍应写入。正是这两个交叉方向把 FP 编号与 GPR 编号分开，避免只给 `f1..f31` 分配空间的简化错误。测试程序选择 f0 承载 NaN 和负零的原始位，再通过 FSW 与 FMV.X.W 两条出口回传，不让算术结果掩盖原样搬运错误。后续的 `FADD.S` 或 `FMUL.S` 则必须重新按 FP 算术规则处理同一输入。

### 宿主浮点运算的限制

下面对照 RV32 浮点语义说明为什么不能直接用宿主 C `float` 代替：舍入、异常标志和特殊值处理都必须由指令实现明确约束。

先新增一个窄接口，让每条算术以两个原始 32 位输入和 `funct7` 进入 QEMU SoftFloat，并返回原始结果及本项目的五位标志。它不接收 C `float`，也不在全局进程里更改宿主舍入模式。当前只允许 FADD/FSUB/FMUL 的三个 funct7，译码器负责先拒绝不支持的 rm 和其它字段。

下面 1 段是完整的 `examples/tutorial/development/device/tu_fp.h`。

<!-- tu-source unit=10 path=device/tu_fp.h mode=replace part=1/1 -->
```c
#ifndef TU_FP_H
#define TU_FP_H

#include <stdbool.h>
#include <stdint.h>

/* Raw RV32F register bits. Each operation has its own SoftFloat status. */
bool tu_fp_binary(uint32_t funct7, uint32_t left, uint32_t right,
                  uint32_t *result, uint32_t *riscv_flags);

#endif
```
<!-- /tu-source -->

头文件只暴露一次二元运算需要的四个值，不让调用方拿到 QEMU 私有 `float_status` 对象。`riscv_flags` 输出的是本项目 BAR0 对外位序，不是 SoftFloat 的内部整数。一次 DISPATCH 中多 lane 的标志 OR 由解释器负责；helper 每调用一次只返回本次操作设置的异常。这样可分别审计算术位结果与 MMIO 寿命，而不会把上一 lane 的标志带到下一 lane 的舍入状态。

下面 1 段是完整的 `examples/tutorial/development/device/tu_fp.c`。

<!-- tu-source unit=10 path=device/tu_fp.c mode=replace part=1/1 -->
```c
#include "qemu/osdep.h"
#include "fpu/softfloat.h"
#include "tu_fp.h"

bool tu_fp_binary(uint32_t funct7, uint32_t left, uint32_t right,
                  uint32_t *result, uint32_t *riscv_flags)
{
    float_status status = {0};
    float32 value;
    int flags;

    if (!result || !riscv_flags)
        return false;
    set_float_rounding_mode(float_round_nearest_even, &status);
    set_float_detect_tininess(false, &status);
    set_flush_inputs_to_zero(false, &status);
    set_flush_to_zero(false, &status);
    set_default_nan_mode(true, &status);
    set_float_default_nan_pattern(0x40, &status);

    switch (funct7) {
    case 0x00U: value = float32_add(make_float32(left),
                                    make_float32(right), &status); break;
    case 0x04U: value = float32_sub(make_float32(left),
                                    make_float32(right), &status); break;
    case 0x08U: value = float32_mul(make_float32(left),
                                    make_float32(right), &status); break;
    default: return false;
    }
    *result = float32_val(value);
    flags = get_float_exception_flags(&status);
    *riscv_flags = ((flags & float_flag_inexact) ? 1U : 0U) |
                   ((flags & float_flag_underflow) ? 2U : 0U) |
                   ((flags & float_flag_overflow) ? 4U : 0U) |
                   ((flags & float_flag_divbyzero) ? 8U : 0U) |
                   ((flags & float_flag_invalid) ? 16U : 0U);
    return true;
}
```
<!-- /tu-source -->

`float_status` 在栈上逐次归零，随后显式设置 RNE、tininess-after、输入/输出不 flush 和默认 NaN；结果仍用 SoftFloat 的 `float32` 位容器，不经宿主硬件 FP。五项映射把 SoftFloat 内部 flag 翻译成 NX/UF/OF/DZ/NV 的对外位序，不能直接把内部位模式复制到 BAR0。`default_nan_pattern=0x40` 与测试期待的 canonical `0x7fc00000` 配对；原样 FLW/FSW/FMV 不调用此 helper，故保留 NaN payload 和负零。QEMU 原有 TCG SoftFloat 构建闭包提供 `fpu/softfloat.c`，本章只新增这个窄设备 helper，而不把生产 GPU 路径链接进开发版。

| 本项目位 | 十六进制 | 含义 | 当前子集能否产生 |
|---|---:|---|---|
| NX | `0x01` | 舍入时不精确 | 能 |
| UF | `0x02` | 微小且不精确 | 能 |
| OF | `0x04` | 溢出 | 能 |
| DZ | `0x08` | 除零 | 不能；当前无除法 |
| NV | `0x10` | 无效算术 | 能，如无穷加负无穷 |

`FP_FLAGS` 是本项目 BAR0 私有观察寄存器，不是 RISC-V FCSR；它按各 lane 真正执行过的 FP 算术结果 OR，不能预先根据输入表硬编码。DMA 不清零本次 dispatch 的标志，下一次 DISPATCH 与 reset 才清零。IEEE 异常通常仍生成结果和标志，不应误走 KERNEL_FAULT；例如最大有限数乘二得到正无穷及 OF|NX，而不是命令失败。相反非法 opcode、地址未对齐或不支持的 rm 是执行错误，必须走 faultseq/no-success fence 路径。

## 位型、数值与故障

普通算术程序对每卡、每轮、每 lane 选择四组二进制精确的 A，B 固定为 `0x40100000`（2.25）。上传前把三组输出灌入 sentinel，成功 fence 后先读 `FP_FLAGS=0` 与整数响应 `5*block`，再 D2H 逐 lane 比较 FADD/FSUB/FMUL 的原始位。不同卡号和轮次改变选行，不能只凭一项样本判定计算正确。

`fp_probe.S` 用 `FLW/FSW` 和 `FMV.W.X/FMV.X.W` 的两条原样路径保存 A 位型，再单独执行算术。sNaN、qNaN payload 和负零在原样路径不得改写，算术 NaN 则按 SoftFloat 的默认模式归一化为 `0x7fc00000`。精确 subnormal 不置 UF；最小 subnormal 乘二分之一应置 UF|NX；最大有限值乘二应置 OF|NX；正负无穷相加应置 NV。每项独立运行，逐项核对结果位、`FP_FLAGS` 和整数 `LOAD_COMPLETIONS=8*32`，其中同步 FP Load 不计数。FP 算术异常仍可得到成功 fence；不支持的编码或坏地址才进入 KERNEL_FAULT。

card0 的负例覆盖未对齐 FLW/FSW、不支持的 rm、保留 rm、FDIV 与 FMV 非零 rs2。坏代码经 DMA 上传并由合法 DISPATCH 执行；每例要求 fault_seq 对应本命令、成功完成水位保持，随后 reset 清 flags，最后用正常特殊值重跑。旧代错误或 pending 整数 LW 不得污染恢复程序；所有已用 ring 确认静止后才能释放 staging 页。

## 编译与测试

完成开发版 `TuWarp` 的 FP 原始寄存器、严格译码与 SoftFloat 标志映射后，分别运行单卡、六卡：

```bash
make -C examples/tutorial run UNIT=10 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=10 PROFILE=development DEVICES=6
```

预期累计 U00–U09 阶段通过后，出现 `TU U10 CHECK cards=N FP32 exact bits, IEEE flags and integer scoreboard bridge`、`TU UNIT PASS unit=10` 与 `TU RUN PASS unit=10 ... markers=11`。[RISC-V F 扩展规范](https://docs.riscv.org/reference/isa/unpriv/f-st-ext.html)给出编码与舍入依据。

## 可重放的完整源码增量

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u10/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=10 path=device/tu_device.c source=examples/tutorial/chapter_sources/u10/device/tu_device.c mode=replace -->
