# 第25章：GPU TLB与范围失效实现

配套程序：U24；运行时使用 `UNIT=24`。

[U16](../part-03-user-address-objects/17-gpu-page-walker.md) 已用 Context 页表翻译 GPUVA；U24 给两个设备 Worker 各加 16 项直映 TLB。同根同代时只失效变动的 64 KiB VPN，固定程序以冷态、稳态、仅替换 A 三轮检查每卡 miss 为 10/0/2，并逐项读回数值。完整 `development/kernel/gpu_vm.c` 的十二段源码在下文；设备 TLB 逻辑由本项目现有模块提供。

```bash
make -C examples/tutorial run UNIT=24 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=24 PROFILE=development DEVICES=6
```

预期串口包含 `TU U24 CHECK two-worker TLB range, context and permission` 与 `TU UNIT PASS unit=24`；两条命令分别检查一张、六张卡。

## TLB持久状态

U16 的 `TuVmSpace` 已保存 Context、页表根、VM generation、DMA 中转页与 `configured` 等状态；U17–23 继续用 ROOT/GENERATION 发布与逐次 walker，并未启用设备 TLB。`enabled` 只表示当前设备配置是否放行新 VM 提交，更新页表之前会暂时清零，因此不能用它判断“这个空间是否已经发布过 ROOT/GENERATION”。U24 不重新发明 `configured`：本章首次把已配置空间的后续 MAP/UNMAP 改为同根同代的范围失效，并给两个 Worker 接入真实缓存与命中计数。

设备的 TLB 是每个 Worker 自有的 16 项直映缓存，索引用 VPN 的低四位。条目保存 Context 槽号、VM generation、VPN、64 KiB 物理显存页与 R/W/X；容量和替换方式均是本章软件模型参数。`CONTROL=0` 禁止新的 VM dispatch，但保留缓存；ROOT/GENERATION 在设备静止且禁用时写入，会清选中 Context 的全部条目。`INVALIDATE=RANGE` 对两个 Worker 中该 Context 指定 VPN 范围逐项失效，完成后 MMIO serial 增一；其他 Context 和 VPN 保持原值。

| 阶段 | ROOT / GENERATION | 本卡页表 DMA | INVALIDATE | 可观察结果 |
| --- | --- | --- | --- | --- |
| 首次映射 | 写入并核对 | 上传根/L2 | 全 Context 配置清理 | 缓存为空，允许首次提交 |
| 后续 MAP | 不重写 | 只改受影响 L2 与根表 | 变动区间的 `RANGE` | 其它 VPN 仍在缓存 |
| 后续 UNMAP | 不重写 | 清受影响 L2 叶项 | 同一区间的 `RANGE` | 被删页不能沿旧条目访问 |
| Reset | 设备清空配置与 TLB | 旧页表仍属于旧 Context 清理责任 | 不把旧代重新发布 | 旧 Context 操作返回 STALE |

表中“只改受影响 L2”仍需遵守 U16 的真实 DMA 读改写和 Fence：更新同一 L2 页时不能清除其它预留的表项。首次 MAP 的根表写入仍必要，因为尚无已发布的页表根；后续 MAP/UNMAP 不重写 ROOT/GENERATION 才使稳态 TLB 测试有意义。若把每次 MAP 都伪装成“新根”，缓存总被全清，后续 `misses=2` 会退化成 `misses=10`。

## 静止读回与发布

页表修改仍先通过 U16 的对象与范围预检，真实 BO 与 GPUVA 映射引用先获取，设备静止后才将目标 Context `CONTROL` 置零。KMD 用同一张 4 KiB guest DMA 中转页读、改、写显存 PTE，等待每个 DMA Fence 并取得 acquire 可见性，再确认 Context 设备代未变。首次发布 ROOT/GENERATION 并读回；已配置的空间则把变动 GPUVA 起点和页数写入范围寄存器，发布 `INVALIDATE=RANGE` 后检查 serial 恰增加一次、SELECT/ROOT/GENERATION/CONTROL 仍对应目标 Context，并确认 ERROR 仍为零。

只有这些检查全部通过才写 `CONTROL=ENABLE`，再读回 ENABLE 与原 VM generation。若 DMA 未确认设备静止，沿 U16 的 unsafe/fail-stop 路径保留可能被设备访问的页与引用；修改开始后读回或失效失败时，空间进入 poisoned 并保留可能已写入的部分 PTE。该失败持续记录在目标 Context；后续成功 Fence 仅证明自身提交完成。

范围失效的输入是 KMD 刚更新的完整映射区间，不接受用户直接传入 TLB slot、页表根或 serial。KMD 从当前 Task 的 opaque Context 验证 owner/设备代，再用可信的 Context 槽号选配置；若 Reset 让该 Context 过期，旧映射只能静止后清理，不能借旧 ROOT/GENERATION 再启用。一个未被真正提交或未等 Fence 的 PTE 写入不属于本章的成功发布。

## 同根发布与GPUVM

下面十二段保留旧排书顺序下的 TLB 实现供比较；它们没有继承现已前置的 Pool、FREE 和 Managed 状态，不能拼接后覆盖 U23 的累计 `gpu_vm.c`。本章真正可重放的版本须从前一章完整文件增量加入同根发布与范围失效，并以本章下载侧车及固定测试为准。读者仍可沿空间状态、首次发布、范围失效和 MAP/UNMAP 调用点核对因果链。

> **旧版 TLB 接线示意 1/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c
#include "gpu_vm.h"
#include <rvos/mmio.h>

#define TU_VM_PT_BYTES (17ULL * 65536ULL)
#define TU_VM_PAGE_BYTES (1ULL << TU_VM_PAGE_SHIFT)

typedef struct TuVmSpace {
    TuContext *context; /* Borrowed; BO/range refs hold it while mapped. */
    DmaBuffer bounce;
    u64 root;
    u32 device;
    u32 generation;
    bool allocated;
    bool enabled;
    bool configured;
    bool poisoned;
    bool unsafe;
} TuVmSpace;

typedef struct TuVmMapping {
    TuContext *context;
    TuBo *bo;
    TuGpuVaRange *range;
    u64 address;
    u64 bytes;
    u64 physical;
    u32 permissions;
    u32 owner_slot;
    u32 owner_generation;
    bool active;
} TuVmMapping;

static TuVmSpace tu_vm_spaces[TU_VM_MAX_CONTEXTS];
static TuVmMapping tu_vm_mappings[TU_GPUVA_CAPACITY];
static u32 tu_vm_last_generation[TU_CARD_COUNT];

static volatile u32 *tu_vm_regs(u32 device)
{
    return (volatile u32 *)tu_devices[device].bar[0].addr;
}

static u64 tu_vm_load_le64(const u8 *bytes)
{
    u64 value = 0;

    for (u32 i = 0; i < 8U; ++i)
        value |= (u64)bytes[i] << (i * 8U);
    return value;
}

static void tu_vm_store_le64(u8 *bytes, u64 value)
{
    for (u32 i = 0; i < 8U; ++i)
        bytes[i] = (u8)(value >> (i * 8U));
}
```

`TuVmSpace` 新增 `configured`，记录 ROOT/GENERATION 是否曾成功发布；`enabled` 在修改页表前会临时变假，不能承担这个判别。映射记录继续持有 BO 与 VA 引用，空间表的 Context 指针只是借用，因此不会形成自引用循环。每卡的 VM generation 独立递增，旧槽重用不能沿用旧代际。小端读写 helper 把 64 位 PTE 明确编码成设备所见字节序。

> **旧版 TLB 接线示意 2/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c

static int tu_vm_quiet(TuVmSpace *space)
{
    TuRing *ring = tu_bo_device_ring(space->device);
    volatile u32 *regs = tu_vm_regs(space->device);

    if (!ring || !regs ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            ring->generation)
        return TU_UAPI_STALE;
    if (regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
        return TU_UAPI_EXECUTION;
    for (u32 spins = 0; spins < 20000000U; ++spins) {
        if (regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
            return TU_UAPI_EXECUTION;
        if (regs[GPGPU_REG_RING_HEAD / sizeof(u32)] ==
                regs[GPGPU_REG_RING_TAIL / sizeof(u32)] &&
            !(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
              GPGPU_STATUS_BUSY)) {
            mmio_acquire();
            return TU_UAPI_OK;
        }
    }
    return TU_UAPI_BUSY;
}

static int tu_vm_disable(TuVmSpace *space)
{
    volatile u32 *regs = tu_vm_regs(space->device);
    u32 slot = tu_context_slot(space->context);

    if (slot >= TU_VM_MAX_CONTEXTS || !regs ||
        tu_vm_quiet(space) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    regs[TU_REG_VM_SELECT / sizeof(u32)] = slot;
    mmio_mb();
    if (regs[TU_REG_VM_SELECT / sizeof(u32)] != slot)
        return TU_UAPI_EXECUTION;
    regs[TU_REG_VM_CONTROL / sizeof(u32)] = 0;
    mmio_mb();
    if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0)
        return TU_UAPI_EXECUTION;
    space->enabled = false;
    return TU_UAPI_OK;
}

static int tu_vm_publish(TuVmSpace *space, u64 address, u64 bytes)
{
    volatile u32 *regs = tu_vm_regs(space->device);
    u32 slot = tu_context_slot(space->context);
#if TU_STAGE >= 15
    u32 serial_before = 0;
#else
    (void)address;
    (void)bytes;
#endif
```

`tu_vm_quiet` 同时检查 reset 代、设备错误、ring head/tail 和 BUSY，成功时用 acquire 确认设备访问已收口。`tu_vm_disable` 以可信 Context 槽选择配置，写 CONTROL=0 并读回，失败便不能开始改页表。新的 `tu_vm_publish` 接收本次变动的地址和长度，在十五级后可据此选择范围失效；低级别编译仍保留旧发布接口行为。地址参数的使用与 serial 校验紧接下一段。

> **旧版 TLB 接线示意 3/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c

    if (slot >= TU_VM_MAX_CONTEXTS || space->poisoned ||
        tu_vm_quiet(space) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
#if TU_STAGE >= 15
    if (space->configured) {
        serial_before = regs[TU_REG_VM_INVALIDATE / sizeof(u32)];
        if (serial_before == ~0U ||
            address > 0xffffffffULL ||
            bytes / TU_VM_PAGE_BYTES > 0xffffffffULL)
            return TU_UAPI_EXECUTION;
        regs[TU_REG_VM_RANGE_START_VA / sizeof(u32)] = (u32)address;
        regs[TU_REG_VM_RANGE_PAGES / sizeof(u32)] =
            (u32)(bytes / TU_VM_PAGE_BYTES);
        mmio_mb();
        regs[TU_REG_VM_INVALIDATE / sizeof(u32)] =
            TU_VM_INVALIDATE_RANGE;
        mmio_mb();
        if (regs[TU_REG_VM_INVALIDATE / sizeof(u32)] !=
                serial_before + 1U ||
            regs[TU_REG_VM_SELECT / sizeof(u32)] != slot ||
            regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != (u32)space->root ||
            regs[TU_REG_VM_ROOT_HI / sizeof(u32)] !=
                (u32)(space->root >> 32) ||
            regs[TU_REG_VM_GENERATION / sizeof(u32)] !=
                space->generation ||
            regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
            return TU_UAPI_EXECUTION;
    } else
#endif
    {
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] = (u32)space->root;
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] = (u32)(space->root >> 32);
        regs[TU_REG_VM_GENERATION / sizeof(u32)] = space->generation;
        mmio_mb();
        if (regs[TU_REG_VM_SELECT / sizeof(u32)] != slot ||
            regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != (u32)space->root ||
            regs[TU_REG_VM_ROOT_HI / sizeof(u32)] !=
                (u32)(space->root >> 32) ||
            regs[TU_REG_VM_GENERATION / sizeof(u32)] != space->generation ||
            regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
            return TU_UAPI_EXECUTION;
    }
    regs[TU_REG_VM_CONTROL / sizeof(u32)] = TU_VM_CONTROL_ENABLE;
    mmio_mb();
    if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != TU_VM_CONTROL_ENABLE ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != space->generation)
        return TU_UAPI_EXECUTION;
    space->enabled = true;
    space->configured = true;
    return TU_UAPI_OK;
}
```

已配置空间先记录失效 serial，检查地址与页数可编码，再写范围寄存器和 `INVALIDATE=RANGE`。读回要求 serial 恰增一，且 SELECT、ROOT、GENERATION、CONTROL 与错误状态仍符合原 Context；任何一步失败都不能重新启用。首次发布才写 ROOT 两字与 generation，并同样核对读回。最后 ENABLE 成功才把 `enabled` 和 `configured` 都置真，这避免后续 MAP 误走全量重配而清掉未改页的缓存。

> **旧版 TLB 接线示意 4/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c

static int tu_vm_dma_page(TuVmSpace *space, u64 offset, bool from_vram)
{
    TuRing *ring = tu_bo_device_ring(space->device);

    if (!ring || !space->bounce.cpu_addr ||
        offset < space->root || offset > space->root +
        TU_VM_PT_BYTES - TU_DMA_PAGE_BYTES)
        return TU_UAPI_INVALID;
    if (tu_dma_transfer(ring, space->bounce.phys_addr, offset,
                        TU_DMA_PAGE_BYTES, from_vram) == 0)
        return TU_UAPI_OK;
    /* A failed Fence cannot authorize freeing the bounce or PT extent. */
    if (tu_ring_init(ring, &tu_devices[space->device],
                     TU_RING_OFFSET, TU_RING_ENTRIES) != 0)
        space->unsafe = true;
    return TU_UAPI_EXECUTION;
}

static int tu_vm_allocate(TuVmSpace *space, TuContext *context)
{
    TuRing *ring;
    u32 device = tu_context_device(context);
    u32 generation;
    int status;

    if (device >= tu_device_count || space->allocated)
        return TU_UAPI_INVALID;
    ring = tu_bo_device_ring(device);
    if (!ring || tu_vm_last_generation[device] == ~0U)
        return TU_UAPI_NO_MEMORY;
    status = tu_bo_backing_alloc(device, TU_VM_PT_BYTES, &space->root);
    if (status != TU_UAPI_OK)
        return status;
    if (dma_alloc_pages(0, &space->bounce) != 0) {
        tu_bo_backing_free(device, space->root, TU_VM_PT_BYTES);
        space->root = 0;
        return TU_UAPI_NO_MEMORY;
    }
    space->context = context;
    space->device = device;
    space->allocated = true;
    generation = ++tu_vm_last_generation[device];
    space->generation = generation;
    memset(space->bounce.cpu_addr, 0, TU_DMA_PAGE_BYTES);
    for (u64 at = 0; at < TU_VM_PT_BYTES; at += TU_DMA_PAGE_BYTES) {
        status = tu_vm_dma_page(space, space->root + at, false);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}
```

页表 DMA 只能访问已分配的 17×64 KiB 存储范围，并通过 4 KiB bounce 页与本卡 ring 搬运。失败的 Fence 若不能经 ring reset 确认静止，会标记 `unsafe`，此时中转页和页表 extent 不能释放。首次分配从 BO arena 取得真实 VRAM backing，分配 bounce 后增加该卡 VM generation，并用 DMA 清零整个页表空间。任一分配失败按已经取得的资源回滚，已进入不安全状态则保留资源供 fail-stop 路径处理。

`configured` 不能等同 `enabled`：更新页表时后者会临时清零，而前者记住这个空间曾成功发布过根与代。发布函数现在取得刚变动的虚拟区间，后续失效只能覆盖它。`TU_STAGE` 条件保留 U16 构建级别的原有写根路径，并消除旧级别对新增参数的未使用告警；它不是给 U16 补上 U24 缓存能力。进入发布函数前仍必须由上层完成设备静止与 DMA Fence，不能把 `configured` 当静止证明。

> **旧版 TLB 接线示意 5/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c

static bool tu_vm_valid_range(u64 address, u64 bytes)
{
    return bytes && !(address & (TU_VM_PAGE_BYTES - 1U)) &&
           !(bytes & (TU_VM_PAGE_BYTES - 1U)) &&
           address >= TU_VM_PAGE_BYTES &&
           address < 0x100000000ULL &&
           bytes <= 0x100000000ULL - address;
}

static u64 tu_vm_leaf(u64 physical, u32 permissions)
{
    u64 entry = physical | TU_VM_PTE_VALID | TU_VM_PTE_LEAF;

    if (permissions & TU_VM_ACCESS_R)
        entry |= TU_VM_PTE_R;
    if (permissions & TU_VM_ACCESS_W)
        entry |= TU_VM_PTE_W;
    if (permissions & TU_VM_ACCESS_X)
        entry |= TU_VM_PTE_X;
    return entry;
}

static int tu_vm_check_tables(TuVmSpace *space, u64 address, u64 bytes,
                              u64 physical, u32 permissions, bool install)
{
    u64 end = address + bytes;

    for (u64 va = address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 next = ((va >> 24) + 1U) << 24;
        int status = tu_vm_dma_page(space, table, true);

        if (status != TU_UAPI_OK)
            return status;
        if (next > end)
            next = end;
        for (u64 page = va; page < next; page += TU_VM_PAGE_BYTES) {
            u32 l2 = ((u32)page >> TU_VM_PAGE_SHIFT) & 0xffU;
            u8 *at = (u8 *)space->bounce.cpu_addr + l2 * sizeof(u64);
            u64 observed = tu_vm_load_le64(at);
            u64 wanted = tu_vm_leaf(physical + page - address,
                                     permissions);

            if (install ? observed != 0 : observed != wanted)
                return TU_UAPI_INVALID;
        }
        va = next;
    }
    return TU_UAPI_OK;
}
```

GPUVA 范围必须从 64 KiB 起、页对齐、长度非零且结尾不越过 4 GiB。`tu_vm_leaf` 将 backing offset 和请求的 R/W/X 组合编码为本项目的 VALID+LEAF PTE。检查阶段按 L1 分组从设备 VRAM DMA 读回 L2 页；MAP 要求目标表项原本为零，UNMAP 要求它恰等于记录的 backing 与权限。任何不匹配先返回 INVALID，避免在确认整段现状前开始写表。

> **旧版 TLB 接线示意 6/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c

static int tu_vm_write_tables(TuVmSpace *space, u64 address, u64 bytes,
                              u64 physical, u32 permissions, bool install)
{
    u64 end = address + bytes;

    for (u64 va = address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 next = ((va >> 24) + 1U) << 24;
        int status = tu_vm_dma_page(space, table, true);

        if (status != TU_UAPI_OK)
            return status;
        if (next > end)
            next = end;
        for (u64 page = va; page < next; page += TU_VM_PAGE_BYTES) {
            u32 l2 = ((u32)page >> TU_VM_PAGE_SHIFT) & 0xffU;
            u8 *at = (u8 *)space->bounce.cpu_addr + l2 * sizeof(u64);
            u64 entry = install ?
                        tu_vm_leaf(physical + page - address,
                                    permissions) : 0;

            tu_vm_store_le64(at, entry);
        }
        status = tu_vm_dma_page(space, table, false);
        if (status != TU_UAPI_OK)
            return status;
        va = next;
    }
    if (!install)
        return TU_UAPI_OK;
    if (tu_vm_dma_page(space, space->root, true) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    for (u64 va = address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u8 *at = (u8 *)space->bounce.cpu_addr + l1 * sizeof(u64);
        u64 entry = (space->root + TU_VM_TABLE_ALIGN * (1U + l1)) |
                    TU_VM_PTE_VALID;

        tu_vm_store_le64(at, entry);
        va = ((va >> 24) + 1U) << 24;
    }
    return tu_vm_dma_page(space, space->root, false);
}

static void tu_vm_release_mapping(TuVmMapping *mapping)
{
    tu_bo_map_release(mapping->bo);
    tu_gpuva_map_release(mapping->range);
    *mapping = (TuVmMapping){0};
}
```

写表按 L1 分组对 L2 页做 DMA 读改写，MAP 写入叶 PTE，UNMAP 清零对应叶，保留同页其它区间的项。MAP 还读改写根表，让相应 L1 指向已有 L2 存储；UNMAP 不删除根表入口，以免影响同 L1 的其它映射。每次 DMA 都须返回成功，调用者才能继续发布失效。`tu_vm_release_mapping` 对称释放 BO、VA 引用并清空记录，必须在设备不再访问映射后调用。

> **旧版 TLB 接线示意 7/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c

int tu_gpu_vm_map(TuTask *owner, u64 context_handle, u64 address,
                  u64 bo_handle, u64 bo_offset, u64 bytes, u32 permissions)
{
    TuContext *context;
    TuGpuVaRange *range;
    TuBo *bo;
    TuVmSpace *space;
    TuVmMapping *mapping = NULL;
    u64 physical;
    u32 slot;
    bool updating = false;
    bool zero_failed = false;
    int status;

    if (!tu_vm_valid_range(address, bytes) || !permissions ||
        (permissions & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W |
                         TU_VM_ACCESS_X)))
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    slot = tu_context_slot(context);
    if (slot >= TU_VM_MAX_CONTEXTS) {
        tu_context_put(context);
        return TU_UAPI_EXECUTION;
    }
    space = &tu_vm_spaces[slot];
    if (space->unsafe || space->poisoned ||
        (space->allocated && space->context != context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        if (!tu_vm_mappings[i].active) {
            mapping = &tu_vm_mappings[i];
            break;
        }
    }
    if (!mapping) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    status = tu_bo_map_acquire(owner, context_handle, bo_handle,
                               bo_offset, bytes, &bo, &physical);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
    status = tu_gpuva_map_acquire(owner, context_handle, address,
                                   bytes, &range);
    if (status != TU_UAPI_OK) {
        tu_bo_map_release(bo);
        tu_context_put(context);
        return status;
    }
```

MAP 先验证整页范围与非零 R/W/X 权限，再用当前 Task 取得 Context 和可信槽。空间处于 unsafe/poisoned 或该槽属于别的 Context 时拒绝，映射记录槽耗尽返回 NO_MEMORY。BO 先按 owner、Context 与 backing offset 获取引用，随后 VA 按相同 Context 与完整预留获取引用。第二次获取失败立即放掉 BO 与临时 Context 引用，PTE 仍未修改。

> **旧版 TLB 接线示意 8/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c
    if (!space->allocated) {
        space->context = context;
        space->device = tu_context_device(context);
    }
    if (tu_vm_quiet(space) != TU_UAPI_OK) {
        status = TU_UAPI_BUSY;
        goto release_new;
    }
    if (!space->allocated) {
        status = tu_vm_allocate(space, context);
        if (status != TU_UAPI_OK) {
            zero_failed = space->allocated;
            goto release_new;
        }
    }
    status = tu_vm_check_tables(space, address, bytes, physical,
                                permissions, true);
    if (status == TU_UAPI_OK) {
        status = tu_vm_disable(space);
        if (status == TU_UAPI_OK)
            updating = true;
    }
    if (status == TU_UAPI_OK)
        status = tu_vm_write_tables(space, address, bytes, physical,
                                    permissions, true);
    if (status == TU_UAPI_OK) {
        TuContext *current;

        status = tu_context_acquire(owner, context_handle, &current);
        if (status == TU_UAPI_OK)
            tu_context_put(current);
    }
    if (status == TU_UAPI_OK)
        status = tu_vm_publish(space, address, bytes);
    if (status != TU_UAPI_OK)
        goto release_new;
    *mapping = (TuVmMapping){context, bo, range, address, bytes,
                             physical, permissions, owner->slot,
                             owner->generation, true};
    tu_context_put(context);
    return TU_UAPI_OK;
```

MAP 在设备静止后才首次分配页表，先检查目标 PTE 为空，再禁用配置并写 L2/根表。DMA 成功后重新取得 Context，确认 reset 没有让对象过期，才调用带本次完整区间的 `tu_vm_publish`。首次 MAP 写 ROOT，之后 MAP 只失效这段 VPN；发布成功才将 BO、VA 的临时引用转移到活映射记录。任何更新中失败都进入下一段的 poison/unsafe 回收路径，不能仅凭函数已写出 PTE 就返回成功。

> **旧版 TLB 接线示意 9/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c

release_new:
    if (updating || zero_failed)
        space->poisoned = true;
    if (updating && !space->unsafe &&
        tu_vm_disable(space) != TU_UAPI_OK)
        space->unsafe = true;
    if (space->unsafe) {
        space->context = context;
        /* Retain both provisional refs; the device may still access them. */
        *mapping = (TuVmMapping){context, bo, range, address, bytes,
                                 physical, permissions, owner->slot,
                                 owner->generation, true};
    } else {
        tu_bo_map_release(bo);
        tu_gpuva_map_release(range);
    }
    tu_context_put(context);
    return status;
}

static int tu_vm_quiet_or_recover(TuVmSpace *space)
{
    TuRing *ring = tu_bo_device_ring(space->device);
    int status = tu_vm_quiet(space);

    if ((status == TU_UAPI_STALE || status == TU_UAPI_EXECUTION) && ring &&
        tu_ring_init(ring, &tu_devices[space->device],
                     TU_RING_OFFSET, TU_RING_ENTRIES) == 0)
        status = tu_vm_quiet(space);
    return status;
}

int tu_gpu_vm_unmap(TuTask *owner, u64 context_handle,
                    u64 address, u64 bytes)
{
    TuContext *context;
    TuVmMapping *mapping = NULL;
    TuVmSpace *space;
    int status;

    if (!tu_vm_valid_range(address, bytes))
        return TU_UAPI_INVALID;
    status = tu_context_resolve(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        TuVmMapping *candidate = &tu_vm_mappings[i];

        if (candidate->active && candidate->context == context &&
            candidate->address == address && candidate->bytes == bytes) {
            mapping = candidate;
            break;
        }
    }
```

MAP 失败若已开始改表或清零失败，会把空间标为 poisoned；禁用也失败则升级为 unsafe。unsafe 分支保留临时 BO/VA 引用和映射记录，因为设备可能仍访问它们；确认安全时才撤销临时引用。`tu_vm_quiet_or_recover` 仅在 STALE/EXECUTION 时尝试重建 ring 后再次确认 quiet。UNMAP 首先按 owner、Context、完整地址与长度寻找活记录，找不到返回 INVALID，不提供局部拆分。

> **旧版 TLB 接线示意 10/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c
    if (!mapping)
        return TU_UAPI_INVALID;
    space = &tu_vm_spaces[tu_context_slot(context)];
    if (!space->allocated || space->unsafe ||
        tu_vm_quiet_or_recover(space) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    {
        TuContext *current;
        int generation_status = tu_context_acquire(owner, context_handle,
                                                   &current);

        if (generation_status == TU_UAPI_STALE) {
            /* Old device generation: retire refs without touching old PTEs. */
            if (tu_vm_disable(space) != TU_UAPI_OK)
                return TU_UAPI_EXECUTION;
            tu_vm_release_mapping(mapping);
            return TU_UAPI_OK;
        }
        if (generation_status != TU_UAPI_OK)
            return generation_status;
        tu_context_put(current);
    }
    if (space->poisoned) {
        if (tu_vm_disable(space) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        tu_vm_release_mapping(mapping);
        return TU_UAPI_OK;
    }
    status = tu_vm_check_tables(space, address, bytes, mapping->physical,
                                mapping->permissions, false);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_vm_disable(space);
    if (status == TU_UAPI_OK)
        status = tu_vm_write_tables(space, address, bytes,
                                    mapping->physical,
                                    mapping->permissions, false);
    if (status == TU_UAPI_OK) {
        TuContext *current;
        int generation_status = tu_context_acquire(owner, context_handle,
                                                   &current);

        if (generation_status == TU_UAPI_STALE) {
            /* Reset made this old Context unusable; never re-enable it. */
            tu_vm_release_mapping(mapping);
            return TU_UAPI_OK;
        }
        if (generation_status != TU_UAPI_OK)
            return generation_status;
        tu_context_put(current);
        status = tu_vm_publish(space, address, bytes);
    }
```

UNMAP 先确认页表空间已分配且设备静止，unsafe 状态直接拒绝。旧设备代或 poisoned 空间只禁用配置并撤引用，不碰旧 PTE、也不重新启用。正常路径先核对当前表项与映射记录相同，随后禁用配置、DMA 清除叶项，并再次检查 Context 代际。只有代际仍有效才按本次区间发布 RANGE 失效；reset 后过期则直接释放记录，不复活旧 Context。

> **旧版 TLB 接线示意 11/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c
    if (status != TU_UAPI_OK) {
        space->poisoned = true;
        if (tu_vm_disable(space) != TU_UAPI_OK)
            space->unsafe = true;
        return TU_UAPI_EXECUTION;
    }
    tu_vm_release_mapping(mapping);
    return TU_UAPI_OK;
}

int tu_gpu_vm_drop_context(TuContext *context)
{
    u32 slot = tu_context_slot(context);
    TuVmSpace *space;

    if (slot >= TU_VM_MAX_CONTEXTS)
        return TU_UAPI_INVALID;
    space = &tu_vm_spaces[slot];
    if (!space->allocated)
        return TU_UAPI_OK;
    if (space->context != context || space->unsafe)
        return TU_UAPI_EXECUTION;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_mappings[i].active &&
            tu_vm_mappings[i].context == context)
            return TU_UAPI_BUSY;
    if (tu_vm_quiet_or_recover(space) != TU_UAPI_OK ||
        tu_vm_disable(space) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    if (tu_bo_backing_free(space->device, space->root,
                            TU_VM_PT_BYTES) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    dma_free_pages(&space->bounce);
    *space = (TuVmSpace){0};
    return TU_UAPI_OK;
}

int tu_gpu_vm_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        TuVmMapping *mapping = &tu_vm_mappings[i];
        TuVmSpace *space;

        if (!mapping->active || mapping->owner_slot != owner->slot ||
            mapping->owner_generation != owner->generation)
            continue;
        space = &tu_vm_spaces[tu_context_slot(mapping->context)];
        if (space->unsafe || tu_vm_quiet_or_recover(space) != TU_UAPI_OK ||
            tu_vm_disable(space) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        tu_vm_release_mapping(mapping);
    }
    return TU_UAPI_OK;
}
```

UNMAP 发布失败会 poison 空间，禁用无法确认时又标 unsafe；此时不释放映射引用。成功才撤 BO/VA 引用，允许各自对象后续销毁。Context 回收要求无活映射、设备静止且配置已禁用，然后归还页表 VRAM extent 与 DMA bounce；清空空间也会清除 `configured`。Task owner 清理逐条确认 quiet 与 disable 后撤引用，任何不能静止的记录都会阻止继续释放底层资源。

> **旧版 TLB 接线示意 12/12**：保留代码供阅读，不可覆盖前置 Pool、FREE 与 Managed 的累计文件。
```c

int tu_gpu_vm_submit(TuTask *owner, u64 context_handle, u64 code_va,
                     u64 args_va, u32 grid, u32 block, u32 shared,
                     u64 *seqno)
{
    TuContext *context;
    TuVmSpace *space;
    TuRing *ring;
    GPGPUCommand command = {0};
    int status;

    if (!seqno || code_va < TU_VM_PAGE_BYTES ||
        args_va < TU_VM_PAGE_BYTES ||
        code_va >= 0x100000000ULL || args_va >= 0x100000000ULL ||
        (code_va & 3U) || (args_va & 3U) ||
        !grid || grid > 16U || block < 32U || block > 128U ||
        (block & 31U) || shared > 4096U)
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    space = &tu_vm_spaces[tu_context_slot(context)];
    ring = tu_bo_device_ring(tu_context_device(context));
    if (!space->allocated || space->context != context ||
        !space->enabled || space->unsafe || space->poisoned || !ring) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.flags = GPGPU_CMD_FLAG_VM | tu_context_slot(context);
    command.kernel_addr = code_va;
    command.kernel_args = args_va;
    command.grid_dim[0] = grid;
    command.grid_dim[1] = command.grid_dim[2] = 1U;
    command.block_dim[0] = block;
    command.block_dim[1] = command.block_dim[2] = 1U;
    command.shared_mem_size = shared;
    status = tu_ring_submit(ring, &command, seqno) == 0 ?
             TU_UAPI_OK : TU_UAPI_EXECUTION;
    tu_context_put(context);
    return status;
}
```

固定内核提交 helper 验证代码与参数 GPUVA、几何及当前 Task 的 Context 代际，再要求空间已分配、启用且非 poisoned/unsafe。它从可信 Context 对象取得设备槽，编码 VM flag 与地址并经 ring 提交；U 态请求不能直接写槽号或页表根。提交成功只返回 seqno，仍要等待设备 Fence、检查 fault 和读回结果才能证明执行。MAP 与 UNMAP 都在前段把各自变动的区间传给同一个发布函数，旧设备代的 UNMAP 则不会重新启用旧配置。

## 双CTA计数核验

固定 RV32 程序用 `mhartid` 的高位取得 CTA index，低五位取得 lane。`linear=CTA×32+lane`，因此两 CTA 的 64 个输出槽互不重叠；U16 的单 CTA `vec_add` 使用另一套索引。每个 CTA 在 `block=32` 下运行一个 warp，U11 的两个 Worker 各启动一项。`WORKER0_JOBS=1`、`WORKER1_JOBS=1` 与 `CTA_COMPLETIONS=2` 联合核对两条执行路径和最终结果。

| GPUVA | VPN 低四位 | 映射 | 每 CTA 中的用途 |
| --- | ---: | --- | --- |
| `0x10000` | 1 | X | 17 条 RV32 指令取指 |
| `0x20000` | 2 | R | 三个 GPUVA 参数 `A/B/C` |
| `0x30000` | 3 | R | 32 个 A 元素 |
| `0x40000` | 4 | R | 32 个 B 元素 |
| `0x50000` | 5 | W | 32 个 C 元素 |

五个 VPN 的低四位不同，所以这个 16 项直映表不会因本程序的五个页互相冲突。每 CTA 的一次提交有 17 次真正取指、`3×32` 次参数 `LW`、`2×32` 次 A/B `LW`、32 次 C `SW`，合计 209 次有观察性的翻译；两个 CTA 合计 418 次。scoreboard 对候选指令所做的试探取指使用非观察模式，不计入命中/缺失；permission fault 的那一次失败访问也不计入成功翻译计数。固定断言同时比较命中与缺失，防止只把 miss 计数强行设为零而没有真实访问。

| 连续提交 | A 的 backing | 每 worker 缺失 | 全卡缺失 | 全卡命中 | 数值要求 |
| --- | --- | ---: | ---: | ---: | --- |
| 冷态 round1 | BO A0 | 5 | 10 | 408 | 64 项 `A+B` |
| 不改页表 round2 | BO A0 | 0 | 0 | 418 | 新输入的 64 项 `A+B` |
| 只换 A round3 | BO A1 | 1 | 2 | 416 | 再换输入的 64 项 `A+B` |

round1 与 round2 之间只用既有单页 PCI DMA 改写输入，不重置设备、Context 或页表配置。round2 与 round3 之间先 UNMAP A，再把同一预留映射到另一个真实 BO；这两次更新都只失效 A 的 VPN3。B、代码、参数、C 的缓存仍应保留，第三次各 worker 只有 A 缺失一次；如果只证明总 `TLB_HITS` 大于零，就无法排除把其它页也错误清空的实现。

输入逐卡、逐轮变化：`A[i]=card×10000+round×257+3i`，`B[i]=71+5i`，`C[i]` 初始为哨兵。设备完成 Fence 后经 D2H 读回 64 个 `C[i]=A[i]+B[i]`，由内核逐项比较。Context 复用例在 card0 保留原 Context 的同时创建第二个 Context：二者 GPUVA 相同，但 BO、输入和预期值不同。两次 dispatch 先后提交，第二次正确数值与冷缺失共同检验 Context 身份进入翻译键。

不同输入不是装饰性的 round 标签：同一页表地址在 round1 与 round2 之间保持不变，只有 DMA 写入的内容变化，故稳态 `misses=0` 仍必须输出新的数值。只换 A 时，VA 仍是 `0x30000`，但 BO handle 和实际显存 backing 都不同；若设备错误沿旧缓存翻译取数，`C=A+B` 的逐项断言应失败。第二个 Context 沿相同 VA 但不同 BO 的验证发生在主序列之后，不参与 cold→warm→A-only 的 10/0/2 比较。

## 缓存与页表权限分歧

单纯让已缓存的 R-only A 遇到一次 `SW` 不能证明命中权限真的起作用：即便设备重新步进页表，仍会看见 R-only 并报错。本章采用受信固定内核的原始 PTE 注入，故意制造缓存条目与显存页表不同；它只用于验证模型边界，不是允许公开 MAP 绕过失效的 API。另一个 fresh fixture 先正常运行，让 W-only C 的条目进入 worker 缓存；固定内核在 `CONTROL=0` 后以真实 4 KiB DMA 读出 C 的 L2 页，仅给该叶项 OR 上 R 位，再 DMA 写回并读回逐字核对，证明物理页地址和其它 PTE 位未变。

固定测试对注入页作逐字节前后对照：只有 C 对应的叶项第一个小端字节可增加 `TU_VM_PTE_R`，其余 4095 字节和该表项的其余七字节必须完全相同。把 PTE 改成 R|W 后，显存页表 walker 许可读取 C；已有 TLB 条目仍保存先前的 W-only 权限。无失效时这次读取仍须故障，范围失效后才取得新权限，因而区分缓存命中与重新 walker。注入先确认设备静止、禁用目标配置，再经 PCI DMA 修改显存页表。

负例在上述写回后不改 ROOT、GENERATION、Context 或范围失效设置，重新启用并把参数改成 `{C,B,C}`。同一 RV32 程序、单 CTA 的第一个 C `LW` 必须仍用缓存内 W-only 权限而给 `R/PERMISSION`，`FAULT_SEQ` 对应本次命令，成功 completed_seq 不前进。失败访问本身不计 hit/miss，因此不拿某个命中魔数当权限证明；两份相异的权限状态及真实 fault 才构成区分。负例后通过 ring Reset 确认 worker quiet，旧 Context 为 STALE，再按 U16 清理顺序释放对象。

配对正例使用另一张 fresh Context 与 BO，再做同样的 warm 和 PTE R 位注入。这次只对 C 的 VPN5 发布 RANGE 失效：检查 serial 恰增加一次、SELECT/ROOT/GENERATION 不变、ENABLE 恢复。参数同样为 `{C,B,C}`，两 CTA 的每个 lane 读旧 `C=A+B`，再加原 `B` 写回同槽；64 项精确应为 `A+2B`，同时 `misses=2`、`hits=416`。固定消费者不会调用会覆盖 C 的普通 warm helper 来伪造这个结果。

Reset 后新 Context 的空缓存会产生冷缺失；设备清表源码、旧 Context 返回 STALE 和新 Context 的冷数值共同验证代际切换。单个 miss 计数既可来自清表，也可来自旧条目的代际不匹配，因此门禁联合使用三类证据。失败 dispatch 保留此前 lane 已执行的 store；本例权限 fault 出现在读输入阶段，输出保持原值依赖这个具体触发位置。

负例和正例各使用 fresh Context，而不是在故障后偷偷重置再继续使用旧 Context。负例中 GPU 读 C 时故障，成功 Fence 不前进；随后 `tu_ring_init` 内的 Reset 要确认旧 worker 已静止，旧 Context 的设备代变为 STALE，才依次释放 VM 映射引用、VA、BO、页表中转页。配对正例先重新 warm 到 W-only C 条目，再仅失效 VPN5；因此两次实验对照的是范围失效有无，而不是旧 fault 状态与新状态混杂。

## 验证与下一步

冷态每 Worker 五个 miss，稳态输入虽经 DMA 改写却不失效页表，只换 A 则各 Worker 仅对 VPN3 再 miss 一次。数值仍须逐项匹配 `A+B`；若 miss 正确而输出沿用旧 BO，检查 KMD 是否真正写回新 PTE。权限负例先把 C 的叶项由 W 改为 R|W、但不发范围失效，已有 W-only 缓存仍须拒绝读取；配对正例只失效 VPN5，允许读取并得到 `A+2B`。失败后先由 reset 确认 Worker 静止，再清 VM、BO 与页表引用。

U24 的 serial 只确认本次范围失效；多条 MAP/UNMAP 的原子提交与失败保持交由 [U25](26-vm-bind-transactions.md) 处理。

## 可重放的本章源码增量

上文十二段旧排序源码仅供比较，不能覆盖已经前置的 Pool、FREE 和 Managed 实现。本章从 U23 累计文件精确替换下面三个确有变化的完整文件：内核只把后续映射的发布改为 `RANGE`，设备才首次绑定 Worker 的 16 项 TLB 并暴露命中/缺失寄存器。按同一相对路径下载到 `examples/tutorial/development/`，前置哈希必须与库存一致；这些文件仍须通过 U24 固定的单卡和六卡测试，不能靠下载记录代替运行结果。

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u24/kernel/gpu_vm.c>`（替换）。
<!-- tu-source-file unit=24 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u24/kernel/gpu_vm.c mode=replace -->

- {download}`device/tu_worker.c <../../examples/tutorial/chapter_sources/u24/device/tu_worker.c>`（替换）。
<!-- tu-source-file unit=24 path=device/tu_worker.c source=examples/tutorial/chapter_sources/u24/device/tu_worker.c mode=replace -->

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u24/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=24 path=device/tu_device.c source=examples/tutorial/chapter_sources/u24/device/tu_device.c mode=replace -->
