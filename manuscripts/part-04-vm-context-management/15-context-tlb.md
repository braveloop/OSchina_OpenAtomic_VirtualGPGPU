# U15：用真实范围失效保留未改动页的 TLB 命中

> 本页 `tu-source mode=replace` 按 `part` 保存 U15 的同根同代 TLB 范围失效历史文件，供该阶段独立重放；当前参考实现以 `examples/tutorial/reference/` 为准。

[U14](../part-03-user-address-objects/14-gpu-page-walker.md) 已用 Context L1/L2 页表翻译 GPUVA；U15 在同一页表根与代际内只失效被修改的 64 KiB 页。两个真实设备 Worker 在固定程序里观察冷页表步进、稳态命中、替换 A 后其它四页仍命中，计数顺序为 10/0/2。这个序列和回读数值共同验证失效范围，没有把只读计数当作数据正确性的替代。

从 U14 可抄产物继续，本章给出 `examples/tutorial/development/kernel/gpu_vm.c` 的完整累计文件，核心变化在空间状态和发布分支。`support/tu_contract.h` 与 `tu_main.c` 的 U15 入口由提供的累计运行骨架接入；固定消费者是 `tests/units/u15.c` 和真实 RV32 程序 `tests/gpu/tlb_probe.S`。页表及 TLB 设备逻辑仍来自本项目源码，验证要同时覆盖 GPU 取指、访存、Fence 和回读。

```bash
make -C examples/tutorial run UNIT=15 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=15 PROFILE=development DEVICES=6
```

`TU_UNIT=15` 选择本章累计固件，`TU_STAGE=15` 是设备能力级别。单卡和六卡是同一程序的两种拓扑配置；固定程序还逐卡验证相同的翻译因果链，不能把六卡次数算成六个章节。development 中 U14 及更早的代码由正文累积而来，U15 的页表发布增量必须自己实现；默认 TODO 不能回退到 reference。

历史参考版快照 `b75475102d49f4d0` 的单卡与六卡运行记录分别为 `TU RUN PASS unit=15 profile=reference devices=1 markers=16` 和 `TU RUN PASS unit=15 profile=reference devices=6 markers=16`。当时串口记录 `TU U15 CHECK two-worker TLB range, context and permission`，随后为 `TU UNIT PASS unit=15`。旧格式文稿曾在隔离快照 `279995a4…` 从 U00 累计回放，并以 development U15 单卡、六卡运行，得到 `TU DOC REPLAY PASS mode=cumulative through=15 executed_units=15 runs=2`；该记录不表示当前完整文件版已重新运行，也不涵盖 U00–14 每个独立镜像。

## 前驱状态与本章唯一新增的持久状态

U14 的 `TuVmSpace` 存了 Context、页表根、VM generation、DMA 中转页与 `allocated/enabled/poisoned/unsafe` 状态。`enabled` 只表示当前设备配置是否放行新 VM 提交，更新页表之前会暂时清零，因此不能用它判断“这个空间是否已经发布过 ROOT/GENERATION”。本章增加 `configured`，只在首次 ROOT/GENERATION 写入、核对并成功启用之后置真；Context 销毁时整项清零。这样首次 MAP 仍走完整配置，后续 MAP/UNMAP 才能走同根同代的范围失效路径。

设备的 TLB 是每个 Worker 自有的 16 项直映缓存，索引用 VPN 的低四位。条目保存 Context 槽号、VM generation、VPN、64 KiB 物理显存页与 R/W/X；容量和替换方式均是本章软件模型参数。`CONTROL=0` 禁止新的 VM dispatch，但保留缓存；ROOT/GENERATION 在设备静止且禁用时写入，会清选中 Context 的全部条目。`INVALIDATE=RANGE` 对两个 Worker 中该 Context 指定 VPN 范围逐项失效，完成后 MMIO serial 增一；其他 Context 和 VPN 保持原值。

| 阶段 | ROOT / GENERATION | 本卡页表 DMA | INVALIDATE | 可观察结果 |
| --- | --- | --- | --- | --- |
| 首次映射 | 写入并核对 | 上传根/L2 | 全 Context 配置清理 | 缓存为空，允许首次提交 |
| 后续 MAP | 不重写 | 只改受影响 L2 与根表 | 变动区间的 `RANGE` | 其它 VPN 仍在缓存 |
| 后续 UNMAP | 不重写 | 清受影响 L2 叶项 | 同一区间的 `RANGE` | 被删页不能沿旧条目访问 |
| Reset | 设备清空配置与 TLB | 旧页表仍属于旧 Context 清理责任 | 不把旧代重新发布 | 旧 Context 操作返回 STALE |

表中“只改受影响 L2”仍需遵守 U14 的真实 DMA 读改写和 Fence：更新同一 L2 页时不能清除其它预留的表项。首次 MAP 的根表写入仍必要，因为尚无已发布的页表根；后续 MAP/UNMAP 不重写 ROOT/GENERATION 才使稳态 TLB 测试有意义。若把每次 MAP 都伪装成“新根”，缓存总被全清，后续 `misses=2` 会退化成 `misses=10`。

## 发布顺序不能跳过设备静止与读回

页表修改仍先通过 U14 的对象与范围预检，真实 BO 与 GPUVA 映射引用先获取，设备静止后才将目标 Context `CONTROL` 置零。KMD 用同一张 4 KiB guest DMA 中转页读、改、写显存 PTE，等待每个 DMA Fence 并取得 acquire 可见性，再确认 Context 设备代未变。首次发布 ROOT/GENERATION 并读回；已配置的空间则把变动 GPUVA 起点和页数写入范围寄存器，发布 `INVALIDATE=RANGE` 后检查 serial 恰增加一次、SELECT/ROOT/GENERATION/CONTROL 仍对应目标 Context，并确认 ERROR 仍为零。

只有这些检查全部通过才写 `CONTROL=ENABLE`，再读回 ENABLE 与原 VM generation。若 DMA 未确认设备静止，沿 U14 的 unsafe/fail-stop 路径保留可能被设备访问的页与引用；修改开始后读回或失效失败时，空间进入 poisoned 并保留可能已写入的部分 PTE。该失败持续记录在目标 Context；后续成功 Fence 仅证明自身提交完成。

范围失效的输入是 KMD 刚更新的完整映射区间，不接受用户直接传入 TLB slot、页表根或 serial。KMD 从当前 Task 的 opaque Context 验证 owner/设备代，再用可信的 Context 槽号选配置；若 Reset 让该 Context 过期，旧映射只能静止后清理，不能借旧 ROOT/GENERATION 再启用。一个未被真正提交或未等 Fence 的 PTE 写入不属于本章的成功发布。

## 同根发布与 GPUVM 完整文件

`examples/tutorial/development/kernel/gpu_vm.c` 共十二段，按顺序拼接后写入该路径。文件保留 U14 的 owner、BO、VA、DMA 和失败清理路径，同时增加 `configured` 与变动范围发布。读者可以沿空间状态、首次发布、范围失效和 MAP/UNMAP 调用点，核对同根同代更新的因果链。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=1/12 -->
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
<!-- /tu-source -->

`TuVmSpace` 新增 `configured`，记录 ROOT/GENERATION 是否曾成功发布；`enabled` 在修改页表前会临时变假，不能承担这个判别。映射记录继续持有 BO 与 VA 引用，空间表的 Context 指针只是借用，因此不会形成自引用循环。每卡的 VM generation 独立递增，旧槽重用不能沿用旧代际。小端读写 helper 把 64 位 PTE 明确编码成设备所见字节序。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=2/12 -->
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
<!-- /tu-source -->

`tu_vm_quiet` 同时检查 reset 代、设备错误、ring head/tail 和 BUSY，成功时用 acquire 确认设备访问已收口。`tu_vm_disable` 以可信 Context 槽选择配置，写 CONTROL=0 并读回，失败便不能开始改页表。新的 `tu_vm_publish` 接收本次变动的地址和长度，在十五级后可据此选择范围失效；低级别编译仍保留旧发布接口行为。地址参数的使用与 serial 校验紧接下一段。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=3/12 -->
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
<!-- /tu-source -->

已配置空间先记录失效 serial，检查地址与页数可编码，再写范围寄存器和 `INVALIDATE=RANGE`。读回要求 serial 恰增一，且 SELECT、ROOT、GENERATION、CONTROL 与错误状态仍符合原 Context；任何一步失败都不能重新启用。首次发布才写 ROOT 两字与 generation，并同样核对读回。最后 ENABLE 成功才把 `enabled` 和 `configured` 都置真，这避免后续 MAP 误走全量重配而清掉未改页的缓存。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=4/12 -->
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
<!-- /tu-source -->

页表 DMA 只能访问已分配的 17×64 KiB 存储范围，并通过 4 KiB bounce 页与本卡 ring 搬运。失败的 Fence 若不能经 ring reset 确认静止，会标记 `unsafe`，此时中转页和页表 extent 不能释放。首次分配从 BO arena 取得真实 VRAM backing，分配 bounce 后增加该卡 VM generation，并用 DMA 清零整个页表空间。任一分配失败按已经取得的资源回滚，已进入不安全状态则保留资源供 fail-stop 路径处理。

`configured` 不能等同 `enabled`：更新页表时后者会临时清零，而前者记住这个空间曾成功发布过根与代。发布函数现在取得刚变动的虚拟区间，后续失效只能覆盖它。`TU_STAGE` 条件保留 U14 构建级别的原有写根路径，并消除旧级别对新增参数的未使用告警；它不是给 U14 补上 U15 缓存能力。进入发布函数前仍必须由上层完成设备静止与 DMA Fence，不能把 `configured` 当静止证明。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=5/12 -->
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
<!-- /tu-source -->

GPUVA 范围必须从 64 KiB 起、页对齐、长度非零且结尾不越过 4 GiB。`tu_vm_leaf` 将 backing offset 和请求的 R/W/X 组合编码为本项目的 VALID+LEAF PTE。检查阶段按 L1 分组从设备 VRAM DMA 读回 L2 页；MAP 要求目标表项原本为零，UNMAP 要求它恰等于记录的 backing 与权限。任何不匹配先返回 INVALID，避免在确认整段现状前开始写表。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=6/12 -->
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
<!-- /tu-source -->

写表按 L1 分组对 L2 页做 DMA 读改写，MAP 写入叶 PTE，UNMAP 清零对应叶，保留同页其它区间的项。MAP 还读改写根表，让相应 L1 指向已有 L2 存储；UNMAP 不删除根表入口，以免影响同 L1 的其它映射。每次 DMA 都须返回成功，调用者才能继续发布失效。`tu_vm_release_mapping` 对称释放 BO、VA 引用并清空记录，必须在设备不再访问映射后调用。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=7/12 -->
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
<!-- /tu-source -->

MAP 先验证整页范围与非零 R/W/X 权限，再用当前 Task 取得 Context 和可信槽。空间处于 unsafe/poisoned 或该槽属于别的 Context 时拒绝，映射记录槽耗尽返回 NO_MEMORY。BO 先按 owner、Context 与 backing offset 获取引用，随后 VA 按相同 Context 与完整预留获取引用。第二次获取失败立即放掉 BO 与临时 Context 引用，PTE 仍未修改。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=8/12 -->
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
<!-- /tu-source -->

MAP 在设备静止后才首次分配页表，先检查目标 PTE 为空，再禁用配置并写 L2/根表。DMA 成功后重新取得 Context，确认 reset 没有让对象过期，才调用带本次完整区间的 `tu_vm_publish`。首次 MAP 写 ROOT，之后 MAP 只失效这段 VPN；发布成功才将 BO、VA 的临时引用转移到活映射记录。任何更新中失败都进入下一段的 poison/unsafe 回收路径，不能仅凭函数已写出 PTE 就返回成功。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=9/12 -->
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
<!-- /tu-source -->

MAP 失败若已开始改表或清零失败，会把空间标为 poisoned；禁用也失败则升级为 unsafe。unsafe 分支保留临时 BO/VA 引用和映射记录，因为设备可能仍访问它们；确认安全时才撤销临时引用。`tu_vm_quiet_or_recover` 仅在 STALE/EXECUTION 时尝试重建 ring 后再次确认 quiet。UNMAP 首先按 owner、Context、完整地址与长度寻找活记录，找不到返回 INVALID，不提供局部拆分。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=10/12 -->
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
<!-- /tu-source -->

UNMAP 先确认页表空间已分配且设备静止，unsafe 状态直接拒绝。旧设备代或 poisoned 空间只禁用配置并撤引用，不碰旧 PTE、也不重新启用。正常路径先核对当前表项与映射记录相同，随后禁用配置、DMA 清除叶项，并再次检查 Context 代际。只有代际仍有效才按本次区间发布 RANGE 失效；reset 后过期则直接释放记录，不复活旧 Context。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=11/12 -->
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
<!-- /tu-source -->

UNMAP 发布失败会 poison 空间，禁用无法确认时又标 unsafe；此时不释放映射引用。成功才撤 BO/VA 引用，允许各自对象后续销毁。Context 回收要求无活映射、设备静止且配置已禁用，然后归还页表 VRAM extent 与 DMA bounce；清空空间也会清除 `configured`。Task owner 清理逐条确认 quiet 与 disable 后撤引用，任何不能静止的记录都会阻止继续释放底层资源。

<!-- tu-source unit=15 path=kernel/gpu_vm.c mode=replace part=12/12 -->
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
<!-- /tu-source -->

固定内核提交 helper 验证代码与参数 GPUVA、几何及当前 Task 的 Context 代际，再要求空间已分配、启用且非 poisoned/unsafe。它从可信 Context 对象取得设备槽，编码 VM flag 与地址并经 ring 提交；U 态请求不能直接写槽号或页表根。提交成功只返回 seqno，仍要等待设备 Fence、检查 fault 和读回结果才能证明执行。MAP 与 UNMAP 都在前段把各自变动的区间传给同一个发布函数，旧设备代的 UNMAP 则不会重新启用旧配置。

## 两 CTA 程序怎样数出 10、0、2

固定 RV32 程序用 `mhartid` 的高位取得 CTA index，低五位取得 lane。`linear=CTA×32+lane`，因此两 CTA 的 64 个输出槽互不重叠；U14 的单 CTA `vec_add` 使用另一套索引。每个 CTA 在 `block=32` 下运行一个 warp，U09 的两个 Worker 各启动一项。`WORKER0_JOBS=1`、`WORKER1_JOBS=1` 与 `CTA_COMPLETIONS=2` 联合核对两条执行路径和最终结果。

| GPUVA | VPN 低四位 | 映射 | 每 CTA 中的用途 |
| --- | ---: | --- | --- |
| `0x10000` | 1 | X | 17 条 RV32 指令取指 |
| `0x20000` | 2 | R | 三个 GPUVA 参数 `A/B/C` |
| `0x30000` | 3 | R | 32 个 A 元素 |
| `0x40000` | 4 | R | 32 个 B 元素 |
| `0x50000` | 5 | W | 32 个 C 元素 |

五个 VPN 的低四位不同，所以这个 16 项直映表不会因本程序的五个页互相冲突。每 CTA 的一次提交有 17 次真正取指、`3×32` 次参数 `LW`、`2×32` 次 A/B `LW`、32 次 C `SW`，合计 209 次有观察性的翻译；两个 CTA 合计 418 次。scoreboard 对候选指令所做的试探取指使用非观察模式，不计入命中/缺失；permission fault 的那一次失败访问也不计入成功翻译计数。固定断言同时比较命中与缺失，防止只把 miss 计数强行设为零而没有真实访问。

固定 GPU 程序的关键地址计算与访存如下，完整文件由 `tests/gpu/tlb_probe.S` 作为固定消费者提供：

> **示意片段**：示意 GPUVM 访问前装入地址并通过 Context/TLB 解析权限。

```asm
    lw      a1, 0(a0)
    lw      a2, 4(a0)
    lw      a3, 8(a0)
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    andi    t2, t0, 31
    slli    t1, t1, 5
    add     t2, t2, t1
    slli    t2, t2, 2
    add     t3, a1, t2
    lw      t4, 0(t3)
    add     t3, a2, t2
    lw      t5, 0(t3)
    add     t4, t4, t5
    add     t3, a3, t2
    sw      t4, 0(t3)
    ebreak
```

`mhartid` 在本设备模型中编码 CTA、warp 与 lane；本章 `block=32`，故取高位 CTA 加低五位 lane 恰好得到不重叠的 0–63 线性索引。`andi 31` 是 RV32I 可编码的 12 位立即数，不需要乘法扩展或宿主代算。三个参数读取、A/B 两次输入读取、一次 C 写入都经过显存页表，`ebreak` 仅结束本项目设备模型的 dispatch。这个片段是固定 GPU 消费者的可读摘录，不是要替换 development 内核模块的 `tu-source`。

| 连续提交 | A 的 backing | 每 worker 缺失 | 全卡缺失 | 全卡命中 | 数值要求 |
| --- | --- | ---: | ---: | ---: | --- |
| 冷态 round1 | BO A0 | 5 | 10 | 408 | 64 项 `A+B` |
| 不改页表 round2 | BO A0 | 0 | 0 | 418 | 新输入的 64 项 `A+B` |
| 只换 A round3 | BO A1 | 1 | 2 | 416 | 再换输入的 64 项 `A+B` |

round1 与 round2 之间只用既有单页 PCI DMA 改写输入，不重置设备、Context 或页表配置。round2 与 round3 之间先 UNMAP A，再把同一预留映射到另一个真实 BO；这两次更新都只失效 A 的 VPN3。B、代码、参数、C 的缓存仍应保留，第三次各 worker 只有 A 缺失一次；如果只证明总 `TLB_HITS` 大于零，就无法排除把其它页也错误清空的实现。

输入逐卡、逐轮变化：`A[i]=card×10000+round×257+3i`，`B[i]=71+5i`，`C[i]` 初始为哨兵。设备完成 Fence 后经 D2H 读回 64 个 `C[i]=A[i]+B[i]`，由内核逐项比较。Context 复用例在 card0 保留原 Context 的同时创建第二个 Context：二者 GPUVA 相同，但 BO、输入和预期值不同。两次 dispatch 先后提交，第二次正确数值与冷缺失共同检验 Context 身份进入翻译键。

不同输入不是装饰性的 round 标签：同一页表地址在 round1 与 round2 之间保持不变，只有 DMA 写入的内容变化，故稳态 `misses=0` 仍必须输出新的数值。只换 A 时，VA 仍是 `0x30000`，但 BO handle 和实际显存 backing 都不同；若设备错误沿旧缓存翻译取数，`C=A+B` 的逐项断言应失败。第二个 Context 沿相同 VA 但不同 BO 的验证发生在主序列之后，不参与 cold→warm→A-only 的 10/0/2 比较。

## 缓存权限与显存 PTE 不一致时怎样区分 walker

单纯让已缓存的 R-only A 遇到一次 `SW` 不能证明命中权限真的起作用：即便设备重新步进页表，仍会看见 R-only 并报错。本章采用受信固定内核的原始 PTE 注入，故意制造缓存条目与显存页表不同；它只用于验证模型边界，不是允许公开 MAP 绕过失效的 API。另一个 fresh fixture 先正常运行，让 W-only C 的条目进入 worker 缓存；固定内核在 `CONTROL=0` 后以真实 4 KiB DMA 读出 C 的 L2 页，仅给该叶项 OR 上 R 位，再 DMA 写回并读回逐字核对，证明物理页地址和其它 PTE 位未变。

固定测试对注入页作逐字节前后对照：只有 C 对应的叶项第一个小端字节可增加 `TU_VM_PTE_R`，其余 4095 字节和该表项的其余七字节必须完全相同。把 PTE 改成 R|W 后，显存页表 walker 许可读取 C；已有 TLB 条目仍保存先前的 W-only 权限。无失效时这次读取仍须故障，范围失效后才取得新权限，因而区分缓存命中与重新 walker。注入先确认设备静止、禁用目标配置，再经 PCI DMA 修改显存页表。

负例在上述写回后不改 ROOT、GENERATION、Context 或范围失效设置，重新启用并把参数改成 `{C,B,C}`。同一 RV32 程序、单 CTA 的第一个 C `LW` 必须仍用缓存内 W-only 权限而给 `R/PERMISSION`，`FAULT_SEQ` 对应本次命令，成功 completed_seq 不前进。失败访问本身不计 hit/miss，因此不拿某个命中魔数当权限证明；两份相异的权限状态及真实 fault 才构成区分。负例后通过 ring Reset 确认 worker quiet，旧 Context 为 STALE，再按 U14 清理顺序释放对象。

配对正例使用另一张 fresh Context 与 BO，再做同样的 warm 和 PTE R 位注入。这次只对 C 的 VPN5 发布 RANGE 失效：检查 serial 恰增加一次、SELECT/ROOT/GENERATION 不变、ENABLE 恢复。参数同样为 `{C,B,C}`，两 CTA 的每个 lane 读旧 `C=A+B`，再加原 `B` 写回同槽；64 项精确应为 `A+2B`，同时 `misses=2`、`hits=416`。固定消费者不会调用会覆盖 C 的普通 warm helper 来伪造这个结果。

Reset 后新 Context 的空缓存会产生冷缺失；设备清表源码、旧 Context 返回 STALE 和新 Context 的冷数值共同验证代际切换。单个 miss 计数既可来自清表，也可来自旧条目的代际不匹配，因此门禁联合使用三类证据。失败 dispatch 保留此前 lane 已执行的 store；本例权限 fault 出现在读输入阶段，输出保持原值依赖这个具体触发位置。

负例和正例各使用 fresh Context，而不是在故障后偷偷重置再继续使用旧 Context。负例中 GPU 读 C 时故障，成功 Fence 不前进；随后 `tu_ring_init` 内的 Reset 要确认旧 worker 已静止，旧 Context 的设备代变为 STALE，才依次释放 VM 映射引用、VA、BO、页表中转页。配对正例先重新 warm 到 W-only C 条目，再仅失效 VPN5；因此两次实验对照的是范围失效有无，而不是旧 fault 状态与新状态混杂。

## 诊断、清理和能力边界

若冷态不是 10 个 miss，先确认五个 VPN 低四位不同、代码确实包含 17 条可执行 RV32 指令，并核对每次 issue 的观察模式。若稳态仍有缺失，先查是否错误重写 ROOT/GENERATION，或把 `CONTROL=0` 实现成了全缓存清理。只换 A 后若出现 10 个 miss，应沿 KMD 的范围起点、页数、serial 与设备 `tu_vm_tlb_invalidate` 的 Context/VPN 过滤逐项排查；若输出数值错误，还须检查 BO 映射是否真换了物理 backing、两 CTA 的 linear 是否相撞。

DMA、Fence 或失效读回失败时，先确认相关工作 quiet，再撤本次页表、bounce 和 BO 临时引用；确认前保留设备仍可能访问的页面并停止进一步提交。U14 的 poisoned/unsafe 边界继续约束这一收尾。U15 的 16 项直映缓存只处理当前 Context 与 RANGE 失效；异步 VM_BIND、批量回滚和页故障服务由后续章节分别实现。

按当前固定消费者，可先记录三个连续正向提交各自的 `TLB_HITS/MISSES` 与 64 项首错位置，再检查显存表项注入的整页回读和独立的权限故障。若 `misses=2` 但数值仍是旧 A，先看 KMD 是否仅失效了缓存而未把新 BO 的 PTE 经 DMA 写入；若数值正确但 `misses=10`，先看是否错误重写了 ROOT/GENERATION。两个 worker 的作业计数须各为一、完成 CTA 总数须为二，逐 worker 计数与 Fence、GPU 数值及清理共同构成每卡成功条件。

本章的记录宜把四类量分开保存，而不是只留一个 PASS 字符串：本次固件与设备源指纹、每轮的命中/缺失计数、两 worker 的 CTA 启动及完成数、64 项输出的逐值比较。首轮还须记录五个虚拟页的实际地址，确认索引 1–5 没有无意冲突；只换 A 时记录范围起点 `0x30000`、页数 1、serial 的前后值。受信 PTE 注入例要保存整页回读是否仅 R 位改变，并把不失效的故障与失效后的数值成功分列。这些记录各自证明不同环节，任何一个环节失败都不能用其它计数代替。

若当前 development 固件在进入本章固定测试前返回非零，先核对 `gpu_vm.c` 十二段是否按顺序拼成完整文件，以及 U14 的其它完整文件是否已写入相应路径。若编译失败，检查 `tu_vm_publish` 的三参数签名与 MAP、UNMAP 两处调用是否一致，不应另写绕过校验的入口。若编译过但首轮缺失数错误，再查设备编译级别、每 worker TLB 生命周期与试探取指是否错误安装条目。单卡正确而六卡出错时，还要检查每卡 Context、BO backing、worker 计数和 DMA staging 是否被错误共用。

[Linux DRM VM_BIND 文档](https://docs.kernel.org/gpu/drm-vm-bind-async.html)可对照映射更新与命令完成的区分；这里的 64 KiB PTE、MMIO serial、同根同代范围失效和两 worker 计数都是本项目私有受检机制。下一章将处理多个映射更新的提交边界；本章只提交一条完整预留的 MAP/UNMAP 并核对相应失效，不把它称作多操作事务。

## 留给后续批量更新的问题

U15 一次只更新一条完整 reservation，MMIO serial 确认该次失效被设备接收；旧页仍可见时，设备须继续按对应代际和 PTE 权限执行。若连续两段更新中第二段失败，第一段的成功不会自动回滚。[U16](16-vm-bind-transactions.md) 因而先预检一批 MAP/UNMAP/PROTECT，再用影子页表提供单一发布点和失败时旧根不变的结果。
