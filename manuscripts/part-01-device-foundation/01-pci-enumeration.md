# 第01章：PCI枚举与BAR分配实现

> [U00](../preparation.md) 已经完成 RV64 CPU、OpenSBI 和 RVOS 的基本启动。U01 需要修改 `examples/tutorial/development/kernel/pci.c` 和 `examples/tutorial/development/device/tu_device.c`：前者在 RVOS 内核侧扫描 PCI 总线、识别设备并分配 BAR，后者在 QEMU 侧创建虚拟 GPGPU PCI 设备。

> `examples/tutorial/tests/kernel/stage01.c` 和 `examples/tutorial/tests/device/stage01.c` 是固定测试，不应该修改。完成后先用一张虚拟 GPGPU 验证，再用六张验证设备隔离和 BAR 地址分配；下一步是 [U02](02-sv39-vram.md)，将 BAR2 对应的显存窗口映射进 RVOS 地址空间。

## 本单元的可运行结果

U01 沿用 U00 的启动环境，让 RVOS 发现 QEMU 虚拟 GPGPU 并分配 BAR 地址。PCI 配置空间保存设备身份和资源信息，BAR 保存设备窗口的起始地址和属性。内核通过 ECAM 读写配置，探测窗口容量后分配并写回物理地址。单卡和六卡测试检查设备数量与地址分配。正式 RVOS 在 Sv39 启用后，先绑定 PLIC 与 IOMMU，再由 `ecam_probe` 核对供应者并调用 `pci_host_probe` 扫描根总线；BAR 分配与 PCI 设备发布完成后，`gpu_probe` 才按设备 ID 绑定 GPU。注册成功与 probe 成功分别记录，故障卡不占已绑定设备序号。本单元的 ECAM 地址取自 `support/tu_contract.h`。

从内核发现设备到访问设备窗口，可以按下面四步理解：

1. 身份识别：内核通过 ECAM 读取 Vendor ID 和 Device ID，确认 `0x1234:0x1337` 的虚拟 `tu-device`。
2. BAR 探测与分配：先关闭 IO/MEM 地址解码，再写全 1、读回大小 mask 并恢复原值；给 BAR0/2/4 分配满足大小和对齐要求的 guest 物理 MMIO 地址并回填，64 位 BAR 的高低槽成对处理。
3. 使能内存地址解码：将 PCI Command 的 bit 1（Memory Space Enable）置 1，设备才响应已分配窗口的内存访问。
4. CPU 访问设备：CPU 对 BAR 基址加偏移发起 MMIO，QEMU 的板级 PCI 主桥将访问路由到 `tu-device`；U02 建立 Sv39 后再验证 BAR0 数据读回。

| 已提供或新增的源 | 本次职责 | 固定观察 |
|---|---|---|
| `support/tu_main.c` | 先跑 U00，再调 S01 测试 | 两个有序阶段标记 |
| `reference/kernel/pci.c` | ECAM 读写、BAR 探测与分配 | BDF、地址、Command |
| `development/kernel/pci.c` | 需要自行完成的同一接口 | TODO 非零不假通过 |
| `reference/device/tu_device.c` | QOM `tu-device`、PCI identity/BAR | 原始配置空间读回 |
| `tests/kernel/stage01.c` | 内核端 1/6 卡矩阵 | `TU S01 CARD/CHECK` |
| `tests/device/stage01.c` | 设备属性与 BAR 标志 | `TU DEVICE S01 CHECK` |

这些文件与 U00 固定 CPU 底座构成累计程序。构建器分别选择 development 或 reference 的 kernel/device 模块，并以同一固定测试验证；development 的 TODO 失败时保持该 profile 的非零结果。`TU_CARD_COUNT=6` 是数组容量上限，实际 QEMU 拓扑由 `DEVICES=1/6` 决定。多设备矩阵复用同一实现，检查各卡对象是否隔离静态状态。

## 设备声明与PCI发现

设备端 `TYPE_TU_DEVICE` 对应命令行 `-device tu-device`，QOM 的每个实例持有一个 `PCIDevice`、BAR MemoryRegion 与自己的状态。PCI class 在 realize 前声明 vendor `0x1234`、device `0x1337` 等身份；BAR0/2/4 的属性则由 realize 中的 `pci_register_bar` 注册，不能混成一处。内核不知道 QEMU C 对象地址，只能从配置空间的身份字段找到它。这是“设备注册”与“驱动发现”分工：前者决定端点如何响应 PCI 配置访问，后者在 guest 上做实际探测。

接下来写入本阶段的 QEMU 端点，四块 `part=1/4` 到 `4/4` 依序拼接并替换 `examples/tutorial/development/device/tu_device.c`。U01 版本实现 PCI 身份与 BAR 声明，U02 加入显存 RAM，U03 加入 ring，U06 加入解释器。QOM realize 需要可工作的端点实现：保留 `error_setg(TODO...)` 会直接报错。第一块先声明每张卡的状态和只读控制信息。

### 设备完整源码

`examples/tutorial/development/device/tu_device.c` 的完整源码分为 4 段；依次拼接后，设备才能声明 PCI 身份和 BAR，并在 realize 时完成端点初始化。

<!-- tu-source unit=01 path=device/tu_device.c mode=replace part=1/4 -->
```c
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_ids.h"
#include "qom/object.h"
#include "../../../shared/gpgpu_abi.h"

#ifndef TU_STAGE
#error "TU_STAGE is required"
#endif
#define TYPE_TU_DEVICE "tu-device"
#define TU_BAR0_SIZE (1U << 20)
#define TU_BAR2_SIZE (4ULL << 30)
#define TU_BAR4_SIZE (1U << 16)
#define TU_STAGE_VERSION (0x54550000U | TU_STAGE)

OBJECT_DECLARE_SIMPLE_TYPE(TuDeviceState, TU_DEVICE)

struct TuDeviceState {
    PCIDevice parent_obj;
    MemoryRegion control;
    MemoryRegion vram;
    MemoryRegion doorbell;
    uint32_t unsupported_writes;
};

static uint64_t tu_control_read(void *opaque, hwaddr address, unsigned size)
{
    TuDeviceState *card = opaque;

    (void)size;
    switch (address) {
    case GPGPU_REG_DEV_ID: return GPGPU_DEV_ID_VALUE;
    case GPGPU_REG_DEV_VERSION: return TU_STAGE_VERSION;
    case GPGPU_REG_DEV_CAPS: return 0;
    case GPGPU_REG_VRAM_SIZE_LO: return (uint32_t)TU_BAR2_SIZE;
    case GPGPU_REG_VRAM_SIZE_HI: return (uint32_t)(TU_BAR2_SIZE >> 32);
    case GPGPU_REG_ERROR_STATUS:
        return card->unsupported_writes ? GPGPU_ERR_INVALID_CMD : 0;
    default: return 0;
    }
}
```
<!-- /tu-source -->

`TuDeviceState` 嵌入 PCI 基类并持有三个 MemoryRegion，因此每次 `-device tu-device` 创建独立对象。控制读给出设备 ID、按当前 TU_STAGE 编译的版本、CAPS=0、4 GiB 容量的低/高半以及不支持写的错误状态。BAR0 是 1 MiB，BAR2 是 4 GiB，BAR4 是 64 KiB；U01 的 BAR2 提供配置空间资源声明，数据 backing 在 U02 建立。下一块定义未支持写的拒绝结果，避免错误提交推进完成序号。

<!-- tu-source unit=01 path=device/tu_device.c mode=replace part=2/4 -->
```c
static void tu_unsupported_write(void *opaque, hwaddr address,
                                 uint64_t value, unsigned size)
{
    TuDeviceState *card = opaque;

    card->unsupported_writes++;
    qemu_log_mask(LOG_GUEST_ERROR,
                  "tu-device S%02d: unsupported MMIO write offset=0x%llx "
                  "value=0x%llx size=%u\n", TU_STAGE,
                  (unsigned long long)address, (unsigned long long)value,
                  size);
}

static const MemoryRegionOps tu_control_ops = {
    .read = tu_control_read,
    .write = tu_unsupported_write,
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

static const MemoryRegionOps tu_unbacked_ops = {
    .read = tu_unbacked_read,
    .write = tu_unsupported_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};
```
<!-- /tu-source -->

BAR0 只接受四字节访问，固定测试因此按寄存器宽度读取身份；U01 的 BAR2/BAR4 读返回阶段性缺省值。写入未支持区域会在该卡对象里计数并留下 QEMU guest-error，`COMPLETED_SEQ` 不前进且不触发 DMA。本阶段尚无 ring，缺省零值与命令成功是不同状态；`DEVICE_LITTLE_ENDIAN` 明确 MMIO 字节序，设备 wire 行为不依赖宿主字节序。

PCI BAR 的“大小”不是任意写个数字给 guest；设备定义 MemoryRegion 后，PCI 核心响应内核的 size-probe。对 64 位 BAR，低/高两个配置槽必须成对保留，不能把高半槽误当下一个独立 BAR。BAR2 的 `4GiB` 尤其需要高 32 位地址，若仍用 32 位变量累计，六张卡极可能别名到同一窗口。U01 不需要分配 24 GiB 实际宿主物理内存；BAR2 的稀疏 backing 在 U02 建立，不能在 realize 时为六卡逐张 memset 4 GiB。

| PCI BAR | 容量 | 编码属性 | 分配目标窗口 |
|---|---:|---|---|
| BAR0/1 | 1 MiB | 64 位、非 prefetch | 低 MMIO |
| BAR2/3 | 4 GiB | 64 位、prefetch | 高 MMIO |
| BAR4 | 64 KiB | 32 位、非 prefetch | 低 MMIO |

表中 BAR1/3 分别保存前一个 64 位 BAR 的高 32 位，与低槽合成同一资源。固定设备测试核对 vendor/device 和 BAR 标志，内核固定测试核对分配后地址、容量及 PCI Command。`CAPS=0` 标识本阶段能力集合；BAR4 已分配地址，但 U01 的 doorbell 写入返回未支持状态。

## ECAM地址构造

`examples/tutorial/support/tu_contract.h` 给出本章固定的 `PCIE_ECAM_BASE=0x30000000`，当前扫描 bus 0、device 0..31，先看 function 0 的 vendor。vendor 为 `0xffff` 表示此位置没有可用设备，于是跳过；若 header type 的多功能位为 1，才继续探 function 1..7。发现 `0x1234:0x1337` 时，`tu_pci_discover` 把 BDF、identity 与后续 BAR 信息写入调用者提供的 `TuPciDevice[]`。

下面开始给出 `development/kernel/pci.c` 的全部代码，四块依 `part=1/4` 到 `4/4` 原样拼接并以换行分隔，替换原来只返回零的 TODO 文件；不要在四块之间插入文中的解释文字。第一块包含完整 ECAM 访问与对齐辅助函数，后面三块分别探测 BAR、分配地址和枚举设备。标记只包住可写入源文件的代码，后续固定测试节选不会进入源文件。

### 内核完整源码

`examples/tutorial/development/kernel/pci.c` 的完整源码同样分为 4 段；按顺序拼接，可得到从 ECAM 读取配置空间、探测 BAR 到分配地址的内核枚举路径。

<!-- tu-source unit=01 path=kernel/pci.c mode=replace part=1/4 -->
```c
#include "tu_contract.h"

/* S01 implements its own ECAM/BAR discovery; the production path uses
 * DT-backed pci_host_probe().  This fixed board scans bus zero only. */
static volatile u8 *tu_cfg(u8 bus, u8 dev, u8 function, u16 offset)
{
    return (volatile u8 *)(PCIE_ECAM_BASE + ((u64)bus << 20) +
        ((u64)dev << 15) + ((u64)function << 12) + (offset & 0xfffU));
}

static u8 tu_read8(u8 bus, u8 dev, u8 function, u16 offset)
{
    return *tu_cfg(bus, dev, function, offset);
}

static u16 tu_read16(u8 bus, u8 dev, u8 function, u16 offset)
{
    return *(volatile u16 *)tu_cfg(bus, dev, function, offset & ~1U);
}

static u32 tu_read32(u8 bus, u8 dev, u8 function, u16 offset)
{
    return *(volatile u32 *)tu_cfg(bus, dev, function, offset & ~3U);
}

static void tu_write16(u8 bus, u8 dev, u8 function, u16 offset, u16 value)
{
    *(volatile u16 *)tu_cfg(bus, dev, function, offset & ~1U) = value;
}

static void tu_write32(u8 bus, u8 dev, u8 function, u16 offset, u32 value)
{
    *(volatile u32 *)tu_cfg(bus, dev, function, offset & ~3U) = value;
}

static u64 tu_align_up(u64 value, u64 alignment)
{
    return (value + alignment - 1U) & ~(alignment - 1U);
}
```
<!-- /tu-source -->

一个 function 的配置页为 4 KiB，所以 offset 取低 12 位；device 左移 15 位为每个 device 留八个 function 页面。`volatile` 保持配置访问可观察，各读写函数分别按 vendor 的 16 位与 BAR 的 32 位宽度对齐。当前板级拓扑扫描 bus 0；一张卡要求 BDF `0:1.0`，六张卡依次为 `0:1.0` 到 `0:6.0`。桥下递归枚举需要扩展扫描范围与资源分配规则。

下表列出常见 Type 0 PCI 配置头前 64 字节中的字段，偏移均相对于当前 function 的配置页起点。内核按字段宽度调用上面的 8、16 或 32 位 ECAM 访问函数，先读身份和头类型，再探测、分配 BAR，最后设置 Command。每个 BAR 槽占 32 位；64 位 BAR 使用连续两槽保存同一个窗口的地址，例如 BAR0/1 或 BAR2/3，并非两个独立窗口。

| 寄存器 | 偏移 | 宽度 | 说明 |
|---|---:|---:|---|
| Vendor ID | `0x00` | 16 位 | 厂商 ID |
| Device ID | `0x02` | 16 位 | 设备 ID |
| Command | `0x04` | 16 位 | 命令寄存器，bit 1 使能 MEM 地址解码 |
| Status | `0x06` | 16 位 | 状态寄存器 |
| Header Type | `0x0e` | 8 位 | 头类型与多功能标志 |
| Interrupt Line | `0x3c` | 8 位 | 中断线编号 |
| Interrupt Pin | `0x3d` | 8 位 | 中断引脚编号 |
| BAR0–BAR5 | `0x10`–`0x24`，每隔 4 字节一槽 | 每槽 32 位 | 基地址寄存器；64 位窗口占连续两槽 |

配置读取宽度也重要：vendor/device 和 Command 是 16 位，header type、interrupt pin 是 8 位，BAR 是 32 位。`pci.c` 将 offset 按访问宽度对齐，再从 ECAM 取值；如果把整个配置页复制为普通 RAM 快照，写 all-ones 探测 BAR 后可能读不到 QEMU 动态返回的 size mask。U01 对端点做的是标准配置访问，不需要先向 BAR0 发私有 GPU 命令。只有完成身份、BAR 分配与 MEM decode 后，后续设备窗口读写才有确定地址。

## BAR探测与解码

枚举到目标卡后，`tu_pci_discover` 先保存 PCI Command，再关闭 IO/MEM 地址解码，避免探测写入被设备当成可访问的窗口地址。`tu_probe_bar` 对每个 BAR 写全 1、读回设备给出的大小掩码，再恢复原来的低槽和必要时的高槽；64 位 BAR 必须合并两个 32 位读数。计算容量时先遮掉 type/prefetch 标志位，再对非零掩码按位取反加 1；BAR 寄存器平时保存的是地址和标志，容量来自这次探测。探测完成后，分配函数才用得到的 size 决定写回哪个客体物理地址。

<!-- tu-source unit=01 path=kernel/pci.c mode=replace part=2/4 -->
```c
static int tu_probe_bar(TuPciDevice *card, u32 index)
{
    u16 offset = PCI_CFG_BAR(index);
    u8 bus = card->bus, dev = card->dev, function = card->func;
    u32 low = tu_read32(bus, dev, function, offset);
    bool io = (low & PCI_BAR_SPACE_IO) != 0;
    bool wide = !io && (low & PCI_BAR_TYPE_MASK) == PCI_BAR_TYPE_64;
    u32 mask = io ? ~3U : ~15U;
    u32 high = wide ? tu_read32(bus, dev, function, offset + 4U) : 0;
    u64 size_bits;

    tu_write32(bus, dev, function, offset, ~0U);
    if (wide)
        tu_write32(bus, dev, function, offset + 4U, ~0U);
    size_bits = tu_read32(bus, dev, function, offset) & mask;
    if (wide)
        size_bits |= (u64)tu_read32(bus, dev, function, offset + 4U) << 32;
    else if (size_bits)
        size_bits |= 0xffffffff00000000ULL;
    tu_write32(bus, dev, function, offset, low);
    if (wide)
        tu_write32(bus, dev, function, offset + 4U, high);

    card->bar[index].size = size_bits ? ~size_bits + 1U : 0;
    card->bar[index].is_64 = wide;
    card->bar[index].is_io = io;
    card->bar[index].prefetch = !io && (low & PCI_BAR_PREFETCH);
    return wide ? 2 : 1;
}
```
<!-- /tu-source -->

`tu_probe_bar` 的输入是卡和 BAR 槽号，输出是 `card->bar[index]` 中的容量、宽度、IO 与 prefetch 属性，以及该资源占用的槽数。IO 与 memory BAR 的地址位掩码不同；调用者先关闭 MEM/IO decode，函数才写全 1 读取大小掩码，并在返回前恢复原 low/high。64 位 BAR 的高半参与容量计算，返回 2 使外层跳过同一资源占用的后一槽；BAR0/1 和 BAR2/3 因此各是一个窗口，不是四个窗口。测试检查探测出的容量：若 BAR2 的高半 mask 读错，4 GiB 可能被算成零或其它大小，即使其地址非零也不能通过。

| 探测项目 | BAR0 | BAR2 | BAR4 |
|---|---:|---:|---:|
| size | `0x00100000` | `0x0000000100000000` | `0x00010000` |
| width | 64 位 | 64 位 | 32 位 |
| prefetch | 否 | 是 | 否 |
| 内核是否作为 IO BAR | 否 | 否 | 否 |

`tu_probe_bar` 已把容量写入 `bar->size`，`tu_assign_bars` 接下来为每个已实现的 BAR 窗口选择互不重叠的客体物理 MMIO 地址，并写回 PCI 配置寄存器。例如首卡 BAR0 容量为 1 MiB，从低区 `0x40000000` 起分配后，CPU 可在 MEM decode 开启时通过 `[0x40000000,0x40100000)` 访问该设备窗口。BAR0/1 和 BAR2/3 各表示一个 64 位窗口，后一槽只保存地址高半，BAR4 则独占一个 32 位槽。容量为零表示该槽没有实现，函数直接跳过。

`next32` 和 `next64` 都是 `u64` 类型的“下一可用地址”，分别指向低、高 MMIO 区。64 位且标记为允许预取（prefetch）的 BAR2 选择高区；64 位但非 prefetch 的 BAR0 与 32 位 BAR4 选择低区。选定区间后，函数先把下一可用地址向上对齐到 size 的整数倍，再确认对齐计算没有溢出且整个 `[address, address + size)` 落在窗口内。IO BAR、非二的幂容量、算术溢出或剩余空间不足均导致错误，检查未通过时不会写当前 BAR。

<!-- tu-source unit=01 path=kernel/pci.c mode=replace part=3/4 -->
```c
static int tu_assign_bars(TuPciDevice *card, u64 *next32, u64 *next64)
{
    for (u32 index = 0; index < 6;) {
        PciBar *bar = &card->bar[index];
        u32 slots = bar->is_64 ? 2U : 1U;
        u64 *next = bar->is_64 && bar->prefetch ? next64 : next32;
        u64 limit = next == next64 ? PCIE_MMIO_HIGH_BASE + PCIE_MMIO_HIGH_SIZE
                                    : PCIE_MMIO_BASE + PCIE_MMIO_SIZE;
        u64 address;
        u32 flags;

        if (!bar->size) {
            index += slots;
            continue;
        }
        if (bar->is_io || (bar->size & (bar->size - 1U)) ||
            *next > ~0ULL - (bar->size - 1U))
            return -1;
        address = tu_align_up(*next, bar->size);
        if (address < *next || address > limit || bar->size > limit - address)
            return -1;
        flags = (bar->is_64 ? PCI_BAR_TYPE_64 : 0) |
                (bar->prefetch ? PCI_BAR_PREFETCH : 0);
        tu_write32(card->bus, card->dev, card->func, PCI_CFG_BAR(index),
                   (u32)address | flags);
        if (bar->is_64)
            tu_write32(card->bus, card->dev, card->func,
                       PCI_CFG_BAR(index) + 4U, (u32)(address >> 32));
        bar->addr = address;
        *next = address + bar->size;
        index += slots;
    }
    return 0;
}
```
<!-- /tu-source -->

内存 BAR 低 4 位保存 type/prefetch 等属性，对齐和完整区间检查通过后，函数把地址低 32 位与这些 flags 按位或，写入当前 BAR。若 `bar->is_64`，地址高 32 位写入后一槽，`slots=2` 使循环跳过这个槽，不把 BAR1/3 再当独立窗口分配。函数还保存 `bar->addr`，把所选区的 `*next` 更新为 `address+size`，所以下一窗口以及下一张卡都从已占用区间之后寻找地址。

全部槽处理成功时 `tu_assign_bars` 返回 0；IO BAR、非二的幂容量、算术溢出或空间不足时返回 -1。`tu_pci_discover` 收到 -1 后恢复当前卡的原 Command 并返回 0，让固定测试拒绝本次枚举。此前已经写回的 BAR 和处理过的卡不会撤回，因此返回 0 不能被理解成一次完整回滚。

## MMIO窗口职责

低 MMIO 从 `0x40000000` 起，大小 `0x40000000`（1 GiB）；高 MMIO 从 `0x400000000` 起，大小 `0x800000000`（32 GiB）。BAR0 和 BAR4 从低区各取一个满足自身容量对齐的区间，BAR2 从高区取 4 GiB 区间；对齐可能在前一窗口末尾与下一窗口起点之间留下未用空隙。六卡 BAR2 起点依次为 16、20、24、28、32、36 GiB，末尾仍在高窗口 48 GiB 边界以内。这些数值是 CPU/PCI 地址空间中的窗口位置，不表示内核分配了等量宿主 RAM；U02 才为访问到的显存页面建立稀疏 backing。

```text
card ordinal 0 -> PCI dev 1 -> BAR2 0x400000000
card ordinal 1 -> PCI dev 2 -> BAR2 0x500000000
card ordinal 2 -> PCI dev 3 -> BAR2 0x600000000
...
card ordinal 5 -> PCI dev 6 -> BAR2 0x900000000
```

这组地址由 `PCIE_MMIO_HIGH_BASE + ordinal*TU_VRAM_SIZE` 推出，固定内核测试逐卡检查等式。第一张卡的 BAR2 从 `0x400000000` 占到 `0x500000000`，写回高半地址后，`next64` 变成第二张卡的起点 `0x500000000`；高半写漏或每卡重置下一可用地址都会使等式失败。低 BAR 的固定测试逐项检查窗口边界；分配函数保存每次的 `address+size`，使后续低 BAR 不与已分配区间重叠。逐 pair 的独立断言若需加入，应作为新的固定测试明确列出。

分配完成后内核把 `PCI_CMD_MEM_SPACE` 置位，允许设备响应 BAR 地址访问，并保留原 Command 的其它位；当前新建端点初态的 `PCI_CMD_BUS_MASTER=0` 因而保持为零。MEM decode 允许 CPU 访问设备窗口，BME 允许设备主动发起总线访问，两者方向不同。U03 在真实 DMA 前启用并读回 BME；U01 保持 MEM on、BME off 作为未授权 DMA 负例的前置状态。枚举函数保留原 Command 位，不主动清理已有设备的 BME。

<!-- tu-source unit=01 path=kernel/pci.c mode=replace part=4/4 -->
```c
u32 tu_pci_discover(TuPciDevice *out, u32 capacity)
{
    u64 next32 = PCIE_MMIO_BASE, next64 = PCIE_MMIO_HIGH_BASE;
    u32 count = 0;

    if (!out || !capacity)
        return 0;
    for (u8 dev = 0; dev < 32; ++dev) {
        u16 vendor0 = tu_read16(0, dev, 0, PCI_CFG_VENDOR_ID);
        u8 functions;

        if (vendor0 == PCI_INVALID_VENDOR)
            continue;
        functions = (tu_read8(0, dev, 0, PCI_CFG_HEADER_TYPE) & 0x80U)
                  ? 8U : 1U;
        for (u8 function = 0; function < functions; ++function) {
            u16 vendor = tu_read16(0, dev, function, PCI_CFG_VENDOR_ID);
            u16 device = tu_read16(0, dev, function, PCI_CFG_DEVICE_ID);
            TuPciDevice *card;
            u16 original_command;

            if (vendor != GPGPU_VENDOR_ID || device != GPGPU_DEVICE_ID)
                continue;
            if (count == capacity)
                return count;
            card = &out[count];
            for (u32 byte = 0; byte < sizeof(*card); ++byte)
                ((u8 *)card)[byte] = 0;
            card->bus = 0;
            card->dev = dev;
            card->func = function;
            card->vendor_id = vendor;
            card->device_id = device;
            original_command = tu_read16(0, dev, function, PCI_CFG_COMMAND);
            tu_write16(0, dev, function, PCI_CFG_COMMAND,
                       original_command & ~(PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE));
            for (u32 index = 0; index < 6;)
                index += tu_probe_bar(card, index);
            if (tu_assign_bars(card, &next32, &next64) != 0) {
                tu_write16(0, dev, function, PCI_CFG_COMMAND, original_command);
                return 0;
            }
            /* S01 enables memory decoding only; bus mastering arrives with DMA. */
            tu_write16(0, dev, function, PCI_CFG_COMMAND,
                       original_command | PCI_CMD_MEM_SPACE);
            card->int_pin = tu_read8(0, dev, function, PCI_CFG_INT_PIN);
            ++count;
        }
    }
    return count;
}
```
<!-- /tu-source -->

`tu_pci_discover` 先看 function 0 是否存在，仅当 header 声明多功能时才扫描 function 1..7。命中目标身份后，它清零一个输出槽，保存该卡原 Command，关闭地址解码并探测 BAR，再调用 `tu_assign_bars` 写回窗口地址；成功时以原 Command 为基础打开 MEM，当前新建端点的 BME 初态仍是零。返回的 count 只统计实际找到且完成分配的卡，`capacity` 只限制输出数组长度，不能把 `TU_CARD_COUNT=6` 当成发现数。若分配函数返回 -1，发现函数恢复当前卡的原 Command 并返回 0；已经写入的 BAR 和此前各卡配置不会撤销，所以这个返回值表示本次枚举失败，不表示配置空间已整体回滚。

## 枚举卡数核验

`tests/kernel/stage01.c` 让 `tu_pci_discover(tu_devices,TU_CARD_COUNT)` 返回实际数量，只接受本轮配置的一张或六张；`TU_CARD_COUNT=6` 本身并不能充当结果。每个数组项都核对 bus0、dev=i+1、function0、identity、三组容量、高 BAR2 公式和低 BAR 范围。它还经 ECAM 重新读 PCI Command，拒绝 MEM off 或 BME on。设备侧固定测试另从 ECAM 重读 vendor/device；BAR 宽度、IO/prefetch 属性目前仍依据发现函数写入的 `card->bar` 缓存。

> **示意片段**：示意 PCI 探测结果进入设备表及后续卡数检查。

```c
tu_device_count = tu_pci_discover(tu_devices, TU_CARD_COUNT);
if (tu_device_count != 1U &&
    tu_device_count != TU_CARD_COUNT)
    return -1;
for (u32 i = 0; i < tu_device_count; ++i) {
    const TuPciDevice *card = &tu_devices[i];
    if (card->dev != i + 1U ||
        card->bar[2].addr !=
            PCIE_MMIO_HIGH_BASE + i * TU_VRAM_SIZE)
        return -1;
}
```

这段是 S01 测试的简化骨架，完整版本还核对 BAR0/4、Command 与 identity。若只挂一张而枚举函数始终返回 6，测试会在第 2–6 项读到错误 BDF 或无效资源；若挂六张而实现只存第一张，实际数量不匹配。设备测试从 ECAM 重读 vendor/device，BAR 属性则检查 `TuPciDevice` 中的发现缓存。外层运行器核对串口 CARD BDF 与 `DEVICES` 参数，形成对实际拓扑和输出顺序的第二层检查。

单卡正常串口依次给出 S00 CHECK/PASS、`TU S01 CARD bdf=0:1.0 ...`、设备 CHECK、`TU S01 CHECK cards=1 PCI endpoints, BAR sizing and MEM decode` 和 S01 PASS。六卡改变 CARD 行数、BDF 序列与 `cards=6`，沿用同一内核算法。若只有 BDF 文本而缺设备 CHECK，检查设备侧读取；若 S01 CHECK 已出现而外层拒绝，检查设备数和 marker 顺序。BUILD PASS 验证构建，CARD 与设备 CHECK 才验证实际 QEMU 拓扑。

| 失败症状 | 先查 | 不应先归因 |
|---|---|---|
| `cards=0` | ECAM 基址、identity、device class | BAR2 DMA |
| size 为零/异常 | all-ones 探测与高半 BAR | S 态 PLIC |
| BAR2 地址重复 | `next64` 推进、64 位写回 | GPU kernel |
| MEM off | Command 恢复/置位顺序 | Sv39 页表 |
| BME on | U01 误提前开放 bus master | U03 已启动 |
| BAR0/4 范围异常 | 低窗口游标与各自容量对齐 | 高 BAR2 一定错误 |
| 单卡过、六卡败 | ordinal/BDF、共享静态游标/状态 | 第一个程序无法启动 |

表中每项指向 U01 的 PCI 配置与资源分配层；本章故障定位先看端点身份、BAR 和枚举数量。遇到 `cards=0` 时，先用 QEMU 配置和原始 ECAM identity 核对端点注册，再看内核筛选条件。遇到六卡高地址错误时检查 64 位 BAR probe 与地址游标，保持 BAR2 的 4 GiB 容量。固定测试核对数量、资源范围和已实现的错误路径。

## 开发版端点生命周期

实现 `development/device/tu_device.c` 时，第一件事是声明一个以 `PCIDevice` 为父对象的 QOM 类型，而不是在 host 全局地址建六个静态 BAR 数组。QEMU 创建每张 `-device tu-device` 时都会分配独立实例，并把 `TuDeviceState` 作为每次 MMIO 操作的 `opaque` 传给回调。即使 U01 还没有真正的 ring，`unsupported_writes` 也应存于该实例而非文件静态变量；后续 S02 原始负例需要按卡看到不支持写的错误。设备类型 registration 只让 QEMU 认识名字，真正 BAR 注册发生在 PCI realize 中。

在 `tu_device_realize` 内，先构造 BAR0 的 IO MemoryRegion，再把它注册到 BAR0/1；随后构造 S01 暂不承载数据的 BAR2 IO region，注册到 BAR2/3；最后构造 BAR4 doorbell region 并注册到 BAR4。当前三个 region 都以 `OBJECT(card)` 为 owner，普通 PCI 对象销毁由 QOM/PCI 层管理；本阶段没有额外 worker、timer 或热插拔流程。若任一区域的长度与 BAR 声明不一致，内核 size-probe 会得到错误容量，而这不是在 guest `pci.c` 里硬编码正确数字就能修好的。

<!-- tu-source unit=01 path=device/tu_device.c mode=replace part=3/4 -->
```c
static void tu_device_realize(PCIDevice *pdev, Error **errp)
{
    TuDeviceState *card = TU_DEVICE(pdev);

    (void)errp;
    memory_region_init_io(&card->control, OBJECT(card), &tu_control_ops,
                          card, "tu-control", TU_BAR0_SIZE);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &card->control);

    memory_region_init_io(&card->vram, OBJECT(card), &tu_unbacked_ops,
                          card, "tu-vram-unimplemented", TU_BAR2_SIZE);
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH, &card->vram);

    memory_region_init_io(&card->doorbell, OBJECT(card), &tu_unbacked_ops,
                          card, "tu-doorbell-unimplemented", TU_BAR4_SIZE);
    pci_register_bar(pdev, 4, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &card->doorbell);
    pdev->config[PCI_INTERRUPT_PIN] = 1;
}
```
<!-- /tu-source -->

这块按 BAR0、BAR2、BAR4 顺序完成每卡 QEMU PCI resource 注册：前两个都是 64 位 memory BAR，BAR2 另带 prefetch，BAR4 是 32 位 memory BAR。U01 的 `tu_unbacked_ops` 处理尚无显存 backing 的阶段性访问，U02 再建立稀疏 backing 并验收数据读写。`card` 同时是 MemoryRegion owner 与回调 opaque，使六张卡的控制状态各自独立。BAR2 占 4 GiB 地址窗，S01 只建立资源声明和受检回调。

<!-- tu-source unit=01 path=device/tu_device.c mode=replace part=4/4 -->
```c
static void tu_device_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *pci = PCI_DEVICE_CLASS(klass);
    DeviceClass *device = DEVICE_CLASS(klass);

    (void)data;
    pci->realize = tu_device_realize;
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

这块是 QOM 类型注册的完整结尾，`class_init` 将 realize、vendor/device、revision 和 display class 同时挂到 PCI class。`instance_size` 让 QEMU 为每张卡申请私有状态；如果只注册 TYPE 名而漏了 PCI identity，ECAM 扫描无法匹配目标。`INTERFACE_PCIE_DEVICE` 声明当前端点用于 PCIe 拓扑，但不自动赋予 U03 DMA 功能。QOM 的元数据在 host 侧，RVOS 内核仍只能经 ECAM 读取标准配置寄存器。

U01 的 BAR0 read 可以公布设备 ID、版本、capability=0 与 VRAM size 高低寄存器，但本轮固定测试主要从配置空间取证；不应把寄存器的只读回值说成完整控制面。BAR0 和 BAR4 写在 TU_STAGE<3 的设备端会计入 unsupported 并给 guest-error 日志，而不是静默“成功提交”。这个边界能防止后续 U02 把随意写 doorbell 误看成 DMA。等 U03 引入 ring 时，同一个设备源按阶段加入明确处理分支，不让 U01 借用生产 KMD。

| 设备源中的入口 | U01 需做什么 | 不能替代的下一步 |
|---|---|---|
| `tu_device_register` | 注册 QOM 名称 | 启动 guest PCI 枚举 |
| `tu_device_class_init` | 填 PCI identity 与 realize | 给 BAR 分配 guest 地址 |
| `tu_device_realize` | 建 BAR MemoryRegion | 实现 BAR2 backing 或 DMA |
| `tu_unsupported_write` | 明确记录未支持命令 | 返回成功 fence |

四个入口从创建对象到响应配置空间逐步形成端点。`PCI_CLASS_DISPLAY_3D` 填入 PCI 类别字段；U01 固定测试核对 vendor/device 与 BAR 标志，class 若需纳入门禁还要增加对应字段断言。设备侧与内核侧共同使用 shared ABI 常量，避免同一寄存器或标志出现两份定义。

## 单卡与六卡分配

以第一张卡为例，`next64=0x400000000` 已按 BAR2 的 4 GiB 容量对齐，所以写入的起点仍是 `0x400000000`，分配后下一可用地址变为 `0x500000000`。第二张卡从这个地址开始；第六张从 `0x900000000` 开始并结束于 `0xa00000000`，仍小于高窗口的 `0xc00000000` 上界。连续的地址检验覆盖了 64 位加法、窗口上界和 BAR 高 32 位写回，单查“BAR2 地址非零”无法发现这些错误。若每张卡都重置 `next64`，第一张可通过而后续卡会与它占用同一区间。

低窗口从 `next32=0x40000000` 开始；每张卡先给 1 MiB 的 BAR0 选地址，再给 64 KiB 的 BAR4 选地址，二者各按自己的 size 对齐。每次成功后都把 `next32` 写成该窗口的末尾，所以后续 BAR0/4 的起点不会落进已占用区间，必要的对齐还可能留下空隙。固定测试检查每个低 BAR 位于窗口范围；若要独立检验区间不相交，可在固定测试增加两两区间相交断言。

```text
next32 = 0x40000000; next64 = 0x400000000
for each matched 0x1234:0x1337 card:
    probe BAR sizes with decode temporarily off
    align and assign BAR0/BAR4 from next32
    align and assign BAR2 from next64
    restore Command with MEM enabled; fresh endpoint BME remains off
```

这张状态图抽出单卡 BAR 分配的关键转移。实际源码按 BAR index 0..5 遍历，64 位 BAR 占用连续两个槽，两个地址游标按所选窗口分别更新。`tu_pci_discover` 受调用者 capacity 约束，容量为一张时只写一个数组元素；固定调用给六张容量，实际发现数仍由拓扑决定。

配置空间写入与 BAR MMIO 访问处于不同验收时点。U01 在 Bare 模式下分配 BAR 并开启 MEM decode，固定测试聚焦 ECAM 与资源分配；此时物理地址访问 BAR 在架构上可行。[U02](02-sv39-vram.md) 建立 supervisor-only Sv39 identity 映射后，再以 CPU MMIO 验证寄存器和显存哨兵。这样两章的观察差异由页表状态与固定测试范围解释。

## 实施顺序与错误入口

实现时先完成 QEMU 端的 PCI identity 与 BAR 声明，再写内核 ECAM 枚举，让内核能够找到实际挂载的设备。随后补齐 BAR 大小探测、原值恢复与两个资源游标，最后开启 MEM decode；当前新建端点的 BME 保持初始零值。先用一张卡检查发现与分配，再用六张卡检查游标能否连续推进，可把单卡实现错误与多卡地址冲突分开定位。

探测期间，`tu_probe_bar` 保存 BAR 原值，读回大小 mask 后立即恢复；64 位 BAR 的高低槽成对处理。若后续地址分配失败，`tu_pci_discover` 恢复当前卡原来的 Command 并返回零。已经写入的 BAR 地址和此前处理过的卡保持当时配置，固定拓扑的资源窗口则足以容纳六张卡。

出现 `cards=0` 时，先检查 QEMU 是否挂载 `tu-device`、PCI identity 是否正确，再核对 ECAM 地址和匹配条件。若单卡通过而六卡失败，重点检查资源游标是否被逐卡重置，以及 BAR2 高半地址是否正确写回。发现数和 BAR 地址正确后，再检查 Command 是否满足 MEM=1、BME=0；具体运行命令与验收标记见下一节。

## 项目运行与证据

在 Ubuntu 24.04 上从仓库根目录用同一单元分别选择一张和六张设备。`PROFILE=reference` 选择已实现的对照模块；`PROFILE=development` 在 U01 的 kernel/device TODO 未完成前应非零，不能回退生产 PCI 枚举或设备。内部 `TU_STAGE=1` 是编译出的设备功能等级，命令行 `UNIT=01` 是一次累计程序选择；guest 成功时已有 S00、S01 两个阶段 PASS，外层只对本次单元给一个运行判定。

```bash
make -C examples/tutorial run UNIT=01 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=01 PROFILE=development DEVICES=6
make -C examples/tutorial run UNIT=01 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=01 PROFILE=reference DEVICES=6
```

reference 矩阵分别给出 `TU RUN PASS unit=01 profile=reference devices=1 markers=2 serial=...` 与 `devices=6 markers=2`。development 在本页源码完成后独立执行，当前 TODO 骨架保持非零结果。保留命令、profile、设备数、source fingerprint、编译源清单、串口日志和退出码，可把每次结果对应到当前 `pci.c`、`tu_device.c` 及实际拓扑。构建器可运行在自己的 Ubuntu 环境，私有验证服务器不参与 fork 的接口合同。

U01 建立的是 bus 0 上每张卡的 PCI 身份、三个 MMIO 窗口地址，以及 QOM 对各卡 PCI/MemoryRegion 的持有关系；此时没有 DMA 页或 Sv39 页表需要释放。固定测试对一张与六张卡重读配置空间，先看实际 count 和 BDF，再看 BAR 容量、地址及 MEM 位，以确定哪一步配置失败。[U02](02-sv39-vram.md) 使用 U01 写入的 BAR 起点建立监督态映射，再把 BAR2 窗口中的偏移交给 VRAM 分配器。
