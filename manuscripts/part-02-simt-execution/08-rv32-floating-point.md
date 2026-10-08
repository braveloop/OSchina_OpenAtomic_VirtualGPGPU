# U08：RV32 浮点子集、精确位结果与异常标志

> 本页 `tu-source mode=replace` 保留 U08 浮点指令与异常标志的历史完整文件片段，按 `part` 重放本章程序；现行参考实现以 `examples/tutorial/reference/` 为准。

U07 的整数记分牌已使延迟 LW 与其它 warp 前进有可观察顺序；U08 在同一设备取指路径中增加受检 RV32 FP32 子集。`device/tu_fp.h/.c` 用 SoftFloat 计算并映射异常标志，`tu_simt.c` 与 `tu_device.c` 按本章范围处理 FLW、FSW、位搬运及整数寄存器交互；固定 `fp_arith.S`、`fp_probe.S` 和 `tests/units/u08.c` 核对原始位型与响应顺序。构建器只对两份新 GPU 程序选择 RV32IF+Zicsr，前驱程序仍使用各自受检 ISA 子集。

```bash
make -C examples/tutorial run UNIT=08 PROFILE=development DEVICES=1
```

这条命令会构建一份包含 U00–U08 前驱测试的累计镜像；若某阶段 TODO 未补完，仍须非零退出。先用一张卡排查指令编码、精确位结果和 FP flags，再以六卡验证设备实例之间不误共享 FP 状态。固定 C 测试只上传 raw `u32` 位型与检查回传，真正算术必须发生在设备端 SoftFloat 路径。此时 U08 device 尚在独立审查与服务器首测中，下面的可抄代码也必须待隔离 development 重放后才算验证。

[U07](07-warp-scoreboard.md) 让普通整数 `LW` 的结果延迟到模型周期到期后写回，并按真实读写寄存器建立依赖。U08 在同一累计内核与设备基础上构建新的程序：每个 lane 增加 32 个 FP32 寄存器，解释几条单精度加载、存储、算术和原始位搬运指令。上传的 RV32 指令在 QEMU 设备中逐 lane 产生可复核的 32 位结果。固定测试从输入位型、DMA、DISPATCH、fence、D2H、异常标志与错误恢复六个侧面约束实现。

本章只接受显式 RNE 舍入的 `FADD.S`、`FSUB.S`、`FMUL.S`，以及 `FLW`、`FSW`、`FMV.W.X`、`FMV.X.W`。RNE 是“最接近，正好居中取偶数”的 IEEE 舍入方式；它不能被默认宿主 CPU 当前舍入状态代替。`f0` 是可写浮点寄存器，与整数 `x0` 恒零的规则不同。`FDIV`、FMA、FCSR、动态舍入模式和完整 RISC-V F 扩展都不在这个镜像的能力边界内。

## 前驱条件与本章的可观察结果

U08 的内核侧仍使用 [U03](../part-01-device-foundation/03-ring-dma-irq.md) 的 ring、PCI DMA 和 64 位成功 fence，也沿用 [U06](06-cta-shared-barrier.md) 的 `grid=1`、`block=32/64/128` 几何。本章不引入新的用户态 GPU UAPI，也不把 RV32 程序编译成 RV64 内核函数。新增 GPU `.S` 文件单独按 RV32IF+Zicsr/ILP32 编译成 ELF32，再只提取 `.text` 并作为只读 blob 链入 RV64 固定测试；U04–U07 的 RV32I+Zicsr 程序仍保持原来的 ISA 选项。一次成功的 U08 运行必须先通过全部前驱固定测试，随后才打印自己的 `TU UNIT PASS unit=08`。

| 地址或对象 | 本章用途 | 生命周期与边界 |
|---|---|---|
| BAR2 中的代码、参数和数组 | 由内核使用 H2D/D2H 传送 | 从 guest staging 页经 PCI DMA 进入本卡 backing |
| 每 lane 的 `f0..f31` | FP32 原始 32 位寄存器 | 一次 DISPATCH 的设备执行状态；下次重新初始化 |
| 整数 pending `LW` | U07 的一组/warp 延迟响应 | 仍按 GPR 依赖与 16 模型周期完成 |
| `TU_REG_FP_FLAGS` | BAR0 `0xF001C` 的只读 u32 | 本 DISPATCH 清零、逐 lane 算术 OR、reset 清零 |
| DMA staging 页 | 内核侧每次只暂存一段 | 各卡串行复用，所有有效 ring reset 后释放 |

本章的浮点接口定义 RV32 指令编码、舍入和异常位语义。32 个 FP 寄存器在 `TuWarp` 的每 lane 状态里独立保存，分支执行掩码仍由前驱 SIMT 解释器选择。`FLW/FSW` 是本设备模型的同步 BAR2 访问，不增加 U07 的整数 `LOAD_COMPLETIONS`；它们仍须通过地址的四字节对齐与范围检查。后文所有数值都用 `u32` 十六进制比较，避免 RV64 用户/内核无软件浮点链接库时意外生成 `libgcc` helper。

BAR0 读寄存器增加明确的 FP_FLAGS 返回值，读取本卡 `simt_stats.fp_flags`。设备在每次 DISPATCH 前清零整块统计，reset 也清理；无需随 QEMU 进程共享全局浮点状态。这十段完整设备源同时保留前驱的 ring、DMA、IRQ 与其它统计口，不把异常位变成可写控制寄存器。

<!-- tu-source unit=08 path=device/tu_device.c mode=replace part=1/10 -->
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

`TuDeviceState` 每卡保存 BAR0 控制、BAR2 VRAM、BAR4 doorbell 以及本次 `simt_stats`。U08 的 FP 异常位也属于该统计对象，不能设成进程全局浮点状态。4 KiB DMA 暂存页继续服务 PCI 传输，和解释器逐 lane 的 FLW/FSW 不混用。十段同路径源码按编号拼接才是完整 `tu_device.c`。

<!-- tu-source unit=08 path=device/tu_device.c mode=replace part=2/10 -->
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

`tu_update_intx` 仅在锁存 IRQ 与使能位相交时拉起 PCI INTx，ACK 后重新计算电平。`tu_fault` 累积错误、记录本次故障序号并停 ring；故障字段保存当前停环命令的诊断状态。`tu_ring_configured` 验证使能、容量幂二、descriptor 对齐及 BAR2 内的范围。浮点译码在合法 DISPATCH 到达解释器后起作用。

<!-- tu-source unit=08 path=device/tu_device.c mode=replace part=3/10 -->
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

`tu_dma_command` 检查 descriptor、序号、单页 guest RAM、VRAM offset 与 PCI bus-master 许可。H2D/D2H 经 4 KiB 暂存页调用真实 PCI DMA，`MEMTX_OK` 才表示总线传输成功。ring 入口在配置无效或故障锁存时不继续取命令。U08 的 FP 访存是后续解释器访问 BAR2，不是另一类 PCI DMA descriptor。

<!-- tu-source unit=08 path=device/tu_device.c mode=replace part=4/10 -->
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

`tu_ring_tick` 按 head/tail 取 descriptor，先核版本和递增 seqno。DISPATCH 前清零整块 `simt_stats`，因此 FP_FLAGS 不会继承上一条程序的异常；解释器失败记 KERNEL_FAULT。DMA 成功锁存 DMA_DONE，DISPATCH 成功锁存 KERNEL_DONE。只有成功命令更新 completed_seq，故障后的早期显存写入不构成成功完成。

<!-- tu-source unit=08 path=device/tu_device.c mode=replace part=5/10 -->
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

`tu_reset` 取消已排队的 ring bottom half，并清 ring 配置、IRQ、错误、序号及所有 SIMT/FP 计数。`reset_generation` 前进后，guest 可区分旧完成水位与新设备代。INTx 随已清的状态撤销，但 VRAM 未被逐字清空。FP 寄存器属于单次解释器调用，不应在这里维护跨命令的全局副本。

<!-- tu-source unit=08 path=device/tu_device.c mode=replace part=6/10 -->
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
<!-- /tu-source -->

`tu_control_read` 从本卡返回设备身份、ring、错误、IRQ、完成/故障序号及既有 SIMT 计数。U07 的 LOAD_COMPLETIONS 等观察口继续对应解释器统计，而非 PCI DMA 次数。新增 FP_FLAGS 会在后续同一 switch 中返回真实 `simt_stats.fp_flags`。读 BAR0 不推进指令执行，也不能代替 fence 成功确认。

<!-- tu-source unit=08 path=device/tu_device.c mode=replace part=7/10 -->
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
<!-- /tu-source -->

`FP_FLAGS` 是本卡当前 DISPATCH 的只读异常位，和 SCOREBOARD_WAITS 等现有字段一起暴露在 BAR0。RESET、IRQ_ENABLE/ACK 与 ring 配置仍是独立写路径，guest 不能写入或清除 FP 算术结果。ring base 在启用后若被改动仍记 RING_FAULT。固定测试应在相应 fence 后读取 FP_FLAGS，下一次 DISPATCH 会将其清零。

<!-- tu-source unit=08 path=device/tu_device.c mode=replace part=8/10 -->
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
<!-- /tu-source -->

`RING_TAIL` 更新前检查队列容量及序号推进，非法值会记 RING_FAULT。BAR4 doorbell 只接受 offset0 的 32 位1，并要求 ring 配置有效且未故障。BAR0 `MemoryRegionOps` 将读写宽度限定为四字节，FP_FLAGS 因而是一个 32 位只读观察值。此处没有新增可由软件控制的浮点舍入寄存器。

<!-- tu-source unit=08 path=device/tu_device.c mode=replace part=9/10 -->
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
<!-- /tu-source -->

`tu_device_realize` 注册控制、稀疏 VRAM 和 doorbell 三个 PCI BAR，初始化 VRAM 后创建 ring bottom half。空读 doorbell 返回零；exit 取消并删除 BH，再撤销 INTx。VRAM RAM 初始化失败会走 `errp`，不继续发布没有后备存储的设备。U08 FP 寄存器和 SoftFloat 临时状态不在设备 realize 时分配全卡共享实例。

<!-- tu-source unit=08 path=device/tu_device.c mode=replace part=10/10 -->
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
<!-- /tu-source -->

PCI 类绑定 realize/exit、vendor/device ID 与 3D 显示类别，`type_init` 注册 `tu-device` QOM 类型。多个设备实例分别拥有自己的 MMIO、VRAM 和统计对象。十段拼接的完整文件保留了前驱 ring 机制，只在读观察口里公开 FP 异常位。这个注册动作本身不执行任何 RV32 浮点指令。

这个私有偏移使用已提供的 `TU_REG_FP_FLAGS=0xF001C`，位于现有 BAR0 的受检控制窗口。内核在本条 DISPATCH 的 fence 成功后读取它，DMA 命令既不产生 FP 异常也不清上一条统计。若非法指令触发 fault，计数可以反映之前实际执行的操作，但不代表命令成功退休。复位后应读回零，再提交已知正确的程序证明下一代没有沿用旧异常。

### 为什么“输入位型”比十进制输入更适合此处

FP32 的一个字由符号位、八位指数和二十三位尾数组成；十进制书写往往先经宿主语言解析和舍入，容易把测试对象提前改掉。例如 `0x00000001` 是最小正 subnormal，不应为了构造输入而在 RV64 C 中写一个浮点字面量；`0x80000000` 是负零，按普通整数打印或浮点相等比较都不足以保留它与正零的差异。固定测试把这些值作为 `u32` 搬入 DMA staging 页，设备里的 `FLW` 才解释其 FP32 含义。结果同样按 `u32` 回传与比较，测试代码无需实现第二套浮点运算来“验证”第一套。

参数头保存 BAR2 内偏移，QEMU 宿主虚拟地址与 RVOS CPU 页表虚拟地址分别属于其它地址域。`tu_unit_copy` 把每个输入段先复制到一页 guest 物理 staging，再提交 `GPGPU_CMD_DMA`；设备通过 PCI DMA 取到 guest 字节并写本卡 VRAM。算术执行时的 `FLW` 再按 BAR2 偏移读本卡后备存储，所以同一套测试可在一或六个独立设备实例上运行。后续 GPUVA 与缓存状态分别由其专属接口和门禁约束。

| BAR2 相对偏移 | 固定测试中的对象 | 最长占用与冲突边界 |
|---:|---|---|
| `0xB0000` | `fp_arith` 的 RV32 `.text` | 不超过一页、四字节对齐 |
| `0xB1000` | `fp_probe` 的 RV32 `.text` | 与第一份代码分离 |
| `0xB2000` | 五或六个 `u32` 参数 | 每次 dispatch 前由 H2D 覆盖 |
| `0xB3000` / `0xB4000` | A、B 输入 | 各最多 128 个 `u32` |
| `0xB5000` / `0xB6000` / `0xB7000` | 算术输出 | 每数组最多 128 个 `u32` |
| `0xB8000` / `0xB9000` | FP 原样、整数原样输出 | probe 时各 32 个 `u32` |
| `0xBA000` | 坏代码上传区 | 不覆盖两份正向程序 |

每个偏移都小于 `TU_MAPPED_VRAM_SIZE=16MiB`，单段不超过 `TU_DMA_PAGE_BYTES=4096`，因此既符合当前 CPU 映射，也符合 U03 的单页 DMA 约束。参数中的地址指向本卡 BAR2 偏移；若把卡0的绝对 CPU BAR2 base 放进卡1参数头，设备地址检查会拒绝。坏代码复用固定上传区但保持正向代码字节，故障和 reset 后原 probe 程序仍可检验恢复。这个布局负责固定程序隔离，BO/GPUVA 的用户可见所有权由后续单元定义。

## 指令编码怎样进入当前解释器

### 对现有解释器做受检 FP 增量

下面十一段按编号拼接成完整的 `examples/tutorial/development/device/tu_simt.c`，覆盖 U07 同名文件。每次 DISPATCH 的 `TuWarp` 保存原始 FP32 寄存器位，原有整数 pending LW、分歧、CTA shared 与两代屏障仍在同一解释器中。这里只加入列明的 FP 指令和跨域 GPR RAW/WAW 关系，不预装其它 RISC-V F 指令。reference 的既有单/六卡结果不能替代本页 development 源码的独立验证。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=1/11 -->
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

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=2/11 -->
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

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=3/11 -->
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

先引入 SoftFloat helper，并为每个 lane 增加 32 个原始 FP 位寄存器。`TuInstructionUse` 对 FLW/FSW 只标记真实的整数地址寄存器，算术 opcode 不凭偶然相同的编号碰 GPR scoreboard。FMV.W.X 读 GPR 而写 FP，FMV.X.W 读 FP 而写 GPR，因此 U07 的 RAW/WAW 仍保护 t4/t5。`f0` 可写，不能沿用整数 `x0` 的恒零特殊处理。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=4/11 -->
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

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=5/11 -->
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

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=6/11 -->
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

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=7/11 -->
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

`FLW/FSW` 要求各自 opcode 与 funct3 的合法组合，并恢复有符号十二位地址偏移。`FADD.S`、`FSUB.S`、`FMUL.S` 只接受显式 rm=RNE，`FMV` 还要求 rs2 为零。动态舍入或 FDIV 不属于当前子集，译码直接失败。此处先筛编码；逐 lane 地址与算术结果仍在执行路径完成。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=8/11 -->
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

`BAR` 继续登记本代同 PC 到达，等待 warp 不会越过屏障；整数 LW 仍先校验整组地址才安装 pending。FP 的 FLW 不占这条整数 pending 槽，不能混入 U07 LOAD_COMPLETIONS。前驱分支/CTA 语义与浮点新指令共处同一个执行循环。错误返回不能发布成功 seqno。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=9/11 -->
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

逐 lane 执行时，FLW/FSW 用原始 32 位字访问 BAR2，地址仍经四字节对齐与范围校验。FMV 只复制位，保留 NaN payload 与负零；f0 可以作为真实目的寄存器。三种算术才调用 `tu_fp_binary`，并把本次 lane 的异常位 OR 入 `fp_flags`。这些 FP 同步访问不产生 U07 整数 pending 响应。

执行层让 FLW/FSW 使用原始 `u32` 位型访问 BAR2，地址仍须四字节对齐且完整位于显存范围。FMV 两个方向只复制位，不让 NaN payload 经过 SoftFloat 算术归一化；f0 是合法目的。真正的 FP 算术才调用 `tu_fp_binary`，按 active lane 的结果逐项 OR `stats->fp_flags`。这些 FP 同步访存不安装 U07 整数 pending LW，也不增加 `LOAD_COMPLETIONS`。

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=10/11 -->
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

<!-- tu-source unit=08 path=device/tu_simt.c mode=replace part=11/11 -->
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

<!-- tu-source unit=08 path=device/tu_simt.h mode=replace part=1/1 -->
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

/* U04 uses a uniform PC, U05 groups lanes by PC, and U06 schedules up to
 * four independent warps with CTA-local shared state. Stores before a fault
 * may be visible, but a failed dispatch has no success fence. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats);

#endif
```
<!-- /tu-source -->

`TuSimtStats` 在已有 split/issue/整数 load 统计后增加 `fp_flags`，保存本次 DISPATCH 各 lane FP 算术异常位的 OR 结果。`tu_fp_binary` 每次返回一条操作的结果和异常，解释器才累计到此字段。FLW/FSW/FMV 原样位搬运不调用算术 helper，不能凭输入是 NaN 就预置异常。设备 reset 或下次 DISPATCH 清整块结构，避免跨命令污染。

`fp_flags` 是本次 dispatch 的 OR 结果，不是当前 lane 的 SoftFloat status；helper 返回单操作 flag 后，解释器才把它累入这里。对正常四组精确分数它应为零，对同一命令中多 lane 的异常则按位合并。整数 `LOAD_COMPLETIONS` 仍只统计 U07 的延迟 LW，FP 同步 FLW 不改变这个字段。下一步需要在实际 opcode 译码和寄存器使用表里把整数、浮点读写明确分开。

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

下面是算术程序的核心，省略的前缀是五次参数 `LW`、`mhartid` 与各数组地址计算。

```asm
flw     f1, 0(a1)
flw     f2, 0(a2)
fadd.s  f3, f1, f2, rne
fsub.s  f4, f1, f2, rne
fmul.s  f5, f1, f2, rne
fsw     f3, 0(a3)
fsw     f4, 0(a4)
fsw     f5, 0(a5)
ebreak
```

两条 `FLW` 将数组中的 32 位原值放入 `f1/f2`，之后三条算术各产生独立结果，三个 `FSW` 分别写入独立输出数组。RNE 明写在 `.S` 中，设备须按实际编码字段选择舍入方式。最后的 `EBREAK` 在本软件 GPU 模型中使当前 lane 退出。全部活动 lane 正常退休且无故障后，ring 发布成功 fence 和 KERNEL_DONE。

### 为什么不能直接用宿主 C `float`

先新增一个窄接口，让每条算术以两个原始 32 位输入和 `funct7` 进入 QEMU SoftFloat，并返回原始结果及本项目的五位标志。它不接收 C `float`，也不在全局进程里更改宿主舍入模式。当前只允许 FADD/FSUB/FMUL 的三个 funct7，译码器负责先拒绝不支持的 rm 和其它字段。

下面 1 段是完整的 `examples/tutorial/development/device/tu_fp.h`。

<!-- tu-source unit=08 path=device/tu_fp.h mode=replace part=1/1 -->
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

<!-- tu-source unit=08 path=device/tu_fp.c mode=replace part=1/1 -->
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

QEMU 软件设备运行在宿主进程中，但宿主 C `float` 受编译器、目标指令集、舍入控制和 NaN 传播实现影响。固定测试要求 subnormal、溢出、sNaN 与带 payload 的 qNaN 都有明确位结果和异常位，故设备侧需要独立的 SoftFloat 状态，而不是把 `u32` 强转成 `float` 算一下。每次操作应设置 RNE、tininess-after-rounding、输入/输出不 flush、default NaN 模式及 `0x40` 默认模式字节，然后把 SoftFloat 原始异常位显式映射到本项目公开的 `FP_FLAGS`。状态必须属于本次操作或本次 dispatch，不能借 QEMU 进程全局浮点环境隐式传播。

| 本项目位 | 十六进制 | 含义 | 当前子集能否产生 |
|---|---:|---|---|
| NX | `0x01` | 舍入时不精确 | 能 |
| UF | `0x02` | 微小且不精确 | 能 |
| OF | `0x04` | 溢出 | 能 |
| DZ | `0x08` | 除零 | 不能；当前无除法 |
| NV | `0x10` | 无效算术 | 能，如无穷加负无穷 |

`FP_FLAGS` 是本项目 BAR0 私有观察寄存器，不是 RISC-V FCSR；它按各 lane 真正执行过的 FP 算术结果 OR，不能预先根据输入表硬编码。DMA 不清零本次 dispatch 的标志，下一次 DISPATCH 与 reset 才清零。IEEE 异常通常仍生成结果和标志，不应误走 KERNEL_FAULT；例如最大有限数乘二得到正无穷及 OF|NX，而不是命令失败。相反非法 opcode、地址未对齐或不支持的 rm 是执行错误，必须走 faultseq/no-success fence 路径。

SoftFloat 状态里的 exception bit 编码和本项目的五个 MMIO 位不一致，这不是重命名宏就能解决的差异。设备执行每个 lane 的浮点运算后，应只取该次操作设置的位，逐一映射为 NX、UF、OF、DZ、NV，再与当前 dispatch 累积值 OR；此前 lane 的异常不会改变后一 lane 的舍入模式。默认 NaN 的 `0x7fc00000` 来自已约定的 SoftFloat 模式，而原样 FMV 搬运不应访问这个 canonicalization 路径。一次新的 DISPATCH 清零 `FP_FLAGS` 后，输入若全为普通精确分数，读回必须严格等于零，不能带着上一次 sNaN 案例留下的 NV。

| 时间点 | FP flags | U07 整数 Load 响应 | ring 成功水位 |
|---|---|---|---|
| 参数与代码 H2D 结束 | 沿用上次 dispatch 终态 | 沿用上次终态 | DMA 自身的 seq 可完成 |
| 新 DISPATCH 开始 | 清零 | 清零 | 尚未完成本条 seq |
| 参数头 `LW` 返回 | 不变 | 每个活动 lane 增一次 | 仍未完成 |
| `FLW`、FMV/FSW | 不变 | 不把 FP Load 算进去 | 仍未完成 |
| FP 算术真的执行 | OR 本次映射后的 flags | 不变 | 仍未完成 |
| 全部 lane 正常结束 | 保持最终值 | 保持最终次数 | 发布 completed 与 KERNEL_DONE |

这张时序表把 DMA seq 与 DISPATCH seq 分开，防止“已经复制完输入”被读成“GPU 计算已经结束”。`FP_FLAGS` 在 fence 成功后读取，外层用 `mmio_acquire()` 保证可见性；随后才执行 D2H 复制结果。D2H 会再推进 DMA 命令自己的成功水位，但不能清掉刚才的 FP 统计。发生 fault 时只记录 fault_seq 和错误原因，不能用最后一次正常 FP 输出代替本次失败命令的完成证据。

## 普通算术：各卡各 lane 的输入如何变化

`tests/units/u08.c` 的普通轮逐卡使用 `card`、`round` 和 `lane` 选取四个二进制精确的 A 值，B 固定为 `2.25`。每个 block=32/64/128 做两轮，输出数组先写 `0xdeadbeef`，再通过 H2D 送入 BAR2；这个 sentinel 防止未写位置碰巧保留上轮正确结果。设备执行后，内核先等待 fence 并读 `FP_FLAGS` 与 U07 整数 Load 计数，再 D2H 回收三组结果。普通输入均不会产生舍入异常，所以标志必须为零。

| A 原始位 | A 十进制 | B 原始位 | 加法位 | 减法位 | 乘法位 |
|---:|---:|---:|---:|---:|---:|
| `3fc00000` | 1.5 | `40100000` | `40700000` | `bf400000` | `40580000` |
| `40000000` | 2.0 | `40100000` | `40880000` | `be800000` | `40900000` |
| `40200000` | 2.5 | `40100000` | `40980000` | `3e800000` | `40b40000` |
| `40400000` | 3.0 | `40100000` | `40a80000` | `3f400000` | `40d80000` |

例如 `card=0,round=1,lane=2` 得到 `(0+1+2)&3=3`，A 为 `3.0`，因此加/减/乘依次应写 `0x40a80000`、`0x3f400000`、`0x40d80000`。下一轮或另一卡改变索引，不允许设备从单个例子缓存输出。五条参数头 `LW` 是真实 U07 整数 Load，故成功时 `LOAD_COMPLETIONS=5*block`；随后的两条 `FLW` 是同步 FP Load，不可误计为 `7*block`。数值对了但完成计数错，说明整数与 FP Load 边界尚未实现正确。

| 当前 block | 参数 LW 的 lane 级完成次数 | 每次普通执行的输出字数 | 两轮间必须变化的来源 |
|---:|---:|---:|---|
| 32 | 160 | 96 | round 与 lane 的 A 行选择 |
| 64 | 320 | 192 | round 与 lane 的 A 行选择 |
| 128 | 640 | 384 | round 与 lane 的 A 行选择 |

输出字数是三组数组各含 `block` 个元素，不是 BAR2 总分配尺寸，也不是 PCI DMA 描述符数量。普通程序依次读五个参数偏移，因此 32 线程有 `5*32=160` 个整数 LW 响应；把三条 FP 算术也加入这个计数会把“指令条数”和“整数 Load 返回的 lane 数”混为一谈。六卡测试使用同一固定代码但每卡不同 `card` 行选择，因而能排查设备实例之间错误共享后备存储。即便四个 A 值重复轮转，三种结果数组和两个轮次仍需逐 lane 比较，而不能只采样第一个元素。

> **示意片段**：说明浮点测试按卡、轮次和 lane 选择不同输入行。

```c
u32 row = (card + round + lane) & 3U;
a[lane] = tu_u08_normal[row][0];
b[lane] = 0x40100000U;
add[lane] = sub[lane] = mul[lane] = 0xdeadbeefU;
/* H2D 参数/数组；DISPATCH；wait；读 flags 与整数 LW 统计；D2H */
if (add[lane] != tu_u08_normal[row][1] ||
    sub[lane] != tu_u08_normal[row][2] ||
    mul[lane] != tu_u08_normal[row][3])
    return -1;
```

节选把一个 lane 的输入选择和末端断言放在一起，完整 `tu_u08_arithmetic` 会逐项检查每次传输和 fence 的返回值。`row` 同时改变三种运算的期望，而 B 不变，因此表中每行都能独立复算。输出不是 CPU 直接写出的预期：CPU 只灌 sentinel 和检查回传，实际三份结果必须由 RV32 FP 指令生成。若 D2H 或 wait 失败，函数返回非零，不应继续把尚未完成的数据当成结果比较。

## 特殊位型：原样搬运和浮点运算是两条路径

普通分数不能检验 NaN 传播、subnormal 舍入、符号零或异常映射，所以第二个真实 GPU 程序 `fp_probe.S` 在同一 dispatch 内同时做原样搬运与选定算术。参数头有六条整数 `LW`，分别指向 A、B、算术结果、原样 FP 存储、原样整数存储以及运算选择位。程序先 `FLW` 两个 FP 源，再由 `LW t4` 与 `FMV.W.X f0,t4` 构造整数待完成 Load 的 RAW；`FSW f1` 独立观察 FLW 读出的原始位。随后 `LW t5` 与 `FMV.X.W t5,f0` 构造 WAW，经同位置 CTA BAR 排空在途响应后才把 t5 写到输出，再根据选择位做一次 FADD 或 FMUL。

> **示意片段**：示意 RV32 浮点程序从设备内存加载操作数。

```asm
flw     f1, 0(a1)
flw     f2, 0(a2)
lw      t4, 0(a1)
fmv.w.x f0, t4
fsw     f1, 0(a4)
lw      t5, 0(a2)
fmv.x.w t5, f0
.word   0x0000002b
sw      t5, 0(a5)
beq     a6, x0, .Ladd
fmul.s  f3, f1, f2, rne
jal     x0, .Lstore
.Ladd:
fadd.s  f3, f1, f2, rne
.Lstore:
fsw     f3, 0(a3)
ebreak
```

`f0` 在这里特意承载 `LW t4` 的原始 A 位，证明它不能被错误地硬接成浮点零；`f1` 则保留 FLW 自己的原始 A 位。若 `FMV.W.X` 越过尚未完成的 t4，整数回传会错；若 `FMV.X.W` 越过 t5 的未完成写回，迟到的 B 响应可能覆盖应为 A 的整数结果，所以 BAR 排空后再存 t5。`FLW` 的地址来自六条参数 `LW`，即使它自身同步，也必须受参数地址的 GPR RAW 约束。`FSW` 的 rs2 是 FP 源而非 GPR，算术的 FP 源/目的编号也不能被错译成整数记分牌依赖。

| A | B | 操作 | 结果 | `FP_FLAGS` | 要区分的边界 |
|---:|---:|---|---:|---:|---|
| `3f800000` | `33800000` | ADD | `3f800000` | NX=1 | 半个末位以下舍入 |
| `00800000` | `3f000000` | MUL | `00400000` | 0 | 精确 subnormal 不设 UF |
| `00000001` | `3f000000` | MUL | `00000000` | UF|NX=3 | 非零结果被舍入为零 |
| `7f7fffff` | `40000000` | MUL | `7f800000` | OF|NX=5 | 最大有限值溢出 |
| `7f800000` | `ff800000` | ADD | `7fc00000` | NV=16 | 正负无穷相加无效 |
| `7f800001` | `3f800000` | ADD | `7fc00000` | NV=16 | sNaN 经算术静音 |
| `7fc12345` | `3f800000` | ADD | `7fc00000` | 0 | qNaN 算术默认 NaN |
| `80000000` | `40000000` | MUL | `80000000` | 0 | 负零符号保留 |

每个表行独立运行一次 32-lane dispatch，所有 lane 使用相同异常案例，因而 `FP_FLAGS` 的 OR 结果应与单行预期完全相同，不靠“至少包含某位”的松散检查。原样 FP 存储和整数存储还必须逐 lane 等于 A 的原始位；例如 sNaN `0x7f800001` 在 FMV/FSW 路上仍是这个位型，只有参与 ADD 后才变成 canonical `0x7fc00000` 并置 NV。qNaN payload 同理在原样搬运时保留，在算术默认 NaN 路径上归一化。每轮有六次参数 `LW` 加 t4/t5 两次主体 `LW`，所以应有 `LOAD_COMPLETIONS=8*32=256`，不能把两个 `FLW` 也加进去。

特殊值矩阵在 card0 检查八种 rawbit；普通算术矩阵则逐卡逐轮变化输入，检查各卡的数据地址、DMA 和 IRQ 隔离。前者用固定输入与官方 FP 规则逐项比对，后者用变化输入暴露共享缓冲或卡 ordinal 错误。跨卡异常统计需要在每张卡上增加相应特殊值断言，本章不以 card0 结果代替它。

`fp_probe.S` 除最终算术结果外还回传 `raw` 和 `integer` 两组 A 位，故 D2H 后每 lane 有三个独立观察点。`raw` 来自 `FLW f1` 后的 `FSW f1`，`integer` 则经过整数 LW、`FMV.W.X f0` 和 `FMV.X.W`，两条原样路径来源不同。假设 A 是 sNaN、B 是普通 1.0，`raw` 和 `integer` 仍应为 `0x7f800001`，`result` 则为 `0x7fc00000`，flags 为 NV。若三个输出全变成 canonical NaN，说明原样路径被算术化；若只有 `integer` 变成 B，说明整数 t5 的 WAW 控制失效。若结果和值都正确而 flags=0，则 SoftFloat 异常传播到 BAR0 的路径有问题。

### IEEE 标志为何要按原始位断言

`0x00800000 * 0x3f000000` 正好得到 `0x00400000`，尽管结果是 subnormal，仍是精确运算，故不设 UF。最小 subnormal 乘二分之一则无法保留非零 bit，舍入为正零并置 UF|NX；只测结果零而不测标志会漏掉这个差别。最大有限值乘二得到无穷，不能把 OF 单独置起却忘了 NX。负零乘正二仍应输出负零位型，若通过十进制 `==0.0` 检查就失去符号信息。

QEMU SoftFloat 的内部标志位编码不是这里 BAR0 `NX/UF/OF/DZ/NV` 的公开位序，因此不能直接把内部 status 整数写进 MMIO 寄存器。对每个参与算术的 lane，应先获取本次操作的 SoftFloat flags、按对应关系映射，再 OR 到 dispatch 统计；原样 FMV/FLW/FSW 不触发算术异常。当前没有除法，故 DZ 位在全部正向案例中都必须为零，而不是虚构一个已通过的除零演示。更多指令和舍入模式要有独立实现与测试后才能扩展能力声明。

## 错误命令与完成水位分开观察

`tests/units/u08.c` 只在 card0 运行坏代码，六卡矩阵中的其它卡仍跑完整普通数值与 IRQ。六项故障分别覆盖未对齐 FLW、未对齐 FSW、已定义但不支持的 rm=001、保留 rm=101、不支持的 FDIV 和 `FMV.W.X` 的非零 rs2。坏指令字经 `tu_dispatch_upload` 的真实 DMA 路径写入单独的 BAR2 代码区，再以合法 `grid=1,block=32,shared=0` 提交。因此若命令失败，应归因于 GPU 指令译码或地址，不应是内核提前拒绝了几何。

| 固定编码 | 命中路径 | 不能被误判的成功行为 |
|---|---|---|
| `00200293`, `0002a087` | t0=2 后 FLW f1,0(t0) | 未对齐读取不得返回零当正常值 |
| `00200293`, `0012a027` | t0=2 后 FSW f1,0(t0) | 未对齐写入不得发布成功 fence |
| `00001053` | FADD.S，rm=001 | 不能静默按 RNE 执行 |
| `00005053` | FADD.S，保留 rm=101 | 不能按支持的舍入模式执行 |
| `18000053` | FDIV.S | 本级未支持的标准 F 指令，报 KERNEL_FAULT |
| `f0100053` | FMV.W.X，rs2=1 | 不能忽略必须为零的字段 |

故障检查在上传完成后先读取旧 `COMPLETED_SEQ`，再提交本条 DISPATCH，要求 `KERNEL_FAULT`、`fault_seq` 命中当前 seq，且成功完成水位保持原值。每次错误后执行 ring reset 并读回 `FP_FLAGS=0`，六项负例全部结束后再跑一个正常特殊值案例验证恢复；这条恢复路径只在 card0 运行，不把错误向其它卡虚构复制。设备在 fault 前可能已经发生部分 store，所以这里没有“命令事务回滚”承诺；固定断言针对成功水位与可重新运行的生命周期。若 reset 失败，清理函数保留 DMA 页、打印 cleanup 失败并返回非零，不能让设备继续访问已释放的内核物理页。

未对齐读写分别用 t0=2 构造，故障来自 FP 访存的地址检查，而不是普通整数 LW 的地址检查。`rm=001` 在标准 F 中并非保留编码，但本镜像只实现 `rm=000` 的显式 RNE，所以它是“有效标准编码、当前子集不支持”；`rm=101` 才是保留舍入字段。`FDIV.S` 属于另一条未实现的标准 F 指令，`FMV.W.X` 的非零 rs2 则是格式验证，不能因为运算结果似乎能搬运就忽略高字段。故障类型最终都统一为 KERNEL_FAULT，但诊断时应根据 `item` 对应的源指令和 faultseq 判断是哪条命令失败。

复位后是否立刻释放 staging 页要看涉及的全部 ring 是否确认停止，而不只看最后一个坏命令已经返回。固定测试按卡初始化 `TuRing`，失败清理统一遍历本次已碰到的卡逐个 reset；任一 reset 失败就保留页并返回非零。这里没有外部并发 worker 晚到模型，不能把 QEMU 同步 bottom half 的 reset 结果泛化为所有异步 DMA 取消语义。成功清理时才调用 `dma_free_pages`，使宿主设备不可能继续通过旧 guest 物理地址访问已释放页。

> **示意片段**：说明失败命令与最后完成序号分别验收。

```c
old_completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                               GPGPU_REG_COMPLETED_SEQ_HI);
tu_dispatch_launch_geometry(ring, TU_U08_BAD_CODE,
                            TU_U08_ARGS, 1U, 32U, 0U, &seqno);
tu_unit_expect_fault(ring, seqno, old_completed,
                     GPGPU_ERR_KERNEL_FAULT);
tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
```

这是固定负例的关键状态序列，完整函数逐项核对返回值并标注 `item`。旧完成水位在坏 DISPATCH 提交前读出，不能在 fault 后拿新的 seq 当基线。`tu_unit_expect_fault` 同时检查设备错误位、faultseq 和完成水位，任何一项不符都返回失败。reset 后读零标志并重跑正常程序，才能把“本次没有误完成”与“下一代还能工作”分开验证。

## 从 development 模块推进到可执行程序

`development/device/tu_simt.c` 的未实现部分必须在已完成 U01–U07 前驱后，扩展每 lane FP 原始寄存器与受检译码，而不能从生产设备目录直接链接现成实现。先确认整数 LW 与 GPR scoreboard 的读取/写入集合：`FLW` 读整数 rs1，`FSW` 读整数 rs1、FP rs2；三种算术不读写 GPR；`FMV.W.X` 读 GPR rs1；`FMV.X.W` 写 GPR rd，但 rd=x0 不构成 WAW。每个参与 lane 在自己的 FLW/FSW 访问前检查对齐与范围；实现按 lane 依次读写，较后 lane 失败时较前 lane 的 store 可能已可见。本章不提供整组回滚，故 fault 只保证不发布成功 fence，不能说明输出未变；最后还须接通标志、reset 清理与非法编码拒绝。

| 实施位置 | 必须形成的状态 | 失败时应留下的证据 |
|---|---|---|
| FP opcode 解码 | 严格区分整数/FP 寄存器编号 | 非法 rm/funct7/rs2 走 KERNEL_FAULT |
| `TuWarp` lane 状态 | `f[32]` 原始位，含可写 f0 | 原样搬运 bit 与算术输出可分别核对 |
| SoftFloat 调用 | 本地 RNE、tininess-after、default NaN | 精确结果与映射后 FP_FLAGS |
| BAR0 私有状态 | 只读 flags，dispatch/reset 清零 | DMA 后仍能读本次算术标志 |
| U07 依赖解码 | 只对真实 GPR 源/目的检测 RAW/WAW | t4/t5 与 FMV 的输出保持 A 位 |
| fault/reset | 不推进成功水位，清本次统计 | 重跑不沿用旧 NaN/错误状态 |

表中各项由固定程序或坏代码约束，验收范围是列出的 RV32F opcode、位型和 flags。`f0` 与 `x0` 的差异、同步 `FLW` 与延迟整数 `LW` 的差异，都由 probe 程序及完成计数联合检查。模型按软件 Warp 执行并记录确定性结果；编码、舍入及异常位的参照是 [RISC-V F 扩展官方规范](https://docs.riscv.org/reference/isa/unpriv/f-st-ext.html)。后续数值算子会在这个已验收子集上建立各自的形状和容差。

## 复现命令、断言与未验证状态

```bash
make -C examples/tutorial run UNIT=08 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=08 PROFILE=development DEVICES=6
```

每条命令选择同一 U08 累计程序在指定设备拓扑上的固件与设备构建，`DEVICES=1/6` 分别检验一卡和六卡。reference guest 先出现 S00–S04、U05–U07 的累计 PASS，再出现 `TU U08 CHECK cards=N FP32 exact bits, IEEE flags and integer scoreboard bridge` 与 `TU UNIT PASS unit=08`；外层汇总 `TU RUN PASS unit=08 ... markers=9`。development 仍须独立完成前驱 TODO，按自己的源码和构建产物取得运行证据；未实现分支保持非零失败。

若普通算术结果错而 flags 为零，先查 RV32 `.text` 是否按 F ISA 编译并正确嵌入，再核对每 lane 的参数偏移和 SoftFloat 结果写回。若原样输出改变 NaN payload，却算术结果正确，应查 `FMV/FLW/FSW` 是否错误经过算术 canonicalization；若特殊结果正确但 flags 位序错，应查 SoftFloat 到 BAR0 的显式映射。若 `LOAD_COMPLETIONS` 多出每 lane 两次，说明同步 FLW 被错算成延迟整数 LW；若 t5 结果偶发变成 B 位，则是 FMV.X.W 的 GPR WAW 未阻止晚到响应。故障后恢复失败时沿 faultseq、reset 清旗、pending 清除与 DMA staging 页寿命逐项排查。

U08 的固定指令集覆盖本章列出的 RV32 FP 子集，验收同时核对原始位结果、SoftFloat 异常标志和整数 LW 的晚到写回边界。未列入的 FDIV、FMA 与额外舍入模式没有对应设备分支或数值断言；复现须保留本次 RV32 blob、固件与源码指纹。[U09](09-worker-dispatch.md) 在已有单 CTA 算术与依赖语义上加入多 CTA 分配、两个宿主 Worker 和 Reset 后的命令级收口。
