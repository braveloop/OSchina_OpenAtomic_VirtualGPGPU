# U31：Managed 统一虚拟地址与初始所有权

[U30](30-stream-ordered-free.md) 已给 Pool 块定义 Stream 有序释放；U31 转向单个 Managed allocation 的 CPU/GPU 地址与所有权。一次分配同时建立 CPU Sv39 地址记录和 GPU Context 地址记录，两侧使用同一数值虚拟地址，但分别由自己的页表解释。每块按 64 KiB 管理，初始数据在 guest RAM，CPU 的 16 个 4 KiB PTE 有效而 GPU Managed leaf 无效。

本章先完成地址空间与初始所有权：数据创建后驻留在 guest RAM，CPU PTE 有效；GPU 页表中的同一地址保存 Managed 标记，但 leaf 处于无效状态。U32–U35 将继续加入 CPU fault、GPU fault、Warp 恢复和双向迁移。

运行本章程序：

```bash
make -C examples/tutorial run UNIT=31 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=31 PROFILE=development DEVICES=6
```

## Managed地址空间

普通 BO 的 CPU 地址、GPUVA 和显存物理位置分别管理。应用需要显式调用 H2D 或 D2H，把数据复制到当前执行方能够访问的位置。Managed allocation 增加一层由驱动维护的所有权状态，使 CPU 和 GPU 可以使用同一个数值 VA，并由缺页路径决定数据当前驻留在 RAM 还是 VRAM。

U31 建立以下关系：

```text
同一数值 VA
├── CPU Sv39 PTE ──→ guest RAM 64 KiB
└── GPU context PTE ──→ Managed-invalid 标记 ──→ device VRAM 64 KiB
```

初始状态为：

| 项目 | 初始值 |
|---|---|
| 管理粒度 | 64 KiB |
| 所属设备 | 创建 Context 对应的单个 GPGPU |
| 数据驻留位置 | guest RAM |
| CPU Sv39 leaf | 有效，`U/R/W` |
| GPU leaf | 无效，带 `MANAGED` 标记 |
| ownership | `TU_MANAGED_CPU_RESIDENT` |

同一数值 VA 指 CPU 指令和 GPU 指令使用相同的地址数值。CPU Sv39 页表和 GPU context 页表仍是两套独立结构，各自保存物理位置、权限和有效位。所有权状态决定当前发布哪一侧的有效映射。

Linux HMM 将 CPU 页表镜像、设备私有内存和迁移策略交给设备驱动协作管理；CUDA Unified Memory 也以 fault-and-migrate 方式处理软件一致性平台。本项目采用相同的核心约束：先撤销原所有者映射，再搬运数据，最后发布目标所有者映射。

- Linux HMM：<https://docs.kernel.org/mm/hmm.html>
- Linux Page Migration：<https://docs.kernel.org/mm/page_migration.html>
- CUDA Unified Memory：<https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/unified-memory.html>

## 新增模块与接口

U31 新增两个内核文件：

| 文件 | 职责 |
|---|---|
| `kernel/managed.h` | 定义分配粒度、地址区间、驻留状态和查询结果 |
| `kernel/managed.c` | 创建、查询、释放 Managed allocation |

GPU 页表模块增加三项内部操作：

| 接口 | 作用 |
|---|---|
| `tu_gpu_vm_managed_set_gpu` | 在有效 GPU leaf 与 Managed-invalid leaf 间切换 |
| `tu_gpu_vm_managed_state` | 读取并核对整段 GPU PTE 状态 |
| `tu_gpu_vm_managed_unmap` | 清空 Managed PTE 并释放 VM 映射引用 |

Managed 对象的公共定义如下：

> **示意片段**：说明 managed 对象的驻留状态、owner 和失败标记如何暴露给后续迁移。

```c
#define TU_MANAGED_BLOCK_BYTES 65536ULL
#define TU_MANAGED_VA_START    0xc0000000ULL
#define TU_MANAGED_VA_END      0xd0000000ULL
#define TU_MANAGED_CAPACITY    8U

typedef enum TuManagedResidency {
    TU_MANAGED_CPU_RESIDENT = 1,
    TU_MANAGED_GPU_RESIDENT = 2,
    TU_MANAGED_POISONED = 3,
} TuManagedResidency;

typedef struct TuManagedInfo {
    u64 handle;
    u64 address;
    u64 bytes;
    u64 ram_physical;
    u64 vram_physical;
    u32 device;
    u32 residency;
} TuManagedInfo;
```

`address` 是 CPU 与 GPU 共用的数值 VA；`ram_physical` 和 `vram_physical` 分别记录两侧 backing。`residency` 是当前访问权的唯一来源，后续缺页处理根据它选择迁移方向。

## 64KiB块页表映射

RVOS 基础页大小为 4 KiB，一个 64 KiB Managed 块需要连续 16 个 CPU leaf，均由所属 `TuTask` 页账本记录。U31 为 `TuTask` 增加高阶页分配接口：

> **示意片段**：说明 managed 分配从 Task 配额中取得 CPU/GPU 共享页块。

```c
int tu_task_allocate_block(TuTask *task, u32 order,
                           TuTaskPageKind kind, DmaBuffer **buffer)
{
    DmaBuffer *allocation;

    if (!task || !buffer || order > 4U ||
        task->page_count >= TU_TASK_PAGE_LIMIT)
        return -1;
    allocation = &task->pages[task->page_count];
    if (dma_alloc_pages(order, allocation) != 0)
        return -1;
    task->page_kind[task->page_count++] = (u8)kind;
    *buffer = allocation;
    return 0;
}
```

`order=4` 表示分配 `2^4` 个 4 KiB 页，即 64 KiB。返回的 `DmaBuffer` 同时给出 CPU 可访问地址、物理地址、大小和 order。allocation 被记入 Task 的 page ledger，Task 退出时由统一释放路径回收。

分配完成后，Managed 模块逐页安装 Sv39 leaf：

> **示意片段**：说明 managed 块分配后逐页建立 Task CPU 页表映射。

```c
memset(ram->cpu_addr, 0, TU_MANAGED_BLOCK_BYTES);
for (u32 page = 0; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
    if (tu_task_map_page(owner,
                         selected + (u64)page * PAGE_SIZE,
                         ram->phys_addr + (u64)page * PAGE_SIZE,
                         PTE_U | PTE_R | PTE_W) != 0)
        goto unmap_cpu;
}
sfence_vma();
```

16 个 leaf 的虚拟地址和物理地址都连续递增。全部写入后执行 `sfence.vma`，使当前 hart 后续访问使用新 Sv39 映射。

## Managed无效PTE

普通 GPU leaf 由物理地址、`VALID`、`LEAF` 和访问权限组成；`Managed-invalid` PTE 则保留 Managed 身份而不授予 GPU 访问。U31 在共享设备 ABI 中增加：

> **示意片段**：标明 PTE 的 managed 标志供 CPU/GPU 双页表状态判断。

```c
#define TU_VM_PTE_MANAGED (1ULL << 63)
#define TU_VM_REASON_MANAGED 5U
```

CPU 持有所有权时，GPU leaf 写成：

```c
static u64 tu_vm_managed_leaf(u64 physical)
{
    return physical | TU_VM_PTE_LEAF | TU_VM_PTE_MANAGED;
}
```

该 entry 保留 VRAM backing 地址和 Managed 类型，同时不设置 `TU_VM_PTE_VALID`。GPU 页表遍历器遇到这种 leaf 时产生 `TU_VM_REASON_MANAGED`。U33 会使用该原因进入迁移路径；权限错误仍使用原有 fault reason。

PTE 状态切换按完整 64 KiB 范围进行：

> **示意片段**：示意所有权变化时重写 managed PTE 并更新映射代际。

```c
static int tu_vm_managed_rewrite(TuVmSpace *space,
                                 TuVmMapping *mapping,
                                 bool gpu_owned)
{
    u64 end = mapping->address + mapping->bytes;

    for (u64 va = mapping->address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 next = ((va >> 24) + 1U) << 24;
        int status = tu_vm_dma_page(space, table, true, true);

        if (status != TU_UAPI_OK)
            return status;
        if (next > end)
            next = end;
        for (u64 page = va; page < next;
             page += TU_VM_PAGE_BYTES) {
            u32 l2 = ((u32)page >> TU_VM_PAGE_SHIFT) & 0xffU;
            u8 *at = (u8 *)space->bounce.cpu_addr +
                     l2 * sizeof(u64);
            u64 physical = mapping->physical +
                           page - mapping->address;
            u64 valid = tu_vm_leaf(physical,
                                   mapping->permissions);
            u64 managed = tu_vm_managed_leaf(physical);
            u64 observed = tu_vm_load_le64(at);
            u64 wanted = gpu_owned ? valid : managed;
            u64 prior = gpu_owned ? managed : valid;

            if (observed != prior && observed != wanted)
                return TU_UAPI_EXECUTION;
            tu_vm_store_le64(at, wanted);
        }
        status = tu_vm_dma_page(space, table, false, true);
        if (status != TU_UAPI_OK)
            return status;
        va = next;
    }
    return TU_UAPI_OK;
}
```

函数先把设备页表页 DMA 到 bounce page，逐 leaf 验证旧值，再把更新后的页表页 DMA 回设备。`prior` 与 `wanted` 检查保证状态只能沿当前转换前进，也允许同一目标状态的幂等重试。

完成 PTE 写回后，`tu_gpu_vm_managed_set_gpu` 重新发布 context 页表并执行 GPU range invalidate。设备随后从更新后的 PTE 重新取址。

## Allocation 创建顺序

`tu_managed_alloc` 按以下顺序创建对象：

```text
校验 Task 与 Context
→ 在 0xc0000000–0xd0000000 预留 64 KiB GPUVA
→ 创建 64 KiB VRAM BO
→ 将 BO 映射为有效 GPU leaf
→ 分配连续 64 KiB guest RAM
→ 在同一数值 VA 安装 16 个 CPU Sv39 leaf
→ 将 GPU leaf 改为 Managed-invalid
→ 发布 CPU_RESIDENT 对象 handle
```

核心实现如下：

> **示意片段**：说明 managed allocation 同时建立 owner、VA 和物理页关联。

```c
int tu_managed_alloc(TuTask *owner, u64 context_handle, u64 bytes,
                     u64 *handle, u64 *address)
{
    TuManagedObject *object = NULL;
    TuContext *context;
    DmaBuffer *ram = NULL;
    u64 selected = 0, bo = 0, vram = 0;
    u32 mapped_pages = 0, device, generation;
    bool gpu_valid, managed_invalid;
    int status;

    if (!owner || !handle || !address || !bytes ||
        bytes > TU_MANAGED_BLOCK_BYTES ||
        !owner->user_table.root_ppn.value)
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    device = tu_context_device(context);
    tu_context_put(context);

    for (u32 index = 0; index < TU_MANAGED_CAPACITY; ++index)
        if (!tu_managed_objects[index].active &&
            tu_managed_objects[index].generation != ~0U) {
            object = &tu_managed_objects[index];
            break;
        }
    if (!object)
        return TU_UAPI_NO_MEMORY;

    status = tu_managed_reserve_va(owner, context_handle, &selected);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_create(owner, context_handle,
                          TU_MANAGED_BLOCK_BYTES, &bo);
    if (status != TU_UAPI_OK)
        goto release_va;
    status = tu_gpu_vm_map(owner, context_handle, selected, bo, 0,
                           TU_MANAGED_BLOCK_BYTES,
                           TU_VM_ACCESS_R | TU_VM_ACCESS_W);
    if (status != TU_UAPI_OK)
        goto destroy_bo;
    if (tu_task_allocate_block(owner, 4U, TU_PAGE_USER, &ram) != 0) {
        status = TU_UAPI_NO_MEMORY;
        goto unmap_gpu;
    }

```

分配失败返回 `TU_UAPI_NO_MEMORY` 时，尚未发布的 Managed 对象要归还已取得的 guest RAM、BO 与 VA 引用。成功对象的 CPU/GPU 地址数字一致，但 16 个 Sv39 PTE 与一个 GPU 64 KiB leaf 分属不同页表；只有 CPU 页在初态有效。

> **示意片段**：说明新 managed 页清零后才向 CPU 端发布初始内容。

```c
    memset(ram->cpu_addr, 0, TU_MANAGED_BLOCK_BYTES);
    for (u32 page = 0;
         page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
        if (tu_task_map_page(owner,
                selected + (u64)page * PAGE_SIZE,
                ram->phys_addr + (u64)page * PAGE_SIZE,
                PTE_U | PTE_R | PTE_W) != 0) {
            status = TU_UAPI_NO_MEMORY;
            goto unmap_cpu;
        }
        ++mapped_pages;
    }
    sfence_vma();
    status = tu_gpu_vm_managed_set_gpu(owner, context_handle,
                                       selected,
                                       TU_MANAGED_BLOCK_BYTES, false);
    if (status != TU_UAPI_OK)
        goto unmap_cpu;
    status = tu_gpu_vm_managed_state(owner, context_handle, selected,
                                     TU_MANAGED_BLOCK_BYTES,
                                     &gpu_valid, &managed_invalid,
                                     &vram);
    if (status != TU_UAPI_OK || gpu_valid || !managed_invalid) {
        if (status == TU_UAPI_OK)
            status = TU_UAPI_EXECUTION;
        goto unmap_managed;
    }

    generation = object->generation + 1U;
    *object = (TuManagedObject){owner, ram, context_handle, bo,
                                selected, TU_MANAGED_BLOCK_BYTES,
                                vram, device, generation,
                                TU_MANAGED_CPU_RESIDENT, true};
    *handle = tu_managed_handle(object);
    *address = selected;
    return TU_UAPI_OK;

unmap_managed:
    (void)tu_gpu_vm_managed_unmap(owner, context_handle, selected,
                                  TU_MANAGED_BLOCK_BYTES);
    PageTable_unmap_range(&owner->user_table, selected,
                          (u64)mapped_pages * PAGE_SIZE);
    goto destroy_bo;
unmap_cpu:
    if (mapped_pages)
        PageTable_unmap_range(&owner->user_table, selected,
                              (u64)mapped_pages * PAGE_SIZE);
unmap_gpu:
    (void)tu_gpu_vm_unmap(owner, context_handle, selected,
                          TU_MANAGED_BLOCK_BYTES);
destroy_bo:
    (void)tu_bo_destroy(owner, context_handle, bo);
release_va:
    (void)tu_gpuva_release(owner, context_handle, selected,
                           TU_MANAGED_BLOCK_BYTES);
    return status;
}
```

每一步成功后才进入下一步；失败标签按相反顺序释放已经建立的资源。handle 编码对象槽位和 generation，释放后的旧 handle 会稳定返回 `TU_UAPI_STALE`。

## 释放顺序

CPU resident 对象按以下顺序释放：

```text
清空 GPU Managed PTE
→ 释放 GPUVM mapping 引用
→ 释放 GPUVA reservation
→ 销毁 VRAM BO
→ 清空 CPU Sv39 leaf 并 sfence.vma
→ 使 Managed handle 失效
```

核心入口是：

```c
int tu_managed_free(TuTask *owner, u64 handle)
{
    TuManagedObject *object = tu_managed_owned(owner, handle);
    int status;

    if (!object)
        return TU_UAPI_STALE;
    if (object->residency != TU_MANAGED_CPU_RESIDENT)
        return TU_UAPI_BUSY;
    status = tu_gpu_vm_managed_unmap(owner, object->context_handle,
                                     object->address, object->bytes);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_gpuva_release(owner, object->context_handle,
                              object->address, object->bytes);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_destroy(owner, object->context_handle,
                           object->bo_handle);
    if (status != TU_UAPI_OK)
        return status;
    tu_managed_unmap_cpu(object);
    object->active = false;
    object->owner = NULL;
    object->ram = NULL;
    return TU_UAPI_OK;
}
```

Task 退出路径先调用 `tu_managed_drop_owner`，再清理通用 GPUVM、GPUVA、BO 和 Context。这样 Managed 模块可以按自身状态机拆除两侧映射。

## 固定程序核验

`tests/units/u31.c` 在每张已枚举设备上分别执行一次完整生命周期：

1. 创建带 Sv39 root 的 Task 和目标设备 Context；
2. 拒绝零字节和大于 64 KiB 的分配；
3. 以 4097 字节请求创建一个 64 KiB Managed 块；
4. 核对 VA 位于 Managed 窗口且按 64 KiB 对齐；
5. 核对 CPU 的 16 个 PTE 连续、可读写并指向 RAM；
6. 核对 GPU leaf 无效且全部带 Managed 标记；
7. 核对另一 Task 无法查询该 handle；
8. 写入 RAM 块首尾，确认完整范围可访问；
9. 释放对象并核对旧 handle 与 CPU PTE 均失效；
10. 销毁 Context 并释放 Task 页面。

关键状态检查如下：

> **示意片段**：说明固定程序检查 64 KiB 块连续性、初始内容和映射结果。

```c
status = PageTable_user_range(&owner.user_table, address,
                              TU_MANAGED_BLOCK_BYTES,
                              PTE_R | PTE_W, &cpu_physical,
                              &contiguous);
if (status != 0 || !contiguous ||
    cpu_physical != info.ram_physical)
    return fail("cpu-map", card, status);

status = tu_gpu_vm_managed_state(&owner, context, address,
                                 TU_MANAGED_BLOCK_BYTES,
                                 &gpu_valid, &managed_invalid,
                                 &gpu_physical);
if (status != TU_UAPI_OK || gpu_valid || !managed_invalid ||
    gpu_physical != info.vram_physical)
    return fail("gpu-marker", card, status);
```

六卡配置会依次覆盖 device 0–5。每个对象都保存自己的 device、Context、RAM backing、VRAM backing 和 generation，卡间不共享页表或对象槽状态。

## 验收与下一章

运行单卡和六卡配置：

```bash
make -C examples/tutorial run UNIT=31 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=31 PROFILE=reference DEVICES=6
```

成功时最后一个客体标记为：

```text
TU UNIT PASS unit=31
```

外层分别输出：

```text
TU RUN PASS unit=31 profile=reference devices=1 markers=32 serial=...
TU RUN PASS unit=31 profile=reference devices=6 markers=32 serial=...
```

下一章将在 CPU 访问一个 GPU-resident Managed 块时接管 Sv39 page fault，等待对应 Context 静止，把数据从 VRAM 迁回 RAM，然后恢复 CPU PTE 并重试原指令。

继续阅读：U32《Managed CPU 缺页》。

## 同址与所有权边界

U31 的 64 KiB 对象有三类独立身份：Task/Context 句柄、CPU Sv39 地址和 GPUVA reservation。创建路径把它们关联，但不会把 RAM 直接当成可由 GPU walker 访问的物理地址。`TuManagedObject` 的代际阻止旧 handle 指到复用槽；PageTable 的映射函数在部分失败时撤销已写入的 CPU PTE 并执行 `sfence.vma`。下列代码是当前 reference 的直接摘录，供 development 按职责实现。

### 对象身份与页表辅助操作

当前 `reference/kernel/managed.c` 把对象身份、CPU PTE 与 DMA helper 接在同一迁移账本上；撤销 CPU 映射后仍保留 Managed 对象供 64 KiB 块继续迁移。

```c
static u64 tu_managed_handle(const TuManagedObject *object)
{
    u32 slot = (u32)(object - tu_managed_objects) + 1U;

    return ((u64)object->generation << 32) |
           TU_MANAGED_HANDLE_TAG | slot;
}

static TuManagedObject *tu_managed_owned(TuTask *owner, u64 handle)
{
    u32 lower = (u32)handle;
    u32 slot = lower & 0xffffU;
    u32 generation = (u32)(handle >> 32);
    TuManagedObject *object;

    if (!owner || (lower & 0xffff0000U) != TU_MANAGED_HANDLE_TAG ||
        !slot || slot > TU_MANAGED_CAPACITY || !generation)
        return NULL;
    object = &tu_managed_objects[slot - 1U];
    if (!object->active || object->owner != owner ||
        object->generation != generation)
        return NULL;
    return object;
}

static int tu_managed_reserve_va(TuTask *owner, u64 context_handle,
                                 u64 *address)
{
    for (u64 candidate = TU_MANAGED_VA_START;
         candidate < TU_MANAGED_VA_END;
         candidate += TU_MANAGED_BLOCK_BYTES) {
        u64 selected = candidate;
        int status = tu_gpuva_reserve(owner, context_handle, candidate,
                                      TU_MANAGED_BLOCK_BYTES, &selected);

        if (status == TU_UAPI_OK) {
            *address = selected;
            return TU_UAPI_OK;
        }
        if (status != TU_UAPI_INVALID)
            return status;
    }
    return TU_UAPI_NO_MEMORY;
}

```

`tu_managed_unmap_cpu` 撤销 CPU PTE 时保留对象账本与 GPU Managed 标记，后续才能按同一 64 KiB 块迁移。若前面的分配或映射返回 `TU_UAPI_NO_MEMORY`，旧 CPU 可见状态不得被改成半迁移状态；错误沿原 UAPI 调用返回。

> **示意片段**：说明 managed 对象以 owner、CPU PTE 和 DMA 完成状态维持迁移边界。

```c
static void tu_managed_unmap_cpu(TuManagedObject *object)
{
    if (object->owner && object->owner->user_table.root_ppn.value)
        PageTable_unmap_range(&object->owner->user_table, object->address,
                              object->bytes);
}

static int tu_managed_map_cpu(TuManagedObject *object)
{
    u32 mapped = 0;

    if (!object || !object->owner || !object->ram)
        return TU_UAPI_INVALID;
    for (u32 page = 0; page < object->bytes / PAGE_SIZE; ++page) {
        if (tu_task_map_page(object->owner,
                             object->address + (u64)page * PAGE_SIZE,
                             object->ram->phys_addr + (u64)page * PAGE_SIZE,
                             PTE_U | PTE_R | PTE_W) != 0) {
            if (mapped)
                PageTable_unmap_range(&object->owner->user_table,
                                      object->address,
                                      (u64)mapped * PAGE_SIZE);
            sfence_vma();
            return TU_UAPI_NO_MEMORY;
        }
        ++mapped;
    }
    sfence_vma();
    return TU_UAPI_OK;
}

static int tu_managed_dma(TuManagedObject *object, bool from_vram)
{
    for (u64 offset = 0; offset < object->bytes;
         offset += TU_DMA_PAGE_BYTES) {
        TuBoTransfer transfer = {0};
        int status = tu_bo_transfer_begin(object->owner,
                                          object->context_handle,
                                          object->bo_handle, offset,
                                          object->ram->phys_addr + offset,
                                          TU_DMA_PAGE_BYTES, from_vram,
                                          &transfer);

```

`TU_DMA_PAGE_BYTES` 是当前片段的收束点，后续 `TU_UAPI_OK` 仍共享本次调用的对象。对象账本同时记录 backing 与 Context 身份，退出时按原 owner 回收。返回码仍由原调用链向上层传播。

> **示意片段**：说明 managed 对象以 owner、CPU PTE 和 DMA 完成状态维持迁移边界。

```c
        if (status != TU_UAPI_OK)
            return status;
        status = tu_bo_transfer_wait(&transfer);
        if (transfer.quiet)
            tu_bo_transfer_end(&transfer);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}

static TuManagedObject *tu_managed_for_address(TuTask *owner, u64 address)
{
    if (!owner || address >= MAXVA)
        return NULL;
    for (u32 index = 0; index < TU_MANAGED_CAPACITY; ++index) {
        TuManagedObject *object = &tu_managed_objects[index];

        if (object->active && object->owner == owner &&
            address >= object->address &&
            address - object->address < object->bytes)
            return object;
    }
    return NULL;
}
```

`tu_managed_map_cpu` 的循环粒度是 CPU 4 KiB，`tu_managed_dma` 的分段也是 4 KiB；Managed ownership 和 GPU 页表的粒度却是 64 KiB。二者不能混为一谈。此阶段只建立初始 RAM 所有权，后续迁移仍必须在撤销对侧映射后才能搬运。

### 上下文映射身份

当前 `reference/kernel/gpu_vm.c` 用 Context 映射身份和 `TU_VM_PTE_MANAGED` 标记区分受管无效 leaf 与普通未映射地址，重写仍要匹配整段 64 KiB。

```c
static int tu_vm_managed_mapping(TuTask *owner, u64 context_handle,
                                 u64 address, u64 bytes,
                                 TuContext **out_context,
                                 TuVmMapping **out_mapping)
{
    TuContext *context;
    int status;

    if (!owner || !out_context || !out_mapping ||
        !tu_vm_valid_range(address, bytes))
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 index = 0; index < TU_GPUVA_CAPACITY; ++index) {
        TuVmMapping *mapping = &tu_vm_mappings[index];

        if (!mapping->active || mapping->context != context ||
            !((mapping->address == address && mapping->bytes == bytes)
#if TU_UNIT >= 34
              || (bytes == TU_VM_PAGE_BYTES &&
                  !(address & (TU_VM_PAGE_BYTES - 1U)) &&
                  mapping->bytes >= TU_VM_PAGE_BYTES &&
                  address >= mapping->address &&
                  address - mapping->address <=
                      mapping->bytes - TU_VM_PAGE_BYTES)
#endif
              ))
            continue;
        if (mapping->owner_slot != owner->slot ||
            mapping->owner_generation != owner->generation ||
            mapping->module_private || mapping->pool) {
            tu_context_put(context);
            return TU_UAPI_STALE;
        }
        *out_context = context;
        *out_mapping = mapping;
        return TU_UAPI_OK;
    }
    tu_context_put(context);
    return TU_UAPI_INVALID;
}

static u64 tu_vm_managed_leaf(u64 physical)
{
    return physical | TU_VM_PTE_LEAF | TU_VM_PTE_MANAGED;
}

```

`TU_VM_PTE_MANAGED` 标记让 walker 区分受管但当前无效的 leaf 与普通未映射地址。`tu_vm_managed_rewrite` 更新时仍按 Context、VA、权限与代际定位完整 64 KiB leaf；状态查询必须检查整段，不能只读首个 CPU 页。

```c
static int tu_vm_managed_rewrite(TuVmSpace *space, TuVmMapping *mapping,
                                 bool gpu_owned)
{
    u64 end = mapping->address + mapping->bytes;

    for (u64 va = mapping->address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 next = ((va >> 24) + 1U) << 24;
        int status = tu_vm_dma_page(space, table, true, true);

        if (status != TU_UAPI_OK)
            return status;
        if (next > end)
            next = end;
        for (u64 page = va; page < next; page += TU_VM_PAGE_BYTES) {
            u32 l2 = ((u32)page >> TU_VM_PAGE_SHIFT) & 0xffU;
            u8 *at = (u8 *)space->bounce.cpu_addr + l2 * sizeof(u64);
            u64 physical = mapping->physical + page - mapping->address;
            u64 valid = tu_vm_leaf(physical, mapping->permissions);
            u64 managed = tu_vm_managed_leaf(physical);
            u64 observed = tu_vm_load_le64(at);
            u64 wanted = gpu_owned ? valid : managed;
            u64 prior = gpu_owned ? managed : valid;

            if (observed != prior && observed != wanted)
```

仅有数值 VA 命中不够：mapping 必须属于同一个 Context、Task 槽和 Task 代际，且不是 Module 或 Pool 私有映射。调用者拿到的 Context 引用在所有返回路径都要归还。U34 新增的页级命中只用于已存在的 fault token 对应 GPU leaf，不扩大普通 VM_BIND 的授权范围。

### GPU 叶项事务与反向查询

当前 `reference/kernel/gpu_vm.c` 的 GPU leaf 事务与反向查询按同一 Context、VA 和权限逐项核对；CPU 同数值地址并不共用这套页表 leaf。

```c
int tu_gpu_vm_managed_set_gpu(TuTask *owner, u64 context_handle,
                              u64 address, u64 bytes, bool gpu_owned)
{
    TuContext *context;
    TuVmMapping *mapping;
    TuVmSpace *space;
    int status = tu_vm_managed_mapping(owner, context_handle, address,
                                       bytes, &context, &mapping);

    if (status != TU_UAPI_OK)
        return status;
    space = &tu_vm_spaces[tu_context_slot(context)];
    if (!space->allocated || !space->enabled || space->context != context ||
        space->unsafe || space->poisoned ||
        tu_gpu_vm_external_busy(context) ||
        tu_stream_device_busy(space->device)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    status = tu_vm_quiet(space);
    if (status == TU_UAPI_OK)
        status = tu_vm_disable(space);
    if (status == TU_UAPI_OK)
        status = tu_vm_managed_rewrite(space, mapping, gpu_owned);
    if (status == TU_UAPI_OK)
        status = tu_vm_publish(space, address, bytes);
    if (status != TU_UAPI_OK) {
        space->poisoned = true;
        if (space->enabled && tu_vm_disable(space) != TU_UAPI_OK)
            space->unsafe = true;
        status = TU_UAPI_EXECUTION;
    }
    tu_context_put(context);
    return status;
}

int tu_gpu_vm_managed_unmap(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes)
{
    TuContext *context;
    TuVmMapping *mapping;
    TuVmSpace *space;
    int status = tu_vm_managed_mapping(owner, context_handle, address,
                                       bytes, &context, &mapping);

```

前一块处理到 `tu_vm_managed_mapping`，后一块由 `TU_UAPI_OK` 推进下一步。CPU 与 GPU 使用同一数值 VA，但页表 leaf 仍分属两套地址空间。只有满足后续条件才能发布完成状态。

> **示意片段**：说明 GPU leaf 更新后反向查询 VA 与 managed 对象身份。

```c
    if (status != TU_UAPI_OK)
        return status;
    space = &tu_vm_spaces[tu_context_slot(context)];
    if (!space->allocated || !space->enabled || space->context != context ||
        space->unsafe || space->poisoned ||
        tu_gpu_vm_external_busy(context) ||
        tu_stream_device_busy(space->device)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    status = tu_vm_quiet(space);
    if (status == TU_UAPI_OK)
        status = tu_vm_disable(space);
    if (status == TU_UAPI_OK) {
        u64 end = mapping->address + mapping->bytes;

        for (u64 va = mapping->address; va < end;) {
            u32 l1 = (u32)(va >> 24);
            u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
            u64 next = ((va >> 24) + 1U) << 24;

            status = tu_vm_dma_page(space, table, true, true);
            if (status != TU_UAPI_OK)
                break;
            if (next > end)
                next = end;
            for (u64 page = va; page < next;
                 page += TU_VM_PAGE_BYTES) {
                u32 l2 = ((u32)page >> TU_VM_PAGE_SHIFT) & 0xffU;
                u8 *at = (u8 *)space->bounce.cpu_addr +
                         l2 * sizeof(u64);
                u64 backing = mapping->physical + page - mapping->address;
                u64 observed = tu_vm_load_le64(at);

```

`tu_vm_managed_leaf` 先读取 PTE 位型和当前 Context，再决定是否允许改写 Managed 标记与权限。初始对象在 guest RAM，GPU leaf 保留标记但不授予访问；若结构不完整，已取得的页表/BO 引用按对象寿命回收。

```c
                if (observed != tu_vm_managed_leaf(backing) &&
                    observed != tu_vm_leaf(backing,
                                            mapping->permissions)) {
                    status = TU_UAPI_EXECUTION;
                    break;
                }
                tu_vm_store_le64(at, 0);
            }
            if (status != TU_UAPI_OK)
                break;
            status = tu_vm_dma_page(space, table, false, true);
            if (status != TU_UAPI_OK)
                break;
            va = next;
        }
    }
    if (status == TU_UAPI_OK)
        status = tu_vm_publish(space, address, bytes);
    if (status != TU_UAPI_OK) {
        space->poisoned = true;
        if (space->enabled && tu_vm_disable(space) != TU_UAPI_OK)
            space->unsafe = true;
        status = TU_UAPI_EXECUTION;
    } else {
        tu_vm_release_mapping(mapping);
    }
    tu_context_put(context);
    return status;
}

int tu_gpu_vm_managed_state(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes, bool *gpu_valid,
                            bool *managed_invalid, u64 *physical)
{
    TuContext *context;
    TuVmMapping *mapping;
    TuVmSpace *space;
    bool all_valid = true;
    bool all_managed = true;
    int status;

```

`tu_gpu_vm_managed_state` 汇总整段 leaf 的状态，再向 UAPI 返回该块 residency；任何一页状态不一致时拒绝成功结果。对象账本同时保存 Task owner、Context、BO backing 和 VA；外来 owner 查询返回错误，退出时按原 owner 逆序清理。

```c
    if (!gpu_valid || !managed_invalid || !physical)
        return TU_UAPI_INVALID;
    status = tu_vm_managed_mapping(owner, context_handle, address, bytes,
                                   &context, &mapping);
    if (status != TU_UAPI_OK)
        return status;
    space = &tu_vm_spaces[tu_context_slot(context)];
    if (!space->allocated || space->context != context || space->unsafe ||
        tu_vm_quiet(space) != TU_UAPI_OK) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    for (u64 va = address; va < address + bytes;) {
        u32 l1 = (u32)(va >> 24);
        u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 next = ((va >> 24) + 1U) << 24;

        status = tu_vm_dma_page(space, table, true, true);
        if (status != TU_UAPI_OK)
            break;
        if (next > address + bytes)
            next = address + bytes;
        for (u64 page = va; page < next; page += TU_VM_PAGE_BYTES) {
            u32 l2 = ((u32)page >> TU_VM_PAGE_SHIFT) & 0xffU;
            const u8 *at = (const u8 *)space->bounce.cpu_addr +
                           l2 * sizeof(u64);
            u64 backing = mapping->physical + page - address;
            u64 entry = tu_vm_load_le64(at);

            all_valid &= entry == tu_vm_leaf(backing,
                                              mapping->permissions);
            all_managed &= entry == tu_vm_managed_leaf(backing);
        }
        va = next;
    }
    *gpu_valid = all_valid;
    *managed_invalid = all_managed;
    *physical = mapping->physical;
    tu_context_put(context);
    return status;
}
#endif
```

普通 VM 配置仍要求全局安静：先等待已接纳工作，停用该 Context，重写 64 KiB leaf，再发布 range invalidate。这是 U31 初始化时安全的配置路径，不可在 U34 WAITING Warp 上直接调用，否则会等自己所阻塞的全局前缀。查询逐页区分全部 valid 与全部 Managed-invalid，混合或损坏状态不能被简化成“看第一项即可”。

### 设备故障判因

当前 `reference/device/tu_vm.c` 在设备判因时由 PTE 权限决定 GPUVA 是否可访问；Managed 标记不能替代有效位或读写权限。

```c
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
    l2_base = l1 & TU_VM_L1_OFFSET_MASK;
    l2_at = l2_base + (((uint64_t)va >> TU_VM_PAGE_SHIFT) &
                        (TU_VM_TABLE_ENTRIES - 1U)) * sizeof(uint64_t);
    if ((l2_base & (TU_VM_TABLE_ALIGN - 1U)) ||
        !tu_vm_region(l2_base, TU_VM_TABLE_ALIGN, run->vram_size) ||
        !tu_vm_region(l2_at, sizeof(uint64_t), run->vram_size)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
#if TU_STAGE >= 17
    if (!tu_memory_load64(run->memory, l2_at, &l2)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
#else
    l2 = ldq_le_p(run->vram + l2_at);
#endif
    if (!(l2 & TU_VM_PTE_VALID)) {
#if TU_STAGE >= 18
        *reason = (l2 & TU_VM_PTE_MANAGED) ? TU_VM_REASON_MANAGED :
                                                  TU_VM_REASON_MISSING;
#else
        *reason = TU_VM_REASON_MISSING;
#endif
        return false;
    }
    if (!(l2 & TU_VM_PTE_LEAF) ||
        (l2 & ~(TU_VM_L2_OFFSET_MASK | TU_VM_PTE_VALID |
                TU_VM_PTE_PERMISSIONS | TU_VM_PTE_LEAF))) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
    page = l2 & TU_VM_L2_OFFSET_MASK;
    if (!tu_vm_region(page, TU_VM_PAGE_SIZE, run->vram_size)) {
        *reason = TU_VM_REASON_RANGE;
        return false;
    }
    *physical_page = page;
    *permissions = l2 & TU_VM_PTE_PERMISSIONS;
    return true;
}

```

`tu_vm_translate` 根据 PTE 权限解释 GPUVA，Managed 标记本身不等于可访问位。状态查询逐叶核对同一对象的 64 KiB 范围，遇到缺页或权限不一致就拒绝成功结果；CPU 侧仍由 Sv39 PTE 独立决定访问。

```c
bool tu_vm_translate(const TuVmRun *run, uint64_t va, uint32_t bytes,
                     uint32_t access, bool observe, uint64_t *out_physical)
{
    const TuVmSnapshot *snapshot;
    uint32_t vpn, permissions, required, reason = TU_VM_REASON_RANGE;
    uint64_t page, physical;
    TuVmTlbEntry *entry = NULL;
    bool hit = false;

    if (!run || !run->snapshot || !run->vram || !out_physical)
        return false;
    snapshot = run->snapshot;
    if (!bytes || !access ||
        (access & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W | TU_VM_ACCESS_X))) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           TU_VM_REASON_RANGE,
                           observe && snapshot->translated);
        return false;
    }
    if (!snapshot->translated) {
        if (!tu_vm_region(va, bytes, run->vram_size)) {
            return false;
        }
        *out_physical = va;
        return true;
    }
    if (va < TU_VM_PAGE_SIZE || va > UINT32_MAX ||
        bytes > TU_VM_PAGE_SIZE -
                                (va & (TU_VM_PAGE_SIZE - 1U))) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           TU_VM_REASON_RANGE, observe);
```

无效且带 `MANAGED` 的 leaf 代表可以进入后续缺页协议；有效但缺 R/W/X 是权限错误；破损 L1/L2 或越界是其他致命错误。U31 只验证初始 Managed-invalid，而不把任意无效页都视作自动迁移对象。

### 固定验证程序

`tests/units/u31.c` 的固定测试先用 `tu_task_allocate_page` 建 CPU 叶项，再验证 16 页归入一个 64 KiB Managed block 后的独立 GPU 映射。

```c
#include "context.h"
#include "managed.h"
#include "task.h"
#include "tu_contract.h"

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U31 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card=");
    tu_print_dec(card);
    tu_puts(" status=");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int run_card(u32 card)
{
    TuTask owner = {0};
    TuTask foreign = {0};
    TuManagedInfo info = {0};
    u64 root = 0;
    u64 context = 0;
    u64 handle = 0;
    u64 address = 0;
    u64 cpu_physical = 0;
    u64 gpu_physical = 0;
    bool contiguous = false;
    bool gpu_valid = true;
    bool managed_invalid = false;
    int status;

```

`tu_task_allocate_page` 只为当前 Task 建立 CPU 物理页与 PTE，随后 Managed 对象把 16 页归到同一 64 KiB block。GPU 的同数值 VA 仍是另一套页表 leaf，不共享 CPU PTE；分配失败要回收本次新建页和对象引用。

```c
    owner.slot = 0U;
    owner.generation = 0x3100U + card;
    foreign.slot = 1U;
    foreign.generation = 0x31f0U + card;
    if (tu_task_allocate_page(&owner, TU_PAGE_TABLE, &root) != 0)
        return fail("root", card, -1);
    owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    status = tu_context_create(&owner, card, &context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    if (tu_managed_alloc(&owner, context, 0, &handle, &address) !=
            TU_UAPI_INVALID ||
        tu_managed_alloc(&owner, context,
                         TU_MANAGED_BLOCK_BYTES + 1U,
                         &handle, &address) != TU_UAPI_INVALID)
        return fail("size-guard", card, -1);
    status = tu_managed_alloc(&owner, context, 4097U, &handle, &address);
    if (status != TU_UAPI_OK)
        return fail("allocate", card, status);
    if (address < TU_MANAGED_VA_START ||
        address + TU_MANAGED_BLOCK_BYTES > TU_MANAGED_VA_END ||
        (address & (TU_MANAGED_BLOCK_BYTES - 1U)))
        return fail("managed-va", card, -1);
    status = tu_managed_query(&owner, handle, &info);
    if (status != TU_UAPI_OK || info.handle != handle ||
        info.address != address ||
        info.bytes != TU_MANAGED_BLOCK_BYTES || info.device != card ||
        info.residency != TU_MANAGED_CPU_RESIDENT)
        return fail("query", card, status);
    status = PageTable_user_range(&owner.user_table, address,
                                  TU_MANAGED_BLOCK_BYTES,
                                  PTE_R | PTE_W, &cpu_physical,
                                  &contiguous);
    if (status != 0 || !contiguous || cpu_physical != info.ram_physical)
        return fail("cpu-map", card, status);
    status = tu_gpu_vm_managed_state(&owner, context, address,
                                     TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                     &managed_invalid, &gpu_physical);
    if (status != TU_UAPI_OK || gpu_valid || !managed_invalid ||
        gpu_physical != info.vram_physical ||
        gpu_physical == info.ram_physical)
        return fail("gpu-marker", card, status);
    if (tu_managed_query(&foreign, handle, &info) != TU_UAPI_STALE)
        return fail("foreign-owner", card, -1);
    ((volatile u32 *)cpu_physical)[0] = 0x31000000U | card;
    ((volatile u32 *)(cpu_physical + TU_MANAGED_BLOCK_BYTES - 4U))[0] =
        0x31ff0000U | card;
    if (((volatile u32 *)cpu_physical)[0] != (0x31000000U | card) ||
        ((volatile u32 *)(cpu_physical +
                          TU_MANAGED_BLOCK_BYTES - 4U))[0] !=
            (0x31ff0000U | card))
        return fail("cpu-boundaries", card, -1);
```

`tu_managed_free` 先核 owner、Context 与对象代际，再撤销 CPU/GPU 两侧映射并归还 BO、VA 与 guest RAM。初态数据仍驻留 guest RAM，GPU leaf 只是无效标记；若有在途 lease 或页表更新，FREE 不得假报完成。

```c
    status = tu_managed_free(&owner, handle);
    if (status != TU_UAPI_OK)
        return fail("free", card, status);
    if (tu_managed_query(&owner, handle, &info) != TU_UAPI_STALE ||
        PageTable_user_range(&owner.user_table, address, 1U, PTE_R,
                             &cpu_physical, &contiguous) == 0)
        return fail("stale-after-free", card, -1);
    status = tu_context_destroy(&owner, context);
    if (status != TU_UAPI_OK)
        return fail("context-destroy", card, status);
    tu_task_release(&owner);
    return 0;
}

int tu_test_unit31(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (run_card(card))
            return -1;
    return 0;
}
```

测试在每张真实 PCI 卡上创建独立 Context，确认 CPU 页表覆盖完整 64 KiB 且物理连续，GPU 同数值 VA 则保存 Managed-invalid backing；外来 owner 与越界访问不能获得对象。释放后再看 BO 可用空间与 Context 状态，避免“测试通过但泄漏一块显存”。单卡与六卡分别执行 `make -C examples/tutorial run UNIT=31 PROFILE=reference DEVICES=1` 和 `DEVICES=6`，development 亦用同拓扑单独核对。

U31 的状态从未分配进入 `CPU_RESIDENT`：16 个 CPU PTE 指向已分配 guest RAM，GPU 同数值 VA 仅留无效 Managed leaf。分配中途失败须逆序撤销 CPU PTE、GPU 映射、VA reservation 和 BO backing，不能同时暴露两侧有效映射。[U32](32-managed-cpu-fault.md) 消费这套页表状态，处理 GPU 持有数据时 CPU 的 Sv39 缺页回迁。
