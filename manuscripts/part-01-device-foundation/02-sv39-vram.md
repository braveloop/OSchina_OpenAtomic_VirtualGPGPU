# U02：让 Sv39 安全访问设备窗口并复用 VRAM 偏移

> 本页 `tu-source mode=replace` 按 `part` 保存 U02 时的 MMIO、VRAM 和设备文件，重放时同一路径依序拼接；现行参考实现以 `examples/tutorial/reference/` 为准。

> 前驱是 [U01](01-pci-enumeration.md) 真正枚举并分配的一张或六张 PCI 端点。本节按路径完整写入 `examples/tutorial/development/kernel/mmio.c` 一段、`kernel/vram.c` 三段和 `device/tu_device.c` 三段；同一文件的多个 part 须依序拼接后覆盖目标。固定消费者是 `tests/kernel/stage02.c` 和 `tests/device/stage02.c`。完成后用 `UNIT=02 PROFILE=development DEVICES=1/6` 跑同一个累计程序，下一步到 [U03](03-ring-dma-irq.md) 才开启 PCI bus master 与命令环。

## 从 U01 的资源地址到可读写的设备状态

U01 枚举到一张或六张 PCI 卡，并为每卡填好了 BAR0、BAR2、BAR4 的资源起点；其固定证据主要来自配置空间。U02 用同一 CPU/PCI 前驱构建一份新的累计程序，先建立 RV64 S 态 Sv39 页表，再把每张卡的有限设备窗口映射给内核，实际读控制寄存器、写读 BAR2 哨兵。它还实现一个以显存 offset 为对象的区间分配器，验证分配、精确释放、合并与复用；此时没有 DMA、GPUVA、BO handle 或用户 UAPI。

Sv39 是 RV64 监督态的虚拟地址到物理地址转换方式，页表项（PTE）除了地址还包含有效、读、写和用户权限位。这里使用 identity 映射：CPU 虚拟地址数字与 PCI BAR 物理地址数字相同，但 CPU 仍需通过页表检查访问权限。显存 offset 则只是 BAR2 内部相对位置，不能作为 CPU 指针；只有 `bar2.addr+offset` 落在已映射部分时，CPU 才能直接读写。当前独立 QEMU `tu-device` 给每卡 BAR2 注册 4 GiB 稀疏 RAM backing，却只让开发版内核映射每卡前 16 MiB。

| 本次对象 | 所有者 | 可观察结果 |
|---|---|---|
| `kernel_pagetable` | RVOS 开发版内核 | supervisor PTE 属性 |
| 每卡 BAR0/BAR4 | QEMU 设备与内核映射 | 控制值、拒绝 doorbell |
| 每卡 BAR2 | QEMU MemoryRegion | `+0x2000` 独立读回 |
| `TuVram` | 内核元数据 | offset 分配/释放/合并 |
| 固定 `stage02.c` 两侧测试 | 本轮程序 | S00–S02 累计标记 |

`reference/kernel/mmio.c` 与 `vram.c` 提供本单元对照实现，`development/kernel` 的 TODO 接口要求实现同一段区间算法。`reference/device/tu_device.c` 在 TU_STAGE>=2 时把 BAR2 切换为 `memory_region_init_ram` 的稀疏 backing；单卡/六卡由同一设备源码构建，数量来自 `DEVICES`。固定测试在 guest 监督态读取映射后的 BAR，验证地址翻译与 backing 对应。完成 U02 后，[U03](03-ring-dma-irq.md) 可在 BAR2 内放置 ring descriptor。

## 地址与容量的四种含义

一张卡的 BAR2 逻辑容量为 4 GiB，QEMU 以稀疏 backing 承载实际触碰的页面。内核只为首 16 MiB 建 CPU PTE，固定测试的 `bar2.addr+0x2000` 位于这段映射内。分配器 capacity 仍为 4 GiB，可登记更高 offset；CPU 只有对该 offset 建立映射后才能直接解引用。设备访问更高显存还需经过相应设备路径的范围与权限检查。

| 名称 | 示例 | 单位/地址域 | 本阶段用途 |
|---|---:|---|---|
| `bar[2].addr` | 单卡 `0x400000000` | CPU PCI 物理地址 | 页表映射起点 |
| `TU_VRAM_SIZE` | `0x100000000` | 每卡容量字节 | QEMU BAR、allocator 上限 |
| `TU_MAPPED_VRAM_SIZE` | `0x1000000` | 每卡 CPU 可访问子集 | 建 PTE 的长度 |
| `TuVramExtent.offset` | `0x2000` | BAR2 相对字节偏移 | 定位分配记录 |

容量、映射长度和实际卡数分别保存在不同字段。`TU_CARD_COUNT=6` 是数组容量，运行一张卡时 `tu_mmio_map` 遍历实际的一项；若访问 `devices[1]` 就会越界。六卡 BAR2 基址各差 4 GiB，相对 `+0x2000` 一致，可检查 backing 隔离。U02 使用 CPU Sv39 映射；GPUVA 与设备页表由后续章节建立。

## Sv39 安装前后，哪些地址必须仍可到达

固定测试先 `frame_alloctor_init()` 准备 CPU 页框，再 `kvminit()` 建基础内核页表，调用 `tu_mmio_map(tu_devices,count)` 增添 PCI 窗口 PTE。它在切换 satp 前用 `find_pte` 查每卡 BAR0、BAR2、BAR4 起点：必须有 `PTE_V|PTE_R|PTE_W`，且不能有 `PTE_U`。最后 `kvminithart()` 让当前 hart 使用页表，此后才通过 `volatile` 指针真实访问设备寄存器和 BAR2。若把读写测试提前到 PTE 检查之前，Bare 模式的成功不能证明 Sv39 映射正确。

> **示意片段**：示意 Sv39 安装前后监督态关键映射仍可访问的检查顺序。

```c
frame_alloctor_init();
kvminit();
if (tu_mmio_map(tu_devices, tu_device_count) != 0)
    return -1;
for (u32 i = 0; i < tu_device_count; ++i) {
    if (tu_check_supervisor_mapping(tu_devices[i].bar[0].addr) ||
        tu_check_supervisor_mapping(tu_devices[i].bar[2].addr) ||
        tu_check_supervisor_mapping(tu_devices[i].bar[4].addr))
        return -1;
}
kvminithart();
```

`tests/kernel/stage02.c` 在当前内核页表上查询 PTE，先检查映射和权限位，再用 MMIO 读写验证设备地址仍可到达。`PTE_U=0` 将这些映射限定为监督态访问；U02 固定程序在 S 态执行，用户态隔离留给后续 Task/Context 章节。若少映一张卡的 BAR4，六卡负例会在对应地址陷入，无法取得预期的设备错误状态。

提供的 `rscvos/os/src/address.c:kvminithart` 在写 `satp` 前后各做一次 `sfence_vma()`，然后 CPU 才用新页表翻译设备地址。前一次约束此前页表写入，后一次清理旧翻译视图；这是 CPU 页表/TLB 顺序，不是 U03 描述符对设备的发布屏障。固定测试只查切换前的 PTE 与切换后的 MMIO 读写，没有打印切换后完整 `satp` 值。S00 读到 Bare 与 S02 随后使用 Sv39 可以在同一次累计程序里同时成立，原因正是这段时序。

映射函数 `tu_map_window(base,size)` 要求两者 4 KiB 对齐、size 非零且 `base+size` 不溢出；然后在 `kernel_pagetable` 上以 `PTE_R|PTE_W` 做 identity map。`tu_mmio_map` 再核对每卡三 BAR 的预期容量，把 BAR0 全 1 MiB、BAR4 全 64 KiB 和 BAR2 仅 16 MiB 逐一映射。不能把 BAR2 的 4 GiB 都直接做小页循环以追求表面“完整”，那会改变当前开发版的内存成本与权限边界。映射由 OS 持有，QEMU 的 PCI 对象不会替 RVOS 修改 PTE。

把下列完整内容写入 `examples/tutorial/development/kernel/mmio.c`，替换原有返回 `TU TODO S02` 的骨架。只映射本阶段所需的三个 BAR；U03 需要的 ECAM 续映不预装在这里，而由下一页完整文件呈现。固定测试先检查每张卡的 PTE 属性，后切换 satp 真读设备窗口，因而不能用函数返回 0 代替实际权限和数据验证。

<!-- tu-source unit=02 path=kernel/mmio.c mode=replace part=1/1 -->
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
    return 0;
}
```
<!-- /tu-source -->

`<rvos/os.h>` 是页表类型的完整包含入口，孤立包含 `<rvos/address.h>` 会触发循环声明次序问题。`PageTable_map` 接受 CPU 虚/物地址包装，U02 以数值相同的 supervisor identity 方式建表。函数覆盖 BAR0 全 1 MiB、BAR4 全 64 KiB、BAR2 首 16 MiB，且 `PTE_U=0`；4 GiB 是 BAR2 资源容量。返回 0 后固定测试还查 PTE 与设备读回，[U03](03-ring-dma-irq.md) 再增加 ECAM 续映。

## QEMU BAR2 backing 与控制寄存器何时有效

S01 的 BAR2 公布资源大小；S02 的 `tu_device_realize` 调用 `memory_region_init_ram` 建 4 GiB 稀疏 RAM backing，失败时通过 QEMU `Error **errp` 报错。稀疏区间只在页面被触碰时占用相应 host 内存，六卡的 24 GiB 是逻辑地址容量。BAR0 read callback 返回设备 ID、阶段版本、CAPS=0 和 VRAM 大小高低；4 GiB 的低 32 位为 0、高 32 位为 1。版本标识开发版 `TU_STAGE`，CAPS 标识当前可用能力。

下面三个 part 按编号拼成完整的 `examples/tutorial/development/device/tu_device.c`，覆盖 U01 写出的同名文件。完整源码仍保留 QOM 类型、BAR0 控制寄存器和 PCI 身份，并把 `realize` 中 BAR2 的未支持 IO 区域换成真实稀疏 RAM backing。把三个片段分别当成独立文件会丢失类型注册或 BAR 初始化；按同一路径拼接后再复制，才能得到本章可构建的设备对象。

<!-- tu-source unit=02 path=device/tu_device.c mode=replace part=1/3 -->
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
```
<!-- /tu-source -->

这一段在 `device/tu_device.c` 定义每卡对象、三个 BAR 的容量和 BAR0 只读寄存器。`tu_control_read` 用 offset 选择设备 ID、阶段版本与 4 GiB 显存大小，未列出的地址返回零；U02 的控制面在此只暴露这些寄存器。`tu_unsupported_write` 对无效写入累加本卡计数并记 guest-error，随后 BAR0 错误寄存器据此报告拒绝。下一段定义 MemoryRegion 回调并完成 BAR 注册。

<!-- tu-source unit=02 path=device/tu_device.c mode=replace part=2/3 -->
```c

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
static void tu_device_realize(PCIDevice *pdev, Error **errp)
{
    TuDeviceState *card = TU_DEVICE(pdev);

    (void)errp;
    memory_region_init_io(&card->control, OBJECT(card), &tu_control_ops,
                          card, "tu-control", TU_BAR0_SIZE);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &card->control);

    if (!memory_region_init_ram(&card->vram, OBJECT(card), "tu-vram",
                                TU_BAR2_SIZE, errp)) {
        return;
    }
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

本段把前述读写函数接到 BAR0，并保留 BAR4 的未实现回调，所以 doorbell 写入仍是可见错误。`tu_device_realize` 为每个 PCI 对象独立建立 4 GiB 稀疏 BAR2 RAM；若分配失败便借 `errp` 提前返回，不注册一个假可用的显存窗口。随后它注册 BAR0、BAR2、BAR4 的大小和属性，并设置中断引脚，供 guest 映射后验证。最后一段只负责 QOM 类身份和类型注册，不会替 `realize` 省略这些失败检查。

<!-- tu-source unit=02 path=device/tu_device.c mode=replace part=3/3 -->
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

最后一段把 `tu_device_realize` 设为 PCI 类的实例化入口，并填写厂商、设备与 3D display 身份。`TypeInfo` 将该类绑定到 PCI 设备类型，`type_init` 才让 QEMU 启动时注册 `tu-device`。这些声明本身不分配 BAR2；每张卡创建时仍由第二段的 `realize` 单独建 backing 并处理错误。至此三个 part 构成完整 `device/tu_device.c`，可以覆盖上一章同名文件。

`memory_region_init_ram` 创建的 MemoryRegion 由本卡 `OBJECT(card)` 持有，每卡维护自己的 backing。BAR2 向 guest 公布 64 位容量和 prefetch 属性，稀疏区域在页面被访问时才分配 host 内存。固定测试逐卡写读 `+0x2000`，同时检查 BAR 属性和 backing 隔离。若创建 RAM region 失败，错误在 BAR2 注册前传给 `errp`，设备 realize 终止。

`tests/device/stage02.c` 先读每卡 BAR0：DEV_ID 要相符、VERSION 要等于 `TU_DEVICE_VERSION_BASE|TU_STAGE`、CAPS 必须为 0、VRAM_SIZE_LO/HI 必须是 0/1。这个检查在 `kvminithart` 之后进行，因而同时依赖 U02 的页表与 QEMU callback。它随后对实际发现的每张卡写 `bar2.addr+0x2000`，值是 `0x12340000+i`；第二轮再读回全部卡，不能写一张就只验那张。单卡证明基本可读写，六卡在同一 offset 用不同值可发现 backing 意外别名。

```c
for (u32 i = 0; i < tu_device_count; ++i) {
    volatile u32 *word =
        (volatile u32 *)(tu_devices[i].bar[2].addr + 0x2000);
    *word = 0x12340000U + i;
}
for (u32 i = 0; i < tu_device_count; ++i) {
    volatile u32 *word =
        (volatile u32 *)(tu_devices[i].bar[2].addr + 0x2000);
    if (*word != 0x12340000U + i)
        return -1;
}
```

固定设备测试先写所有卡，再读所有卡；这比逐卡写读更容易暴露所有访问误指向同一 backing 的错误。`volatile` 使 CPU 设备窗口访问保持可观察，DMA 缓存同步则由 [U03](03-ring-dma-irq.md) 的发布和完成屏障处理。`0x12340000` 是本章显存哨兵，读回值检查 backing 与卡身份。

BAR4 此时已经注册，故“完全没有地址响应”不是正确的失败模型；真正的边界是写 `doorbell[0]=1` 应产生 `GPGPU_ERR_INVALID_CMD`。设备的 TU_STAGE<3 `tu_unsupported_write` 对该写入计数并发 guest-error 日志，BAR0 ERROR_STATUS 回读可见拒绝。若它静默返回成功或伪造完成，U02 固定设备测试应失败。CAPS 仍为 0，表明未公布有定义的扩展能力位；U03 才开始真正解释 doorbell 和 ring。

## 显存 offset 分配器不是 GPU 页表

`TuVram` 用一个有序 free extents 数组和一个 exact allocated 记录数组跟踪 BAR2 相对 offset。`tu_vram_init` 把给定 4 GiB 容量放成 `[0,capacity)` 一个空闲区；它只初始化内核元数据，不清空 QEMU BAR2 RAM。申请 size 必须非零且是 4 KiB 倍数，alignment 至少 4 KiB 且为二的幂；返回的 offset 仍要与该卡 BAR2 base 结合才是 CPU 窗口地址。数组容量各为 64，耗尽元数据槽时应失败而不是覆盖旧记录。

```c
typedef struct {
    u64 offset;
    u64 size;
} TuVramExtent;

typedef struct {
    u64 capacity;
    u32 free_count;
    TuVramExtent free_extents[TU_VRAM_EXTENTS];
    TuVramExtent allocated[TU_VRAM_EXTENTS];
} TuVram;
```

定义在 `support/tu_contract.h` 的对象只承载容量和区间元数据，没有进程 owner、引用计数、GPU PTE 或 BO handle。`free_extents` 保持按 offset 排序，`allocated` 记精确 `(offset,size)` 对，从而 free 时能拒绝错大小和 double free。这里的静态上限 64 是小型开发版选择，不要外推成生产大规模显存分配器性能。固定测试除了正向分配，还会验证元数据恢复成一条完整空闲区。

接下来的 `part=1/3` 到 `3/3` 构成 `examples/tutorial/development/kernel/vram.c` 的三个函数。公共 `TuVram` 类型由 `tu_contract.h` 声明，C 文件使用这一声明。第一块初始化 free/allocated 元数据，使下一轮 alloc/free 从确定状态开始；QEMU BAR2 backing 和 GPU 页表由各自层管理。

<!-- tu-source unit=02 path=kernel/vram.c mode=replace part=1/3 -->
```c
#include "tu_contract.h"

/* S02 first-fit allocator tracks exact allocations; it does not yet create
 * UAPI BO handles, GPUVAs, residency, or device-side page tables. */
static bool tu_power_of_two(u64 value)
{
    return value && !(value & (value - 1U));
}

static u64 tu_align(u64 value, u64 alignment)
{
    return (value + alignment - 1U) & ~(alignment - 1U);
}

int tu_vram_init(TuVram *vram, u64 capacity)
{
    if (!vram || !capacity || (capacity & (TU_VRAM_PAGE_SIZE - 1U)))
        return -1;
    for (u32 i = 0; i < TU_VRAM_EXTENTS; ++i) {
        vram->free_extents[i] = (TuVramExtent){0, 0};
        vram->allocated[i] = (TuVramExtent){0, 0};
    }
    vram->capacity = capacity;
    vram->free_count = 1;
    vram->free_extents[0] = (TuVramExtent){0, capacity};
    return 0;
}
```
<!-- /tu-source -->

`tu_power_of_two` 用于稍后拒绝不可按位掩码对齐的请求，`tu_align` 只在前置条件通过后调用。`tu_vram_init` 要求容量为 4 KiB 整数倍，然后把所有 free/allocated 记录归零并放入唯一 `[0,capacity)` free extent。返回 0 表示账本初始化，绝不表示 QEMU 已触碰或预提交 4 GiB 物理 RAM。固定测试用 `TU_VRAM_SIZE` 调它，后面的 exact free 与合并依赖这一初始排序状态。

### first-fit 分裂与合并为何必须成对实现

申请时从低 offset 的空闲区开始找，计算 `aligned=align_up(begin,alignment)`；若 `aligned+size` 落在区间内，就把剩余区间按 prefix/suffix 分裂或缩短。只有分配成功才写 `allocated[]`，避免失败时留下一个“已占用但无地址”的幽灵记录。释放则先在 allocated 中找精确 offset 和 size，再按 offset 插回 free 列表，与左右邻居相接时合并。若只把区间简单 append，后续即使总空闲字节足够，也可能无法申请连续大块。

```text
初始:       free [0, 4GiB)
alloc 4KiB: allocated [0,4KiB), free [4KiB,4GiB)
alloc 8KiB: allocated [4KiB,12KiB), free [12KiB,4GiB)
free first: free [0,4KiB) + [12KiB,4GiB)
alloc 4KiB: reused=0, 两段 free 状态再次变化
```

这张状态表与 `tests/kernel/stage02.c` 中 a、b、reused 的期望直接相连。错误大小释放 `free(a,8192)` 必须拒绝，因为已分配记录是 `(0,4096)`；随后 `free(a,4096)` 才成功。再申请 4096 应重新得到 0，证明低地址 first-fit 与插回顺序生效。重复释放 reused 必须拒绝，防止同一个区间同时被两个后续请求视为可用。

当 a/reused 与 b 都正确释放后，fixed test 申请 `4GiB-4KiB` 的 large，期望 offset0，再申请末尾 4KiB，期望 offset `4GiB-4KiB`。这要求中间空闲区已合并成完整长度，不能只用“free_count>0”判断恢复。此时再申请 4KiB 必须失败，因为容量已用尽；最后释放 tail 和 large，free_count 必须为 1 且那一段大小正好 4 GiB。正常返回 0 只是开始，最终状态不泄漏也属于本阶段断言。

| 固定调用 | 预期 | 揭示的错误 |
|---|---:|---|
| `alloc(4096,4096)` | offset 0 | 初始区间错误 |
| `alloc(8192,4096)` | offset 4096 | 游标或对齐错误 |
| `free(a,8192)` | 非零 | 不校验 exact size |
| `alloc(4096,4096)` after free a | offset 0 | 释放不能复用 |
| 第二次 `free(reused,4096)` | 非零 | double free |
| `alloc(4GiB-4096,4096)` | offset 0 | 相邻区间未合并 |
| 全占满后再 alloc | 非零 | 容量越界/重复分配 |

这组测试针对 offset 账本，large 申请覆盖接近 4 GiB 的数值区间。CPU 实际读写验收限于已映射的 BAR2 前 16 MiB；高 offset 的设备访问由后续地址与权限检查负责。U02 的 `TuVram` 随固定内核测试存在，本阶段尚无异步请求引用其区间，所以释放时核对元数据即可。进入 U03 的 DMA ring 后，暂存页回收另需等待设备 quiet。

## 从源码推导可复现的实现次序

开发版可先完成 `tu_mmio_map` 的参数检查和三个窗口映射，再在 S02 固定测试中确认 PTE，最后切换 satp 做真正设备读写。若先写 allocator 而 MMIO 还不可访问，后续 BAR2 读回失败时两类逻辑会混在一起。相反，也不能为了让 `+0x2000` 读回先改固定测试绕过 `kvminithart`，那只会在 Bare 模式得到表面成功。用同一 U02 程序的最早失败标记判断定位层级，避免拆成多个不相关的独立测试程序。

对于设备侧，先让 U01 三个 BAR 注册逻辑保持不变，仅把 TU_STAGE>=2 的 BAR2 MemoryRegion 从未支持 IO 切到 RAM backing。确认 DEV_VERSION 的阶段值、CAPS=0 和 VRAM_SIZE 高低读回后，再做所有卡 `+0x2000` 哨兵。BAR0 控制寄存器每次按四字节小端访问，不能把 `0x100000000` 填入一个 32 位返回字段后期待自动得到正确高位。BAR4 仍是明确拒绝写，防止设备看似可用却把未知命令吞掉。

```text
U01: PCI identity / BAR sizing / MEM decode
U02: frame allocator -> base kernel page table
     -> map each present card's BAR0/BAR2-first16MiB/BAR4
     -> inspect supervisor PTE -> enable Sv39
     -> read BAR0, write/read BAR2, reject BAR4 command
     -> exercise TuVram offset ledger and restore it
```

这条顺序描述一次累计 U02 程序中新增的因果依赖，不能把每一行分别报成一份固件。`tu_mmio_map` 用 U01 给出的实际 `TuPciDevice[]`，不在内部重新假设恰好六张。BAR2 首 16 MiB 内的 `0x2000` 可用于 CPU 哨兵，4 GiB allocator 的末页 offset 则只能验证元数据。设备拒绝 doorbell 与显存读回可同时成立：一项验证未支持的控制路径，另一项验证已存在的 backing。

### `tu_vram_alloc` 的边界从算式而非返回码理解

给定空闲区 `[begin,end)`，候选 `aligned=(begin+alignment-1)&~(alignment-1)`，只有 `aligned<=end` 且 `size<=end-aligned` 才能分配。这里用减法比较而不是直接测试 `aligned+size<=end`，避免加法溢出被错误接受。若申请落在区间中间，要保留 prefix 与 suffix 两段；若落在边上，缩短原段即可；恰好占满则删掉原段。记录 allocated 之前还要有空 slot，必要时分裂还要有 free slot，否则写元数据会越过容量 64。

<!-- tu-source unit=02 path=kernel/vram.c mode=replace part=2/3 -->
```c
int tu_vram_alloc(TuVram *vram, u64 size, u64 alignment, u64 *offset)
{
    u32 allocation = TU_VRAM_EXTENTS;

    if (!vram || !offset || !size ||
        (size & (TU_VRAM_PAGE_SIZE - 1U)) ||
        alignment < TU_VRAM_PAGE_SIZE || !tu_power_of_two(alignment))
        return -1;
    for (u32 i = 0; i < TU_VRAM_EXTENTS; ++i) {
        if (!vram->allocated[i].size) {
            allocation = i;
            break;
        }
    }
    if (allocation == TU_VRAM_EXTENTS)
        return -1;
    for (u32 i = 0; i < vram->free_count; ++i) {
        TuVramExtent *extent = &vram->free_extents[i];
        u64 begin = extent->offset;
        u64 end = begin + extent->size;
        u64 aligned;
        u64 prefix, suffix;

        if (begin > ~0ULL - (alignment - 1U))
            continue;
        aligned = tu_align(begin, alignment);
        if (aligned > end || size > end - aligned)
            continue;
        prefix = aligned - begin;
        suffix = end - aligned - size;
        if (prefix && suffix && vram->free_count == TU_VRAM_EXTENTS)
            return -1;
        if (prefix && suffix) {
            for (u32 j = vram->free_count; j > i + 1U; --j)
                vram->free_extents[j] = vram->free_extents[j - 1U];
            vram->free_extents[i] = (TuVramExtent){begin, prefix};
            vram->free_extents[i + 1U] =
                (TuVramExtent){aligned + size, suffix};
            ++vram->free_count;
        } else if (prefix) {
            extent->size = prefix;
        } else if (suffix) {
            extent->offset = aligned + size;
            extent->size = suffix;
        } else {
            for (u32 j = i; j + 1U < vram->free_count; ++j)
                vram->free_extents[j] = vram->free_extents[j + 1U];
            --vram->free_count;
        }
        vram->allocated[allocation] = (TuVramExtent){aligned, size};
        *offset = aligned;
        return 0;
    }
    return -1;
}
```
<!-- /tu-source -->

`tu_vram_alloc` 先验证粒度和对齐，再找空的 allocated slot，之后按 offset 顺序扫描 free extent。候选 `aligned` 以减法检查剩余容量，避免 `aligned+size` 溢出；prefix/suffix 都存在时要为第二个 free extent 留槽，否则先返回错误不改变旧账本。成功时只记录相对 offset 与 size，不返回 CPU 指针，也不偷偷映射 GPUVA。固定测试要求错大小 free 被拒绝、低地址被复用及接近 4 GiB 的大块仍可连续申请，分别约束了分裂和下一块释放合并逻辑。

释放的算法要先证明确有 `(offset,size)` 的 allocated 记录，再找按 offset 排序的插入点。插入后若左邻居的 end 等于本段 begin，就把两段合并；随后再看右邻居是否与合并后的 end 相接。顺序很关键：释放中间区间时可能一次连通左右两边，只做单侧合并会让最后的 large 分配失败。成功释放才清掉 allocated 记录；未匹配的 offset、size 或 double free 应维持旧 free/allocated 状态不变。

<!-- tu-source unit=02 path=kernel/vram.c mode=replace part=3/3 -->
```c
int tu_vram_free(TuVram *vram, u64 offset, u64 size)
{
    u32 allocation = TU_VRAM_EXTENTS;
    u32 insert = 0;

    if (!vram || !size || (offset & (TU_VRAM_PAGE_SIZE - 1U)) ||
        (size & (TU_VRAM_PAGE_SIZE - 1U)) ||
        offset > vram->capacity || size > vram->capacity - offset)
        return -1;
    for (u32 i = 0; i < TU_VRAM_EXTENTS; ++i) {
        if (vram->allocated[i].size == size &&
            vram->allocated[i].offset == offset) {
            allocation = i;
            break;
        }
    }
    if (allocation == TU_VRAM_EXTENTS ||
        vram->free_count == TU_VRAM_EXTENTS)
        return -1;
    while (insert < vram->free_count &&
           vram->free_extents[insert].offset < offset)
        ++insert;
    for (u32 j = vram->free_count; j > insert; --j)
        vram->free_extents[j] = vram->free_extents[j - 1U];
    vram->free_extents[insert] = (TuVramExtent){offset, size};
    ++vram->free_count;
    vram->allocated[allocation] = (TuVramExtent){0, 0};
    if (insert && vram->free_extents[insert - 1U].offset +
                  vram->free_extents[insert - 1U].size == offset) {
        vram->free_extents[insert - 1U].size += size;
        for (u32 j = insert; j + 1U < vram->free_count; ++j)
            vram->free_extents[j] = vram->free_extents[j + 1U];
        --vram->free_count;
        --insert;
    }
    if (insert + 1U < vram->free_count &&
        vram->free_extents[insert].offset +
        vram->free_extents[insert].size ==
        vram->free_extents[insert + 1U].offset) {
        vram->free_extents[insert].size +=
            vram->free_extents[insert + 1U].size;
        for (u32 j = insert + 1U; j + 1U < vram->free_count; ++j)
            vram->free_extents[j] = vram->free_extents[j + 1U];
        --vram->free_count;
    }
    return 0;
}
```
<!-- /tu-source -->

函数只承认精确的 `(offset,size)`，wrong-size 和 double-free 在触动 free 列表前被拒绝。插入位置保持 offset 递增，先合并左邻居，再检查右邻居，可一次补平中间洞。确认匹配项与 free 列表容量后才清除 allocated 记录，失败保持原分配状态。U02 管理静态 offset；[U12](../part-03-user-address-objects/12-buffer-objects.md) 的 BO 引用会给设备在途访问增加独立寿命约束。

```text
free before: [0,4096) ; [12288,4GiB)
allocated:   [4096,12288)
free(4096,8192): insert middle
merge left -> [0,12288)
merge right -> [0,4GiB)
```

这个例子解释固定测试最后申请 `4GiB-4096` 的原因。分配器内部的所有区间都使用半开边界 `[offset,offset+size)`，相邻条件是左 end 等于右 begin。若误写成 `end+1==begin`，4 KiB 页粒度下不会合并，错误会在最后的大块申请暴露。数组排序让 first-fit 具有确定性，复用 offset0 因而成为明确断言。

### 映射权限与显存分配不互相授权

`tu_vram_alloc` 返回 offset0，表示当前分配器元数据将该区间标为已占用。supervisor-only PTE 约束 CPU 访问 BAR 窗口；设备侧 GPUVA 权限在后续页表机制中单独验证。BAR2 元数据分配、CPU 虚拟映射和 QEMU backing 分属三个层次，用户 BO/GPUVA 将在其上增加 Task 与 Context 所有权。U02 的固定断言检查当前元数据、映射和 backing 的交会状态。

| 层 | 当前检查 | 尚未得到的保证 |
|---|---|---|
| CPU PTE | BAR 起点 V/R/W 且非 U | 全 4 GiB CPU 可达 |
| QEMU BAR2 | `+0x2000` 各卡哨兵 | GPU 指令可执行 |
| `TuVram` | exact 分配/释放/合并 | 用户 BO 独占或 GPUVA 映射 |
| BAR4 错命令 | INVALID_CMD 可见 | 真实 ring/doorbell 可用 |

表中每项的正常与负面断言都对应固定程序条件。`PageTable_map` 按页粒度覆盖指定长度；固定测试检查三个 BAR 起点的 PTE，并通过 `+0x2000` 访问 BAR2 内一页。因而门禁覆盖起点权限和实际读写，整段 16 MiB 的无空洞性取决于映射循环；若增加整段门禁，需遍历 PTE 或测试边界页。

### 一次故障如何沿层级回查

假设 S01 CARD 行显示 BAR2 `0x400000000`、S02 页表检查通过，而写 `+0x2000` 后读回不符。此时配置地址和起点 PTE 已有证据，优先检查 QEMU BAR2 是否在 TU_STAGE=2 使用 RAM backing、当前写入是否指向该卡实例，以及读写环节是否被另一个卡的 MemoryRegion alias。反过来，若连 PTE 起点都找不到，应先检查 `tu_mmio_map` 的实际 count、BAR 大小校验和页表对象，而不是修改哨兵数值。两个错误表面都可能表现为“显存不可用”，但修复层不同。

假设显存哨兵全部正确而 `large` 分配失败，此时不应重建 QEMU BAR2，因为测试的 large 只改 `TuVram` 元数据。先打印 free_count、每段 `(offset,size)` 和 allocated 记录，查前两次 free 是否按 offset 排序、左右邻居是否正确合并。若 wrong-size free 被意外接受，要查 exact `(offset,size)` 匹配，而不是把 `size` 减少到“一定能 free”。错误诊断不改变固定断言，才不会把真实资源泄漏藏起来。

这两类回查都从最早失败证据开始，并保留 U00/U01 的前驱 PASS。一个单元产生的新固件始终先跑前驱，所以 U02 失败时仍能知道启动和 PCI 枚举是否已回归。设备数为一时不必访问不存在的第二张卡；设备数为六时每个 ordinal 都要经过相同 PTE 与 BAR2 检查。分层反馈比只在末尾打印统一 FAIL 更容易定位实际实现缺口。

| 观察组合 | 更近的责任层 | 下一项可读证据 |
|---|---|---|
| S01 CARD 缺失 | PCI 枚举 | ECAM identity/Command |
| CARD 有、PTE 缺 | RVOS 映射 | `bar.addr` 与 PTE flags |
| PTE 有、哨兵错 | QEMU backing/别名 | 每卡 `+0x2000` 实值 |
| 哨兵对、allocator 错 | `TuVram` 元数据 | free/allocated extents |

这张矩阵不是新的测试脚本，而是解读现有累计固定测试的分叉。先确认上一层实际通过，再检查当前层，能减少修改无关模块的风险。若发现阶段标记与中间 CHECK 矛盾，应先核对本轮串口及 source fingerprint，避免拿不同构建的输出拼成一条运行记录。

## 运行、排错与本阶段的边界

在自己的 Ubuntu 24.04 fork 中，用同一个 U02 程序分别挂一张或六张设备。`PROFILE=reference` 是已有完整对应模块的对照，`PROFILE=development` 需要先完成 U01、U02 的 TODO 才能通过；不能在缺失分配器时改固定断言或退回生产显存管理。内部 `TU_STAGE=2` 选择 QEMU 设备子集，外层 `UNIT=02` 只选择本次累计程序；guest 顺序通过 S00、S01、S02，不会把三段输出当三份独立固件。

```bash
make -C examples/tutorial run UNIT=02 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=02 PROFILE=development DEVICES=6
make -C examples/tutorial run UNIT=02 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=02 PROFILE=reference DEVICES=6
```

前两条 development 命令在 U01 与本页源码写入后执行，reference 命令分别验证一张和六张卡。成功串口包含 `TU DEVICE S02 CHECK cards=N limited MMIO, BAR2 readback, no ring`、`TU S02 CHECK cards=N MMIO mappings and VRAM reuse` 及累计 S00–S02 标记；外层发布 `TU RUN PASS unit=02 profile=reference devices=N markers=3 serial=...`。development 的 TODO 骨架需由读者完成后独立运行，结果与当次源码和拓扑配对。

| 首个失败点 | 优先检查 | 不应夸大为 |
|---|---|---|
| PTE 查不到 | BAR base、size、`tu_map_window` | QEMU BAR2 RAM 已坏 |
| `PTE_U` 出现 | 页表 flags | 用户隔离已整体失效 |
| DEV_VERSION 不合 | TU_STAGE、控制 read callback | allocator 错 |
| `+0x2000` 读回串卡 | 每卡 backing/64 位 BAR | DMA 并发错误 |
| doorbell 未报错 | unsupported write/ERROR_STATUS | U03 ring 已工作 |
| large 分配失败 | 左右合并与 free_count | 4 GiB 映射不足 |

这张表把页表、QEMU backing 和内核元数据分成三个检查层，避免“一有错就查同一个 allocator”。若只在六卡失败，先看 U01 的 BAR2 高地址与每卡独立 MemoryRegion，再看 `tu_mmio_map` 是否遍历实际 count。若单卡的 allocator 断言失败，则无需先怀疑 PCI topologies；该分配器只在内核内存中改元数据。保留本轮命令、两个 CHECK、阶段标记、source 哈希和退出状态，便于后续 U03 复用同一映射边界时定位回归。

U02 的精确释放把显存 offset 合并回空闲区间，但不擦除 BAR2 已写入的哨兵值；元数据所有权与数据内容是两种状态。每卡只映射有限的 BAR 窗口，访问还必须通过 Sv39 PTE 权限和 `bar2.addr+offset` 范围检查。[U03](03-ring-dma-irq.md) 使用这些地址边界在 `0x10000` 建命令环，再引入 BME、PCI DMA、fence 与 INTx，届时释放页还须等待在途命令静止。
