# 第02章：Sv39 MMIO映射与VRAM分配实现

> 前驱是 [U01](01-pci-enumeration.md) 真正枚举并分配的一张或六张 PCI 端点。本节按路径完整写入 `examples/tutorial/development/kernel/mmio.c` 一段、`kernel/vram.c` 三段，并在 `device/tu_device.c` 中仅替换 BAR2 初始化片段；同一文件的多个 part 须依序拼接后覆盖目标。`tests/kernel/stage02.c` 和 `tests/device/stage02.c` 是调用这些接口并检查页表权限、BAR2 数据及分配器状态的固定测试。完成后用 `UNIT=02 PROFILE=development DEVICES=1/6` 跑同一个累计程序，下一步到 [U03](03-ring-dma-irq.md) 才开启 PCI bus master 与命令环。

## 设备资源与状态

U01 已经完成 PCI 设备发现和 BAR 地址分配，程序在 `satp=0` 的裸物理地址模式下运行，固定测试尚未验证 BAR 窗口的数据读写。U02 就是补上这一步：建立并启用 Sv39 页表，将 BAR 物理地址映射进内核虚拟地址空间，再读取控制寄存器、向显存写入测试数据并读回验证。

1. **建页表**：采用 identity 映射（虚拟地址数值 = 物理地址数值），映射每卡 BAR0、BAR4 和 BAR2 前 16 MiB，再启用 Sv39。
2. **访问 BAR 数据**：读取 BAR0 的设备 ID 和版本寄存器，向各卡 BAR2 的固定偏移写入不同测试值并读回，验证设备数据通路。
3. **显存分配器**：在 BAR2 的 4 GiB 容量内管理显存偏移（offset），实现分配、精确释放、相邻空闲块合并与复用。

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

## Sv39地址可达性

下面是内核软件将虚拟地址 `va` 映射到物理地址 `pa`、建立一个 4 KiB 页映射的过程：

1. 拆分 `va`，得到 `vpn2`、`vpn1`、`vpn0`。
2. 取得已知的根页表地址。
3. 用 `vpn2` 索引根页表：
   - `PTE.V=0`：分配并清零一个物理页作为二级页表，把它的物理页号（PPN）写入当前项，设置 `V=1`、`R/W/X=0`。
   - `PTE.V=1`：读取当前项的 PPN，得到已有的二级页表地址。
4. 用 `vpn1` 索引二级页表：
   - `PTE.V=0`：分配并清零一个物理页作为三级页表，把它的 PPN 写入当前项，设置 `V=1`、`R/W/X=0`。
   - `PTE.V=1`：读取当前项的 PPN，得到已有的三级页表地址。
5. 用 `vpn0` 索引三级页表中的空项，写入叶子 PTE：`PPN=pa/4096`，权限为 `V|R|W`。

这些操作对应 `rscvos/os/src/address.c` 中已有的 `find_pte_create` 和 `PageTable_map`，U02 直接调用它们。

### Sv39 计算例子

假设已建立以下 4 KiB 读写映射，CPU 按下面步骤把虚拟地址换算为物理地址。

#### 已知条件

```text
虚拟地址 VA = 0x80200000
目标物理地址 PA = 0x80200000
satp.MODE = 8（Sv39），satp.PPN = 0x80000
页大小 = 4 KiB，每个 PTE = 8 字节
```

#### 拆分虚拟地址

```text
VA[11:0]   = VPO    = 0x000
VA[20:12]  = VPN[0] = 0x000
VA[29:21]  = VPN[1] = 0x001
VA[38:30]  = VPN[2] = 0x002
```

#### 根页表查询

```text
satp.MODE=8 选择 Sv39；根页表基址 = satp.PPN << 12 = 0x80000000
根 PTE 地址 = 0x80000000 + VPN[2] × 8 = 0x80000010
根 PTE：V=1，R/W/X=0，PPN=0x81000；二级页表基址 = 0x81000000
```

#### 二级页表查询

```text
二级 PTE 地址 = 0x81000000 + VPN[1] × 8 = 0x81000008
二级 PTE：V=1，R/W/X=0，PPN=0x82000；三级页表基址 = 0x82000000
```

#### 三级页表查询

```text
三级 PTE 地址 = 0x82000000 + VPN[0] × 8 = 0x82000000
叶子 PTE：V=1，R=1，W=1，X=0，PPN=0x80200
```

#### 拼接物理地址

```text
物理页基址 = PPN << 12 = 0x80200000
PA = 物理页基址 | VPO = 0x80200000 | 0x000 = 0x80200000
```

#### 完整访问链

```text
VA 0x80200000：VPN[2]=2，VPN[1]=1，VPN[0]=0，VPO=0
satp.PPN=0x80000 → 根页表 0x80000000 → PTE 0x80000010（PPN=0x81000）
→ 二级页表 0x81000000 → PTE 0x81000008（PPN=0x82000）
→ 三级页表 0x82000000 → 叶子 PTE 0x82000000（PPN=0x80200）
→ 物理页 0x80200000 + 页内偏移 0 = PA 0x80200000
```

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

1. **`frame_alloctor_init()`**：初始化物理页框分配器。内核建立页表需要物理内存（每张页表 4 KiB），这一步确定哪些物理页可用，以及如何分配和回收。
2. **`kvminit()`**：分配根页表，填写内核代码、数据等运行所需的 PTE，让内核自身有地址映射。
3. **`tu_mmio_map()`**：使用 U01 分配的 BAR 地址，添加 BAR0、BAR2 前 16 MiB、BAR4 对应的 PTE，让内核能访问 GPGPU。
4. **`kvminithart()`**：将根页表配置写入 `satp` 并启用 Sv39，之后 CPU 根据 PTE 翻译地址、检查权限。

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

## BAR2与寄存器生效

在 `examples/tutorial/development/device/tu_device.c` 的 `tu_device_realize()` 中，将 U01 初始化 BAR2 的 `memory_region_init_io(...)` 替换为：

```c
    if (!memory_region_init_ram(&card->vram, OBJECT(card), "tu-vram",
                                TU_BAR2_SIZE, errp)) {
        return;
    }
```

原来的 IO 占位区域不保存写入的数据，改用 RAM 后，BAR2 才能保存并读回显存内容。初始化失败时通过 `errp` 报错并退出；后面的 `pci_register_bar()` 保持不变。

本章可重放的完整设备文件以 U01 的四段完整源码为前驱，只应用上方这一处 BAR2 初始化替换；它不是最终 reference 设备文件的回填。下载后按相同相对路径覆盖累计 development 版本，再运行 U02 固定测试。

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u02/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=02 path=device/tu_device.c source=examples/tutorial/chapter_sources/u02/device/tu_device.c mode=replace -->

## 显存分配器实现

显存分配器记录 BAR2 中哪些区间空闲、哪些已经分配。申请成功返回相对 BAR2 起点的偏移 `offset`，不是 CPU 指针；访问对应位置时使用 `bar2.addr + offset`，该位置须已有映射。下面按初始化、分配、释放的顺序实现。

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

这些类型已由 `support/tu_contract.h` 提供，不需要复制到 `vram.c`。`free_extents` 按偏移从小到大保存空闲区间，`free_count` 表示有效区间数；`allocated` 保存每次分配的偏移和大小，`size=0` 表示空槽。两个数组各有 64 项，`capacity` 保存管理的总容量。

将下面三个 part 按顺序拼接，写入 `examples/tutorial/development/kernel/vram.c`。

### 初始化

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

`tu_vram_init` 要求容量非零且为 4 KiB 的整数倍。它清空两张记录表，把整个 `[0,capacity)` 记为唯一空闲区间，并将 `free_count` 设为 1。辅助函数分别用于检查二的幂和向上对齐，供后面的分配函数使用。

### 分配与切分

`size` 必须非零且为 4 KiB 的整数倍，`alignment` 必须是不小于 4 KiB 的二的幂。函数先找到一个可用的 `allocated` 槽，再按偏移从小到大寻找第一个能放下请求的空闲区间。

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

对空闲区 `[begin,end)`，先将 `begin` 向上对齐得到 `aligned`，再检查 `size <= end-aligned`，避免范围越界和加法溢出。分配区间前后的剩余长度分别是 `prefix`、`suffix`：两者都有就拆成两段，仅有一侧就缩短原段，都没有就删除原段。`allocation` 是保存本次分配的记录槽，成功后写入偏移和大小，并通过 `*offset` 返回偏移。没有合适区间或记录槽不足时返回 `-1`，不改变分配记录。

例如空闲区为 `[0x1000,0x6000)`，申请 `0x1000` 字节、按 `0x2000` 对齐，会分到 `[0x2000,0x3000)`，两侧剩余区间继续保留。

#### 整体流程

```text
1. 检查参数：size 和 alignment 必须合法。
2. 在 allocated[64] 中找到空槽，准备记录本次分配。
3. 按 offset 顺序遍历 free_extents：
   a. 取当前空闲区间 [begin,end)。
   b. 将 begin 向上对齐，得到 aligned。
   c. 检查从 aligned 开始是否能放下 size。
   d. 前面有 prefix 就保留前段，后面有 suffix 就保留后段；中间 [aligned,aligned+size) 分出去。
4. 在找到的空槽记录 {offset=aligned, size=size}。
5. 通过 *offset 输出偏移 aligned，函数返回 0。
```

#### 切分的四种情况

```text
情况 1：两边都剩
  [begin --prefix-- aligned --size-- aligned+size --suffix-- end)
  拆成 [begin,aligned) 和 [aligned+size,end) 两个空闲区间。
情况 2：仅前面剩
  [begin --prefix-- aligned --size-- aligned+size=end)
  将原空闲区间缩为 [begin,aligned)。
情况 3：仅后面剩
  [begin=aligned --size-- aligned+size --suffix-- end)
  将原空闲区间缩为 [aligned+size,end)。
情况 4：全部用完
  [begin=aligned --size-- aligned+size=end)
  删除原空闲区间。
```

### 释放与合并

释放时传入原来的 `offset` 和 `size`，两者必须与分配记录完全一致。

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

函数先查找匹配的分配记录，并确认空闲表还有插入位置；错误大小、重复释放或表已满都会返回 `-1`。成功时按偏移顺序插回空闲区间，再清除对应的分配记录。随后先与左邻居合并，再与右邻居合并，两个区间首尾相接即可合并。所有区间都采用 `[起点,终点)`，因此相邻条件是前一段终点等于后一段起点。

#### 释放流程

```text
1. 检查参数是否合法。
2. 在 allocated 中找到 offset 和 size 都匹配的记录。
3. 在按 offset 排序的 free_extents 中找到插入位置。
4. 插入新的空闲区间 [offset,offset+size)。
5. 清空匹配的 allocated 记录。
6. 若新空闲区间与左侧空闲区间相邻，就合并。
7. 若合并后的空闲区间与右侧空闲区间相邻，就合并。
```

#### 插入位置示例

```text
释放 offset=0x1000，size=0x1000
allocated[0]={offset=0x2000,size=0x1000}  // 不匹配
allocated[1]={offset=0x1000,size=0x1000}  // 匹配，allocation=1
free_extents[0]={offset=0x0000,size=0x1000}
free_extents[1]={offset=0x3000,size=0x3000}
insert=1：在 offset=0x0000 与 offset=0x3000 的空闲区间之间插入 [0x1000,0x2000)。
左侧合并为 [0x0000,0x2000)；右侧隔着 allocated[0] 占用的 [0x2000,0x3000)，不合并。
```

## 开发与验证顺序

1. `kernel/mmio.c`：实现 BAR0、BAR2 前 16 MiB、BAR4 的页表映射。
2. `device/tu_device.c`：将 BAR2 初始化改为 RAM 区域，使写入的数据能够读回。
3. `kernel/vram.c`：完成初始化、分配和释放三个函数。

固定测试先检查每卡的页表和 BAR 数据读回，再用一个容量为 4 GiB 的 `TuVram` 实例检查分配器。分配器测试的关键结果如下：

| 检查 | 预期结果 |
|---|---|
| 依次申请 4 KiB、8 KiB | 偏移 0、4096 |
| 错误大小释放 | 拒绝 |
| 正确释放后重新申请 | 复用偏移 0 |
| 重复释放 | 拒绝 |
| 释放上述区间，再申请 4 GiB−4 KiB 和末尾 4 KiB | 偏移 0 和 4 GiB−4 KiB |
| 继续申请 | 失败 |
| 释放最后两块 | 恢复一个 4 GiB 空闲区间 |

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
