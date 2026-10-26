# 第24章：Managed Memory迁移与一致性实现

配套程序：U23；运行时使用 `UNIT=23`。

[U19](20-managed-address-space.md)–[U22](23-warp-fault-resume.md) 已分别建立同数值地址、CPU 回访、GPU fault snapshot 与 Warp WAITING；U23 将它们接成单 Context 内最多八个 64 KiB 对象的迁移闭环。Kernel 提交建立 GPU lease 并撤销 CPU 的 16 个 4 KiB PTE；真实 GPU R/W fault 后以 4 KiB DMA 片段 H2D，发布 fault-owned leaf 并 RESUME。CPU 回访等待已接纳执行 quiet，再撤销 GPU leaf、D2H 和恢复 CPU PTE；任一失败保留 backing 与明确 residency/POISONED 状态。

## 对象身份与锁边界

`TuManagedObject` 把 Task owner、Context handle、BO backing、CPU RAM、GPUVA、device、代际和 residency 绑定在一起。CPU fault 若需等待 Ring 则不持长锁，设备 mailbox 的等待由 worker mutex/condition 保护。POISONED 对象继续持有 backing，直到设备 quiet 且 fail-stop/recovery 路径可安全归还。

```c
#include "managed.h"

#define TU_MANAGED_HANDLE_TAG 0x4d470000U

typedef struct TuManagedObject {
    TuTask *owner;
    DmaBuffer *ram;
    u64 context_handle;
    u64 bo_handle;
    u64 address;
    u64 bytes;
    u64 vram_physical;
    u32 device;
    u32 generation;
    TuManagedResidency residency;
    bool active;
#if TU_HAS_UNIT_23
    u64 lease_seq;
    u32 migrated_pages;
    u32 serviced_token;
#endif
} TuManagedObject;

static TuManagedObject tu_managed_objects[TU_MANAGED_CAPACITY];

#if TU_HAS_UNIT_28
int tu_managed_scope_preflight(TuTask *owner, u64 context_handle)
{
    if (!owner || !context_handle)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_MANAGED_CAPACITY; ++i) {
        const TuManagedObject *object = &tu_managed_objects[i];

        if (object->active && object->owner == owner &&
            object->context_handle == context_handle)
            return TU_UAPI_BUSY;
    }
    return TU_UAPI_OK;
}
#endif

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
```

对象数组按 owner、Context 和 handle 代际保存访问身份。当前参考树还用只读的 `tu_managed_scope_preflight` 检查目标 Context 是否仍有 live Managed 对象；有对象就返回 BUSY，不替调用方回收 backing。下一段先完成 handle 校验，再由 `tu_managed_reserve_va` 为新对象预留同数值地址。后续 GPU lease 只撤销该 owner 的 CPU PTE，不能影响其他 Managed 块；预留失败不会发布对象。

```c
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

```

前一函数安装对象的 16 个 CPU PTE 后执行 `sfence.vma`，让 CPU 后续访问按新页表翻译；若中途页分配失败，它撤销已装项并返回 NO_MEMORY。接下来的 `tu_managed_dma_range` 负责按 4 KiB 片段在 RAM 与该对象 BO 间搬运指定区间，`from_vram` 决定方向。它每片创建传输、等待结果并确认 quiet，不能把一片成功等同整个 64 KiB 已迁移。只有所有片段成功，迁移调用者才允许为目标侧发布有效 PTE。

```c
static int tu_managed_dma_range(TuManagedObject *object, bool from_vram,
                                u64 start, u64 bytes)
{
    for (u64 offset = start; offset < start + bytes;
         offset += TU_DMA_PAGE_BYTES) {
        TuBoTransfer transfer = {0};
        int status = tu_bo_transfer_begin(object->owner,
                                          object->context_handle,
                                          object->bo_handle, offset,
                                          object->ram->phys_addr + offset,
                                          TU_DMA_PAGE_BYTES, from_vram,
                                          &transfer);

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

static int tu_managed_dma(TuManagedObject *object, bool from_vram)
{
    return tu_managed_dma_range(object, from_vram, 0, object->bytes);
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

分配先预留 VA，再创建 BO、安装 GPU mapping、分配 RAM，并建立 CPU PTE；失败逐级逆序回滚。64 KiB GPU 管理页与 4 KiB CPU/DMA 页是不同粒度，不能把 4 KiB 的 DMA 成功当成整个 GPU leaf 可发布。

```c
int tu_managed_alloc(TuTask *owner, u64 context_handle, u64 bytes,
                     u64 *handle, u64 *address)
{
    TuManagedObject *object = NULL;
    TuContext *context;
    DmaBuffer *ram = NULL;
    u64 selected = 0;
    u64 bo = 0;
    u64 vram = 0;
    u32 mapped_pages = 0;
    u32 device;
    u32 generation;
    bool gpu_valid;
    bool managed_invalid;
    int status;

```

`tu_managed_alloc` 成功后对象处于 CPU_RESIDENT，16 个 CPU PTE 有效而 GPU leaf 无效。GPU 侧发布要等 H2D 数据可见、fault token 与权限核对全部通过；失败保留原 owner 可诊断的 backing 状态。

```c
    if (!owner || !handle || !address || !bytes ||
        bytes > TU_MANAGED_BLOCK_BYTES ||
        !owner->user_table.root_ppn.value)
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_bind_pending_for(owner, context_handle))
        return TU_UAPI_BUSY;
#endif
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    device = tu_context_device(context);
    tu_context_put(context);
    for (u32 index = 0; index < TU_MANAGED_CAPACITY; ++index) {
        if (!tu_managed_objects[index].active &&
            tu_managed_objects[index].generation != ~0U) {
            object = &tu_managed_objects[index];
            break;
        }
    }
    if (!object)
        return TU_UAPI_NO_MEMORY;
    status = tu_managed_reserve_va(owner, context_handle, &selected);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_create(owner, context_handle, TU_MANAGED_BLOCK_BYTES, &bo);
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
    memset(ram->cpu_addr, 0, TU_MANAGED_BLOCK_BYTES);
    for (u32 page = 0; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
        if (tu_task_map_page(owner, selected + (u64)page * PAGE_SIZE,
                             ram->phys_addr + (u64)page * PAGE_SIZE,
                             PTE_U | PTE_R | PTE_W) != 0) {
            status = TU_UAPI_NO_MEMORY;
            goto unmap_cpu;
        }
        ++mapped_pages;
    }
```

`tu_gpu_vm_managed_set_gpu` 只对匹配的 Context、64 KiB VA 和代际发布 GPU leaf。若前一步分配返回 `TU_UAPI_NO_MEMORY`，已有 CPU 页仍归原对象，不创建半有效的 GPU 映射；错误按 UAPI 原调用返回。

```c
    sfence_vma();
    status = tu_gpu_vm_managed_set_gpu(owner, context_handle, selected,
                                       TU_MANAGED_BLOCK_BYTES, false);
    if (status != TU_UAPI_OK)
        goto unmap_cpu;
    status = tu_gpu_vm_managed_state(owner, context_handle, selected,
                                     TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                     &managed_invalid, &vram);
    if (status != TU_UAPI_OK || gpu_valid || !managed_invalid) {
        if (status == TU_UAPI_OK)
            status = TU_UAPI_EXECUTION;
        goto unmap_managed;
    }
    generation = object->generation + 1U;
    *object = (TuManagedObject){owner, ram, context_handle, bo, selected,
                                TU_MANAGED_BLOCK_BYTES, vram, device,
                                generation,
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

int tu_managed_query(TuTask *owner, u64 handle, TuManagedInfo *info)
{
    TuManagedObject *object = tu_managed_owned(owner, handle);

    if (!info)
        return TU_UAPI_INVALID;
    if (!object)
        return TU_UAPI_STALE;
    *info = (TuManagedInfo){handle, object->address, object->bytes,
                            object->ram->phys_addr,
                            object->vram_physical, object->device,
                            object->residency};
    return TU_UAPI_OK;
}

```

U20 固定测试仍保留受信显式发布 helper，但已经改为先撤销 CPU PTE，再 H2D；应用正常 Kernel 提交不走此 helper。CPU fault 的顺序是等待最新 lease seqno、不持迁移锁、GPU leaf/range 失效、D2H、CPU PTE+`sfence.vma`。free 对 GPU_LEASED、GPU_RESIDENT、迁移中或 POISONED 返回 BUSY；Task 正常退出会先回迁可安全完成的 GPU lease，失败保留 backing，避免 UAF。

```c
int tu_managed_publish_gpu(TuTask *owner, u64 handle)
{
    TuManagedObject *object = tu_managed_owned(owner, handle);
    bool gpu_valid = false;
    bool managed_invalid = true;
    u64 physical = 0;
    bool gpu_published = false;
    int status;

    if (!object)
        return TU_UAPI_STALE;
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_bind_pending_for(owner, object->context_handle))
        return TU_UAPI_BUSY;
#endif
    if (object->residency != TU_MANAGED_CPU_RESIDENT)
        return TU_UAPI_BUSY;
    /* Compatibility fixture: revoke CPU access before even the first DMA. */
    tu_managed_unmap_cpu(object);
    sfence_vma();
#if TU_HAS_UNIT_23
    object->residency = TU_MANAGED_MIGRATING_TO_GPU;
#endif
    status = tu_managed_dma(object, false);
    if (status != TU_UAPI_OK) {
        if (tu_managed_map_cpu(object) != TU_UAPI_OK)
            object->residency = TU_MANAGED_POISONED;
        else
            object->residency = TU_MANAGED_CPU_RESIDENT;
        return status;
    }
    status = tu_gpu_vm_managed_set_gpu(owner, object->context_handle,
                                       object->address, object->bytes, true);
    if (status == TU_UAPI_OK) {
        gpu_published = true;
        status = tu_gpu_vm_managed_state(owner, object->context_handle,
                                         object->address, object->bytes,
                                         &gpu_valid, &managed_invalid,
                                         &physical);
    }
    if (status != TU_UAPI_OK || !gpu_valid || managed_invalid ||
        physical != object->vram_physical) {
        if (gpu_published &&
            tu_gpu_vm_managed_set_gpu(owner, object->context_handle,
                                      object->address, object->bytes,
                                      false) != TU_UAPI_OK) {
            object->residency = TU_MANAGED_POISONED;
            return TU_UAPI_EXECUTION;
        }
        if (tu_managed_map_cpu(object) != TU_UAPI_OK)
            object->residency = TU_MANAGED_POISONED;
        return status == TU_UAPI_OK ? TU_UAPI_EXECUTION : status;
    }
    object->residency = TU_MANAGED_GPU_RESIDENT;
#if TU_HAS_UNIT_23
    object->migrated_pages = 0xffffU;
#endif
    return TU_UAPI_OK;
}
```

`tu_managed_cpu_fault` 回迁先撤销 GPU leaf，确认已接纳执行 quiet，再以 4 KiB 片段 D2H 整个 64 KiB block。所有片段完成后才恢复 16 个 CPU PTE；中途失败留下 backing 与 POISONED/可诊断状态，不同时开放两侧访问。

```c
int tu_managed_cpu_fault(TuTask *owner, u64 address, bool write)
{
    TuManagedObject *object = tu_managed_for_address(owner, address);
    u64 unused = 0;
    bool contiguous = false;
    int status;

    (void)write;
    if (!object)
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_bind_pending_for(owner, object->context_handle))
        return TU_UAPI_BUSY;
#endif
    if (object->residency == TU_MANAGED_CPU_RESIDENT) {
        if (PageTable_user_range(&owner->user_table, address, 1U,
                                 PTE_R | PTE_W, &unused,
                                 &contiguous) == 0)
            return TU_UAPI_OK;
        return tu_managed_map_cpu(object);
    }
    if (object->residency != TU_MANAGED_GPU_RESIDENT
#if TU_HAS_UNIT_23
        && object->residency != TU_MANAGED_GPU_LEASED
#endif
        )
        return TU_UAPI_EXECUTION;

#if TU_HAS_UNIT_23
    if (object->lease_seq &&
        tu_ring_wait(tu_bo_device_ring(object->device),
                     object->lease_seq) != 0)
        return TU_UAPI_BUSY;
#endif

```

`tu_gpu_vm_managed_set_gpu` 发布前持有 GPU lease 和本次 fault token，`TU_UAPI_BUSY` 表示仍有阻止切换的在途使用。lease 引用只有在相关工作 quiet 后才能归还；被拒绝的发布不改变 CPU/GPU 当前 owner。

```c
    status = tu_gpu_vm_managed_set_gpu(owner, object->context_handle,
                                       object->address, object->bytes,
                                       false);
    if (status != TU_UAPI_OK)
        return status;
    object->residency = TU_MANAGED_MIGRATING_TO_CPU;
#if TU_HAS_UNIT_23
    status = TU_UAPI_OK;
    /* GPU faults migrate 64-KiB leaves independently.  Never copy an
     * untouched VRAM leaf over newer CPU backing while reclaiming. */
    for (u32 page = 0; page < object->bytes / (1ULL << TU_VM_PAGE_SHIFT);
         ++page) {
        if (!(object->migrated_pages & (1U << page)))
            continue;
        status = tu_managed_dma_range(object, true,
                                      (u64)page << TU_VM_PAGE_SHIFT,
                                      1ULL << TU_VM_PAGE_SHIFT);
        if (status != TU_UAPI_OK)
            break;
    }
#else
    status = tu_managed_dma(object, true);
#endif
    if (status != TU_UAPI_OK) {
        object->residency = TU_MANAGED_POISONED;
        return status;
    }
    status = tu_managed_map_cpu(object);
    if (status != TU_UAPI_OK) {
        object->residency = TU_MANAGED_POISONED;
        return status;
    }
    object->residency = TU_MANAGED_CPU_RESIDENT;
#if TU_HAS_UNIT_23
    object->lease_seq = 0;
    object->migrated_pages = 0;
    object->serviced_token = 0;
#endif
    return TU_UAPI_OK;
}

```

`tu_managed_free` 先用 owner 与 handle 找到本 Task 的对象；找不到返回 STALE，不能凭同一地址误删另一 Task 的块。它只接受 `CPU_RESIDENT`，因为此状态下 CPU PTE 有效而 GPU lease 不再使用该对象；其它 residency 返回 BUSY。随后按 GPU 映射、GPUVA 预留、BO 的顺序释放，任一步失败都停止，不清掉仍有引用的 RAM backing。对象状态只有这些资源都成功释放后才可标为 inactive。

```c
int tu_managed_free(TuTask *owner, u64 handle)
{
    TuManagedObject *object = tu_managed_owned(owner, handle);
    int status;

    if (!object)
        return TU_UAPI_STALE;
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_bind_pending_for(owner, object->context_handle))
        return TU_UAPI_BUSY;
#endif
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

int tu_managed_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 index = 0; index < TU_MANAGED_CAPACITY; ++index) {
        TuManagedObject *object = &tu_managed_objects[index];

        if (object->active && object->owner == owner) {
#if TU_HAS_UNIT_23
            if (object->residency == TU_MANAGED_GPU_LEASED ||
                object->residency == TU_MANAGED_GPU_RESIDENT) {
                int reclaim = tu_managed_cpu_fault(owner, object->address,
                                                    false);

                if (reclaim != TU_UAPI_OK)
                    return reclaim; /* Retain backing rather than UAF. */
            }
#endif
            int status = tu_managed_free(owner,
                                         tu_managed_handle(object));

            if (status != TU_UAPI_OK)
                return status;
        }
    }
    return TU_UAPI_OK;
}

```

## 租约服务与幂等性

`tu_managed_submit_begin` 在实际 Ring acceptance 前撤销所属 Context 的 CPU PTE；若 acceptance 失败，`submit_end` 恢复原 PTE，若成功则记录完整 reset-generation-scoped seqno。服务入口再次核对 owner、Context、VA/page、访问、token、seqno 和 reset generation；错误 token 或外来 Task 不产生 DMA。对已迁移的同一有效页只重发 leaf/invalidate/RESUME，不重复 H2D。

```c
#if TU_HAS_UNIT_23
int tu_managed_submit_begin(TuTask *owner, u64 context_handle,
                             u32 *revoked_mask)
{
    u32 mask = 0;

    if (!owner || !revoked_mask)
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_bind_pending_for(owner, context_handle))
        return TU_UAPI_BUSY;
#endif
    for (u32 i = 0; i < TU_MANAGED_CAPACITY; ++i) {
        TuManagedObject *object = &tu_managed_objects[i];

        if (!object->active || object->owner != owner ||
            object->context_handle != context_handle)
            continue;
        if (object->residency != TU_MANAGED_CPU_RESIDENT &&
            object->residency != TU_MANAGED_GPU_RESIDENT &&
            object->residency != TU_MANAGED_GPU_LEASED) {
            tu_managed_submit_end(owner, context_handle, mask, false, 0);
            return TU_UAPI_BUSY;
        }
        if (object->residency == TU_MANAGED_CPU_RESIDENT) {
            tu_managed_unmap_cpu(object);
            sfence_vma();
            object->residency = TU_MANAGED_GPU_LEASED;
            mask |= 1U << i;
        }
    }
    *revoked_mask = mask;
    return TU_UAPI_OK;
}

void tu_managed_submit_end(TuTask *owner, u64 context_handle,
                            u32 revoked_mask, bool accepted, u64 seqno)
{
    for (u32 i = 0; i < TU_MANAGED_CAPACITY; ++i) {
        TuManagedObject *object = &tu_managed_objects[i];

        if (!object->active || object->owner != owner ||
            object->context_handle != context_handle)
            continue;
        if (accepted) {
            if (object->residency == TU_MANAGED_GPU_LEASED ||
                object->residency == TU_MANAGED_GPU_RESIDENT)
                object->lease_seq = seqno;
        } else if (revoked_mask & (1U << i)) {
            if (tu_managed_map_cpu(object) == TU_UAPI_OK)
                object->residency = TU_MANAGED_CPU_RESIDENT;
            else
                object->residency = TU_MANAGED_POISONED;
        }
    }
}

```

`TU_MANAGED_POISONED` 记录迁移途中无法安全恢复的对象，保留 BO 与 guest RAM backing 供 fail-stop 清理。`tu_managed_gpu_fault_service` 只有对匹配页、Context、seqno 和 token 完成 DMA 才可发布 GPU leaf；任何失败不伪造 RESUME。

```c
int tu_managed_gpu_fault_service(TuTask *owner, u64 handle,
                                  const TuGpuWaitInfo *wait)
{
    TuManagedObject *object = tu_managed_owned(owner, handle);
    TuGpuWaitInfo current;
    u64 offset;
    u32 page;
    int status;

    if (!object)
        return TU_UAPI_STALE;
    if (!wait || !wait->token ||
        (object->residency != TU_MANAGED_GPU_LEASED &&
         object->residency != TU_MANAGED_GPU_RESIDENT) ||
        wait->page < object->address ||
        wait->page - object->address >= object->bytes ||
        wait->access != TU_VM_ACCESS_R &&
        wait->access != TU_VM_ACCESS_W ||
        !object->lease_seq || wait->seqno > object->lease_seq ||
        (u32)(wait->seqno >> 32) != wait->reset_generation)
        return TU_UAPI_STALE;
    status = tu_gpu_vm_wait_query(owner, object->context_handle,
                                   &current);
    if (status != TU_UAPI_OK)
        return status;
    if (current.token != wait->token || current.seqno != wait->seqno ||
        current.page != wait->page || current.address != wait->address ||
        current.context != wait->context ||
        current.access != wait->access ||
        current.reset_generation != wait->reset_generation)
        return TU_UAPI_STALE;
    offset = wait->page - object->address;
    page = (u32)(offset >> TU_VM_PAGE_SHIFT);
    if (!(object->migrated_pages & (1U << page))) {
        object->residency = TU_MANAGED_MIGRATING_TO_GPU;
        status = tu_gpu_vm_fault_dma_page(owner, object->context_handle,
                                          object->ram->phys_addr + offset,
                                          object->vram_physical + offset,
                                          wait);
        if (status != TU_UAPI_OK) {
            object->residency = TU_MANAGED_POISONED;
            (void)tu_gpu_vm_wait_abort(owner, object->context_handle,
                                        wait);
            return status;
        }
        object->migrated_pages |= 1U << page;
    }
```

`tu_gpu_vm_wait_abort` 终结本次 WAITING 命令后，旧 fault token 不能再获准发布页。正常路径需先以有界 DMA 搬完 64 KiB，再由 `tu_gpu_vm_fault_publish_page` 核对代际、权限并安装 fault-owned leaf，最后 RESUME。

```c
    status = tu_gpu_vm_fault_publish_page(owner, object->context_handle,
                                           wait->page,
                                           1ULL << TU_VM_PAGE_SHIFT, wait);
    if (status == TU_UAPI_OK)
        status = tu_gpu_vm_wait_resume(owner, object->context_handle,
                                        wait);
    if (status != TU_UAPI_OK) {
        object->residency = TU_MANAGED_POISONED;
        (void)tu_gpu_vm_wait_abort(owner, object->context_handle, wait);
        return status;
    }
    object->serviced_token = wait->token;
    object->residency = TU_MANAGED_GPU_RESIDENT;
    return TU_UAPI_OK;
}
#endif
```

## 故障DMA与KMD发布

正常 DMA 命令排入全局 Ring，等待中 Warp 卡住完成前缀，所以 U23 的 fault service 不能借普通 `tu_bo_transfer_wait`。设备复用已验证的 PCI payload 与形状检查，但走仅在匹配 WAIT token、Managed-invalid leaf、同页 backing 上开放的私有 MMIO；每次最多 4 KiB，既不占 Ring 槽，也不制造 Copy Engine trace。任一片段失败保持 leaf invalid，并 ABORT。

```c
static bool tu_dma_payload(TuDeviceState *card, uint64_t guest,
                           uint64_t offset, uint32_t bytes,
                           bool from_vram, bool trace)
{
    MemTxResult result;

    if (from_vram) {
#if TU_STAGE >= 17
        if (trace)
            tu_copy_trace_begin_payload(card);
#endif
#if TU_HAS_LOCKED_VRAM
        if (!tu_memory_read(&card->memory, offset, card->dma_page, bytes))
            return false;
#else
        memcpy(card->dma_page, card->vram_ptr + offset, bytes);
#endif
        result = pci_dma_write(PCI_DEVICE(card), guest, card->dma_page, bytes);
    } else {
#if TU_STAGE >= 17
        if (trace)
            tu_copy_trace_begin_payload(card);
#endif
        result = pci_dma_read(PCI_DEVICE(card), guest, card->dma_page, bytes);
        if (result == MEMTX_OK) {
#if TU_HAS_LOCKED_VRAM
            if (!tu_memory_write(&card->memory, offset, card->dma_page,
                                 bytes))
                return false;
#else
            memcpy(card->vram_ptr + offset, card->dma_page, bytes);
#endif
        }
    }
    return result == MEMTX_OK;
}

static bool tu_dma_command(TuDeviceState *card, const GPGPUCommand *command)
{
    if (!tu_dma_shape_valid(card, command, true))
        return false;
    return tu_dma_payload(card, command->kernel_addr, command->kernel_args,
                          command->grid_dim[0],
                          !!(command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM),
                          true);
}

```

普通 DMA 命令先由 `tu_dma_shape_valid` 检查长度、方向和地址形状，再由 `tu_dma_payload` 执行设备与 guest RAM 间的实际复制；任一步失败都返回 false，使该命令不能更新成功 fence。下面的 `tu_wait_dma` 是 U23 的 fault 服务专用入口，它先从 Worker mailbox 读取停放记录，再核对一次性 token、reset generation、Context、Managed reason 及 R/W 访问。只有记录确实属于本次等待，KMD 才可用此 token 搬运 fault 页。旧 token 或普通权限 fault 不能借这一入口写入其他对象的 backing。

```c
#if TU_HAS_UNIT_22
static bool tu_wait_dma(TuDeviceState *card, uint32_t token)
{
    TuWorkerWaitFault wait;
    TuVmConfig *config;
    GPGPUCommand shape = {.version = GPGPU_CMD_VERSION,
                          .opcode = GPGPU_CMD_DMA};
    uint64_t l1_at, l1, l2_at, l2, backing;

    tu_worker_wait_read(&card->workers, &wait);
    if (!wait.valid || wait.token != token ||
        wait.reset_generation != card->reset_generation ||
        wait.fault.context >= TU_VM_MAX_CONTEXTS ||
        wait.fault.reason != TU_VM_REASON_MANAGED ||
        (wait.fault.access != TU_VM_ACCESS_R &&
         wait.fault.access != TU_VM_ACCESS_W))
        return false;
    config = &card->vm_config[wait.fault.context];
    if (!config->enabled || !config->generation ||
        config->root > TU_BAR2_SIZE - TU_VM_TABLE_ALIGN)
        return false;
    l1_at = config->root + ((uint64_t)(wait.fault.va >> 24) * 8U);
    if (!tu_memory_load64(&card->memory, l1_at, &l1) ||
        !(l1 & TU_VM_PTE_VALID) || (l1 & TU_VM_PTE_LEAF))
        return false;
    l2_at = (l1 & TU_VM_L1_OFFSET_MASK) +
            (((wait.fault.va >> TU_VM_PAGE_SHIFT) & 0xffU) * 8U);
    if (!tu_memory_load64(&card->memory, l2_at, &l2) ||
        (l2 & (TU_VM_PTE_VALID | TU_VM_PTE_R | TU_VM_PTE_W |
               TU_VM_PTE_X)) ||
        (l2 & (TU_VM_PTE_MANAGED | TU_VM_PTE_LEAF)) !=
            (TU_VM_PTE_MANAGED | TU_VM_PTE_LEAF) ||
        (l2 & ~(TU_VM_L2_OFFSET_MASK | TU_VM_PTE_MANAGED |
                TU_VM_PTE_LEAF)))
        return false;
    backing = l2 & TU_VM_L2_OFFSET_MASK;
    if (backing > TU_BAR2_SIZE - (1U << TU_VM_PAGE_SHIFT) ||
        card->wait_dma_offset < backing ||
        card->wait_dma_offset - backing >= (1U << TU_VM_PAGE_SHIFT) ||
        card->wait_dma_bytes > (1U << TU_VM_PAGE_SHIFT) -
                               (card->wait_dma_offset - backing))
        return false;
    shape.kernel_addr = card->wait_dma_guest;
    shape.kernel_args = card->wait_dma_offset;
    shape.grid_dim[0] = card->wait_dma_bytes;
    if (!tu_dma_shape_valid(card, &shape, false))
        return false;
    return tu_dma_payload(card, shape.kernel_addr, shape.kernel_args,
                          shape.grid_dim[0], false, false);
}
#endif
```

KMD 分 16 个片段写 DMA 寄存器并逐次检查状态；全部成功后，才把该 token 的 Managed-invalid leaf 写为 valid，读取确认、发布页级 invalidate，最后 RESUME。普通全局安静的 VM_BIND/VM 配置路径没有被放宽。leaf 更新若读回不可信则 Space POISONED，不能把失败算作成功。

```c
int tu_gpu_vm_fault_publish_page(TuTask *owner, u64 context_handle,
                                  u64 address, u64 bytes,
                                  const TuGpuWaitInfo *info)
{
    TuGpuWaitInfo current;
    TuContext *context;
    TuVmMapping *mapping;
    TuVmSpace *space;
    volatile u32 *regs;
    volatile u64 *leaf;
    u64 table, at, backing, prior, wanted, observed;
    int status;

    if (!info || bytes != TU_VM_PAGE_BYTES ||
        info->page != address || info->address < address ||
        info->address - address >= bytes ||
        !(info->access & (TU_VM_ACCESS_R | TU_VM_ACCESS_W)))
        return TU_UAPI_INVALID;
    status = tu_gpu_vm_wait_query(owner, context_handle, &current);
    if (status != TU_UAPI_OK)
        return status;
    if (current.token != info->token || current.seqno != info->seqno ||
        current.reset_generation != info->reset_generation ||
        current.context != info->context || current.page != info->page ||
        current.address != info->address || current.access != info->access)
        return TU_UAPI_STALE;
    status = tu_vm_managed_mapping(owner, context_handle, address, bytes,
                                   &context, &mapping);
    if (status != TU_UAPI_OK)
        return status;
    space = &tu_vm_spaces[tu_context_slot(context)];
    regs = tu_vm_regs(tu_context_device(context));
    if (!space->allocated || !space->enabled || space->unsafe ||
        space->poisoned || !regs ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            info->reset_generation ||
        (info->access & mapping->permissions) != info->access) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    table = space->root + TU_VM_TABLE_ALIGN * (1U + (address >> 24));
    at = table + (((address >> TU_VM_PAGE_SHIFT) & 0xffU) * sizeof(u64));
    backing = mapping->physical + address - mapping->address;
    prior = tu_vm_managed_leaf(backing);
    wanted = tu_vm_leaf(backing, mapping->permissions);
    leaf = (volatile u64 *)(tu_devices[space->device].bar[2].addr + at);
    observed = *leaf;
    if (observed != prior && observed != wanted) {
        tu_context_put(context);
        return TU_UAPI_EXECUTION;
    }
```

`TU_UAPI_EXECUTION` 使迁移失败沿原请求返回，`tu_context_put` 只释放此次临时解析取得的引用。数据尚未完整可见时，新 owner PTE 不得有效；原 backing 按 POISONED 或可恢复状态保留到安全收口。

> **示意片段**：故障DMA与KMD发布 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
    *leaf = wanted;
    mmio_release();
    if (*leaf != wanted) {
        space->poisoned = true;
        tu_context_put(context);
        return TU_UAPI_EXECUTION;
    }
    regs[TU_REG_VM_WAIT_INVALIDATE / sizeof(u32)] = info->token;
    mmio_mb();
    tu_context_put(context);
    return TU_UAPI_OK;
}
#if TU_UNIT >= 37
int tu_gpu_vm_fault_dma_page(TuTask *owner, u64 context_handle,
                              u64 guest_physical, u64 vram_physical,
                              const TuGpuWaitInfo *info)
{
    TuGpuWaitInfo current;
    TuContext *context;
    volatile u32 *regs;
    int status;

    if (!info || !info->token ||
        (guest_physical & (TU_VM_PAGE_BYTES - 1U)) ||
        (vram_physical & (TU_VM_PAGE_BYTES - 1U)))
        return TU_UAPI_INVALID;
    status = tu_gpu_vm_wait_query(owner, context_handle, &current);
    if (status != TU_UAPI_OK)
        return status;
    if (current.token != info->token || current.seqno != info->seqno ||
        current.page != info->page ||
        current.reset_generation != info->reset_generation ||
        current.context != info->context ||
        current.address != info->address ||
        current.access != info->access)
        return TU_UAPI_STALE;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    regs = tu_vm_regs(tu_context_device(context));
    if (!regs) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
    status = TU_UAPI_OK;
    for (u64 offset = 0; offset < TU_VM_PAGE_BYTES;
         offset += TU_DMA_PAGE_BYTES) {
        u64 guest = guest_physical + offset;
        u64 vram = vram_physical + offset;

```

`TU_DMA_PAGE_BYTES` 把 64 KiB block 切成十六个有界搬运，`TU_REG_VM_WAIT_DMA_GUEST_LO` 指定当前 guest 物理片段。每段需有真实完成结果，失败停止后续发布并保留对象账本，不能把已接纳的部分 DMA 当作整块成功。

> **示意片段**：故障DMA与KMD发布 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
        regs[TU_REG_VM_WAIT_DMA_GUEST_LO / sizeof(u32)] = (u32)guest;
        regs[TU_REG_VM_WAIT_DMA_GUEST_HI / sizeof(u32)] = (u32)(guest >> 32);
        regs[TU_REG_VM_WAIT_DMA_OFFSET_LO / sizeof(u32)] = (u32)vram;
        regs[TU_REG_VM_WAIT_DMA_OFFSET_HI / sizeof(u32)] =
            (u32)(vram >> 32);
        regs[TU_REG_VM_WAIT_DMA_BYTES / sizeof(u32)] = TU_DMA_PAGE_BYTES;
        mmio_release();
        regs[TU_REG_VM_WAIT_DMA_EXEC / sizeof(u32)] = info->token;
        mmio_acquire();
        if (regs[TU_REG_VM_WAIT_DMA_STATUS / sizeof(u32)] !=
            TU_VM_WAIT_DMA_OK) {
            status = TU_UAPI_EXECUTION;
            break;
        }
    }
    tu_context_put(context);
    return status;
}
#endif
#endif
```

提交入口把 lease 放在 `tu_ring_submit_engine` / `tu_ring_submit` 之前，而完成序号只在真实接纳后写入对象。Fenced 提交仍保留原 Context execution hold；WAITING 不退休 fence，也不释放该 hold。

```c
    return TU_UAPI_EXECUTION;
}
#endif

static int tu_vm_submit_inner(TuTask *owner, u64 context_handle,
                              u64 code_va, u64 args_va, u32 grid,
                              u32 block, u32 shared, u64 *seqno,
                              bool held
#if TU_HAS_UNIT_36
                              , TuEngineTicket *engine_ticket
#endif
                              )
{
    TuContext *context;
    TuVmSpace *space;
    TuRing *ring;
    GPGPUCommand command = {0};
#if TU_HAS_UNIT_23
    u32 revoked_mask = 0;
#endif
    int status;

```

`TU_VM_PAGE_BYTES` 固定 GPU leaf 的 64 KiB 粒度，D2H/H2D 的 4 KiB 片段都属于同一 owner 转移。先撤销原 owner 的有效 leaf，再搬运并发布新侧；任何片段失败使新侧保持无效。

```c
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
#if TU_HAS_UNIT_26
    if (!held && tu_gpu_vm_external_busy(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#else
    (void)held;
#endif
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
#if TU_HAS_UNIT_23
    status = tu_managed_submit_begin(owner, context_handle, &revoked_mask);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
#endif
#if TU_HAS_UNIT_36
    if (engine_ticket) {
        status = tu_ring_submit_engine(ring, &command, engine_ticket);
        if (status == TU_UAPI_OK)
            *seqno = engine_ticket->global_seq;
    } else
#endif
        status = tu_ring_submit(ring, &command, seqno) == 0 ?
                 TU_UAPI_OK : TU_UAPI_EXECUTION;
#if TU_HAS_UNIT_23
    tu_managed_submit_end(owner, context_handle, revoked_mask,
                           status == TU_UAPI_OK,
                           status == TU_UAPI_OK ? *seqno : 0);
#endif
    tu_context_put(context);
    return status;
}

```

`tu_gpu_vm_submit` 建立 GPU lease 后，`tu_context_put` 只归还调用期引用，不能释放仍被命令使用的对象。CPU PTE 在提交时撤销，GPU 真正缺页后才迁移；若命令取消或 Reset，lease 等设备 quiet 后再退出。

```c
int tu_gpu_vm_submit(TuTask *owner, u64 context_handle, u64 code_va,
                     u64 args_va, u32 grid, u32 block, u32 shared,
                     u64 *seqno)
{
    return tu_vm_submit_inner(owner, context_handle, code_va, args_va,
                               grid, block, shared, seqno, false
#if TU_HAS_UNIT_36
                               , NULL
#endif
                               );
}

#if TU_HAS_UNIT_26
int tu_gpu_vm_submit_fenced(TuTask *owner, u64 context_handle,
```

## 迁移与负路径检查

固定程序使 Managed `LW` 产生 fault，KMD 通过专用 MMIO 在 16 个 4 KiB 页间完成搬运，随后发布 GPU leaf、invalidate 页级旧译址并以原 token RESUME。普通 Ring 的全局完成 WAIT 在 fault 挂起时不能作为搬运通道；CPU 回迁先等执行 lease 退尽，等待期间不持迁移锁。旧 token、错 Context 和 Reset 后旧代必须拒绝，失败保留 backing 与 owner 以便收口。

| 拓扑 | 检查 |
|---|---|
| 单卡 | fault → 专用 DMA → leaf/invalidate → RESUME，回迁读值一致 |
| 六卡 | token、Context、搬运与完成各自隔离 |

单卡和六卡均检查迁移数据、token 身份与 CPU/GPU 排他所有权。

## Development 复现

`run` 先构建本章 development profile，再启动固定程序；以下两档分别覆盖单卡和六卡。

```bash
make -C examples/tutorial run UNIT=23 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=23 PROFILE=development DEVICES=6
```

单卡检查本章的局部状态、数值与错误边界。六卡沿同一机制逐卡核对对象身份和完成结果。通过与否以本次构建和运行输出为准。

## U23 完整源码增量

本章在 U22 等待协议上增加按真实 token 服务的专用 DMA、GPU lease 与 CPU 回迁；普通 Ring DMA 的 seqno 规则不变。设备仍不启用 U24 的 TLB 命中路径。

以下文件只在本章确有变化；替换时先核对前一章文件哈希，create 要求目标原本不存在。单卡和六卡固定测试仍须在服务器实际运行，下载记录不等于验收通过。

- {download}`kernel/managed.c <../../examples/tutorial/chapter_sources/u23/kernel/managed.c>`（替换）。
<!-- tu-source-file unit=23 path=kernel/managed.c source=examples/tutorial/chapter_sources/u23/kernel/managed.c mode=replace -->

- {download}`kernel/managed.h <../../examples/tutorial/chapter_sources/u23/kernel/managed.h>`（替换）。
<!-- tu-source-file unit=23 path=kernel/managed.h source=examples/tutorial/chapter_sources/u23/kernel/managed.h mode=replace -->

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u23/kernel/gpu_vm.c>`（替换）。
<!-- tu-source-file unit=23 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u23/kernel/gpu_vm.c mode=replace -->

- {download}`kernel/gpu_vm.h <../../examples/tutorial/chapter_sources/u23/kernel/gpu_vm.h>`（替换）。
<!-- tu-source-file unit=23 path=kernel/gpu_vm.h source=examples/tutorial/chapter_sources/u23/kernel/gpu_vm.h mode=replace -->

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u23/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=23 path=device/tu_device.c source=examples/tutorial/chapter_sources/u23/device/tu_device.c mode=replace -->
