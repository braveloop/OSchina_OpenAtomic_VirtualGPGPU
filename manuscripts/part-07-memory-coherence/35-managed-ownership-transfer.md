# U35：Managed 排他所有权与双向迁移

[U31](31-managed-address-space.md)–[U34](34-warp-fault-resume.md) 已分别建立同数值地址、CPU 回访、GPU fault snapshot 与 Warp WAITING；U35 将它们接成单 Context 内最多八个 64 KiB 对象的迁移闭环。Kernel 提交建立 GPU lease 并撤销 CPU 的 16 个 4 KiB PTE；真实 GPU R/W fault 后以 4 KiB DMA 片段 H2D，发布 fault-owned leaf 并 RESUME。CPU 回访等待已接纳执行 quiet，再撤销 GPU leaf、D2H 和恢复 CPU PTE；任一失败保留 backing 与明确 residency/POISONED 状态。

## 对象身份、锁边界与初始资源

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
#if TU_UNIT >= 35
    u64 lease_seq;
    u32 migrated_pages;
    u32 serviced_token;
#endif
} TuManagedObject;

static TuManagedObject tu_managed_objects[TU_MANAGED_CAPACITY];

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

```

`tu_managed_reserve_va` 为新对象预留同数值地址时，Task owner、Context 和 device 身份先进入对象账本。后续 GPU lease 只撤销该 owner 的 CPU PTE，不能影响其他 Managed 块；预留失败逆序释放新取得的 VA 和 backing。

```c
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

这里先读 `TU_UAPI_OK` 的结果，再沿后段的 `tu_managed_dma_range` 追踪状态变化。GPU lease 的引用在在途工作结束之前不可释放。已经取得的引用须按原对象寿命释放。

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

U32 固定测试仍保留受信显式发布 helper，但已经改为先撤销 CPU PTE，再 H2D；应用正常 Kernel 提交不走此 helper。CPU fault 的顺序是等待最新 lease seqno、不持迁移锁、GPU leaf/range 失效、D2H、CPU PTE+`sfence.vma`。free 对 GPU_LEASED、GPU_RESIDENT、迁移中或 POISONED 返回 BUSY；Task 正常退出会先回迁可安全完成的 GPU lease，失败保留 backing，避免 UAF。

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
    if (object->residency != TU_MANAGED_CPU_RESIDENT)
        return TU_UAPI_BUSY;
    /* Compatibility fixture: revoke CPU access before even the first DMA. */
    tu_managed_unmap_cpu(object);
    sfence_vma();
#if TU_UNIT >= 35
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
#if TU_UNIT >= 35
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
    if (object->residency == TU_MANAGED_CPU_RESIDENT) {
        if (PageTable_user_range(&owner->user_table, address, 1U,
                                 PTE_R | PTE_W, &unused,
                                 &contiguous) == 0)
            return TU_UAPI_OK;
        return tu_managed_map_cpu(object);
    }
    if (object->residency != TU_MANAGED_GPU_RESIDENT
#if TU_UNIT >= 35
        && object->residency != TU_MANAGED_GPU_LEASED
#endif
        )
        return TU_UAPI_EXECUTION;

#if TU_UNIT >= 35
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
#if TU_UNIT >= 35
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
#if TU_UNIT >= 35
    object->lease_seq = 0;
    object->migrated_pages = 0;
    object->serviced_token = 0;
#endif
    return TU_UAPI_OK;
}

int tu_managed_free(TuTask *owner, u64 handle)
{
    TuManagedObject *object = tu_managed_owned(owner, handle);
    int status;

```

在 `tu_managed_owned` 所在分支结束后，源码转入 `TU_UAPI_STALE` 所在路径。新 owner 映射只在数据可见且权限核对后发布。返回码仍由原调用链向上层传播。

```c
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

int tu_managed_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 index = 0; index < TU_MANAGED_CAPACITY; ++index) {
        TuManagedObject *object = &tu_managed_objects[index];

        if (object->active && object->owner == owner) {
#if TU_UNIT >= 35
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

#if TU_UNIT >= 35
```

## 提交前租约、按需服务与幂等性

`tu_managed_submit_begin` 在实际 Ring acceptance 前撤销所属 Context 的 CPU PTE；若 acceptance 失败，`submit_end` 恢复原 PTE，若成功则记录完整 reset-generation-scoped seqno。服务入口再次核对 owner、Context、VA/page、访问、token、seqno 和 reset generation；错误 token 或外来 Task 不产生 DMA。对已迁移的同一有效页只重发 leaf/invalidate/RESUME，不重复 H2D。

```c
int tu_managed_submit_begin(TuTask *owner, u64 context_handle,
                             u32 *revoked_mask)
{
    u32 mask = 0;

    if (!owner || !revoked_mask)
        return TU_UAPI_INVALID;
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

## 设备故障服务 DMA 与 KMD 发布

正常 DMA 命令排入全局 Ring，等待中 Warp 卡住完成前缀，所以 U35 的 fault service 不能借普通 `tu_bo_transfer_wait`。设备复用已验证的 PCI payload 与形状检查，但走仅在匹配 WAIT token、Managed-invalid leaf、同页 backing 上开放的私有 MMIO；每次最多 4 KiB，既不占 Ring 槽，也不制造 Copy Engine trace。任一片段失败保持 leaf invalid，并 ABORT。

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
#if TU_STAGE >= 17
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
    if (!tu_dma_shape_valid(card, command))
        return false;
    return tu_dma_payload(card, command->kernel_addr, command->kernel_args,
                          command->grid_dim[0],
                          !!(command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM),
                          true);
}

```

这里先读 `tu_dma_payload` 的结果，再沿后段的 `TU_STAGE` 追踪状态变化。GPU lease 的引用在在途工作结束之前不可释放。已经取得的引用须按原对象寿命释放。

```c
#if TU_STAGE >= 19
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
    if (!tu_dma_shape_valid(card, &shape))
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
#if TU_UNIT >= 35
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
#if TU_UNIT >= 27
                              , TuEngineTicket *engine_ticket
#endif
                              )
{
    TuContext *context;
    TuVmSpace *space;
    TuRing *ring;
    GPGPUCommand command = {0};
#if TU_UNIT >= 35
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
#if TU_UNIT >= 17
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
#if TU_UNIT >= 35
    status = tu_managed_submit_begin(owner, context_handle, &revoked_mask);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
#endif
#if TU_UNIT >= 27
    if (engine_ticket) {
        status = tu_ring_submit_engine(ring, &command, engine_ticket);
        if (status == TU_UAPI_OK)
            *seqno = engine_ticket->global_seq;
    } else
#endif
        status = tu_ring_submit(ring, &command, seqno) == 0 ?
                 TU_UAPI_OK : TU_UAPI_EXECUTION;
#if TU_UNIT >= 35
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
#if TU_UNIT >= 27
                               , NULL
#endif
                               );
}

#if TU_UNIT >= 17
int tu_gpu_vm_submit_fenced(TuTask *owner, u64 context_handle,
```

## 可复现实验与负路径

```asm
/* U35: Managed LW faults, then the same Warp writes migrated ownership. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)
    lw      a2, 4(a0)
    csrrs   t0, mhartid, x0
    srli    t1, t0, 5
    andi    t2, t0, 31
    slli    t3, t2, 2
    add     t4, a2, t3
    bne     t1, x0, .Lpeer
    addi    t5, x0, 1
    sw      t5, 0(t4)
    add     t6, a1, t3
    lw      t5, 0(t6)
    addi    t5, t5, 1
    sw      t5, 0(t6)
    sw      t5, 256(t4)
    ebreak
.Lpeer:
    addi    t5, x0, 85
    sw      t5, 128(t4)
    ebreak
```

```c
#include "managed.h"
#include "tu_contract.h"
#include "tu_test_support.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_managed_ownership_start[];
extern const u8 tu_gpu_managed_ownership_end[];

enum { U35_CODE, U35_ARGS, U35_OUTPUT, U35_OBJECTS };
#define U35_PAGE (1ULL << TU_VM_PAGE_SHIFT)

typedef struct TuU35Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 context;
    u64 bo[U35_OBJECTS];
    u64 va[U35_OBJECTS];
    u64 managed;
    u64 managed_va;
} TuU35Fixture;

static TuU35Fixture fixture;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U35 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int transfer(u32 object, const void *source, u32 bytes)
{
    TuBoTransfer work = {0};
    int status;

```

在 `tu_puts` 所在分支结束后，源码转入 `TU_DMA_PAGE_BYTES` 所在路径。新 owner 映射只在数据可见且权限核对后发布。返回码仍由原调用链向上层传播。

```c
    if (object >= U35_OBJECTS || !source || !bytes ||
        bytes > TU_DMA_PAGE_BYTES)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < bytes; ++i)
        ((u8 *)fixture.bounce.cpu_addr)[i] = ((const u8 *)source)[i];
    status = tu_bo_transfer_begin(&fixture.owner, fixture.context,
                                  fixture.bo[object], 0,
                                  fixture.bounce.phys_addr, bytes,
                                  false, &work);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_transfer_wait(&work);
    if (work.quiet)
        tu_bo_transfer_end(&work);
    return status;
}

static int setup(u32 card, TuManagedInfo *info)
{
    static const u64 addresses[U35_OBJECTS] = {
        0x10000ULL, 0x20000ULL, 0x40000ULL,
    };
    u32 bytes = (u32)(tu_gpu_managed_ownership_end -
                      tu_gpu_managed_ownership_start);
    u32 args[2];
    u32 empty[96] = {0};
    u64 root;
    int status;

    fixture.owner.slot = 0;
    fixture.owner.generation = 0x3500U + card;
    fixture.foreign.slot = 1;
    fixture.foreign.generation = 0x35f0U + card;
    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        tu_task_allocate_page(&fixture.owner, TU_PAGE_TABLE, &root) != 0)
        return TU_UAPI_NO_MEMORY;
    fixture.owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    status = tu_context_create(&fixture.owner, card, &fixture.context);
    if (status != TU_UAPI_OK)
        return status;
    if (dma_alloc_pages(0, &fixture.bounce) != 0)
        return TU_UAPI_NO_MEMORY;
    for (u32 i = 0; i < U35_OBJECTS; ++i) {
        u32 access = i == U35_CODE ? TU_VM_ACCESS_X :
                     i == U35_ARGS ? TU_VM_ACCESS_R :
                     TU_VM_ACCESS_W;

```

`TU_VM_ACCESS_W` 让 GPU 写权限随本次 fault-owned leaf 单独核对，`tu_bo_create` 的 backing 仍归原 Context。迁移失败时对象记录保留 residency 与引用，不能把未完成写访问转成新 owner 的可见数据。

```c
        status = tu_bo_create(&fixture.owner, fixture.context,
                              U35_PAGE, &fixture.bo[i]);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_gpuva_reserve(&fixture.owner, fixture.context,
                                  addresses[i], U35_PAGE,
                                  &fixture.va[i]);
        if (status != TU_UAPI_OK || fixture.va[i] != addresses[i])
            return TU_UAPI_EXECUTION;
        status = tu_gpu_vm_map(&fixture.owner, fixture.context,
                               fixture.va[i], fixture.bo[i], 0,
                               U35_PAGE, access);
        if (status != TU_UAPI_OK)
            return status;
    }
    status = tu_managed_alloc(&fixture.owner, fixture.context,
                              TU_MANAGED_BLOCK_BYTES,
                              &fixture.managed, &fixture.managed_va);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_managed_query(&fixture.owner, fixture.managed, info);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 page = 0; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
        volatile u32 *word = (volatile u32 *)(info->ram_physical +
                                              (u64)page * PAGE_SIZE);
        word[0] = 0x35000000U | (card << 16) | page;
        word[1023] = 0x35ff0000U | (card << 8) | page;
    }
    for (u32 lane = 0; lane < 32; ++lane)
        ((volatile u32 *)info->ram_physical)[lane] = 0x3500U + lane * 3U;
    args[0] = (u32)fixture.managed_va;
    args[1] = (u32)fixture.va[U35_OUTPUT];
    if (transfer(U35_CODE, tu_gpu_managed_ownership_start, bytes) !=
            TU_UAPI_OK ||
        transfer(U35_ARGS, args, sizeof(args)) != TU_UAPI_OK ||
        transfer(U35_OUTPUT, empty, sizeof(empty)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return TU_UAPI_OK;
}

static int cleanup(void)
{
    int result = 0;

```

`tu_managed_free` 只有在 CPU/GPU lease 和页表更新全部 quiet 后才撤销两侧映射并归还 backing。若此前返回 `TU_UAPI_OK`，也只证明当前步骤成功；FREE 仍须检查 owner、Context 和新旧代际。

```c
    if (fixture.managed &&
        tu_managed_free(&fixture.owner, fixture.managed) != TU_UAPI_OK)
        result = -1;
    if (tu_gpu_vm_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (tu_gpuva_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (tu_bo_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (fixture.context && tu_context_destroy(&fixture.owner,
                                               fixture.context) != TU_UAPI_OK)
        result = -1;
    if (fixture.bounce.cpu_addr)
        dma_free_pages(&fixture.bounce);
    tu_task_release(&fixture.owner);
    return result;
}

static int run_card(u32 card)
{
    TuManagedInfo info = {0};
    TuGpuWaitInfo wait = {0}, wrong;
    TuRing *ring;
    TuBo *mapped = NULL;
    volatile u32 *output;
    u64 output_offset = 0, seqno = 0, physical = 0;
    bool contiguous = false;
    int status, result = -1;

```

这里先读 `tu_task_release` 的结果，再沿后段的 `TU_UAPI_OK` 追踪状态变化。GPU lease 的引用在在途工作结束之前不可释放。已经取得的引用须按原对象寿命释放。

```c
    fixture = (TuU35Fixture){0};
    status = setup(card, &info);
    if (status != TU_UAPI_OK) {
        fail("setup", card, status);
        goto done;
    }
    ring = tu_bo_device_ring(card);
    status = tu_gpu_vm_submit(&fixture.owner, fixture.context,
                              fixture.va[U35_CODE], fixture.va[U35_ARGS],
                              1U, 64U, 0U, &seqno);
    if (status != TU_UAPI_OK ||
        PageTable_user_range(&fixture.owner.user_table,
                             fixture.managed_va, 1, PTE_R,
                             &physical, &contiguous) == 0 ||
        tu_managed_query(&fixture.owner, fixture.managed, &info) !=
            TU_UAPI_OK || info.residency != TU_MANAGED_GPU_LEASED) {
        fail("lease-before-accept", card, status);
        goto done;
    }
    for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
        status = tu_gpu_vm_wait_query(&fixture.owner, fixture.context,
                                       &wait);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK || wait.seqno != seqno ||
        wait.page != fixture.managed_va ||
        wait.access != TU_VM_ACCESS_R ||
        tu_ring_poll(ring, seqno) != TU_UAPI_NOT_READY ||
        tu_gpu_vm_wait_query(&fixture.foreign, fixture.context,
                              &wrong) != TU_UAPI_STALE) {
        fail("wait-lease", card, status);
        goto done;
    }
    if (tu_managed_free(&fixture.owner, fixture.managed) != TU_UAPI_BUSY) {
        fail("free-while-waiting", card, -1);
        goto done;
    }
    if (tu_bo_map_acquire(&fixture.owner, fixture.context,
                          fixture.bo[U35_OUTPUT], 0, U35_PAGE,
                          &mapped, &output_offset) != TU_UAPI_OK) {
        fail("output-map", card, -1);
        goto done;
    }
    output = (volatile u32 *)(ring->card->bar[2].addr + output_offset);
    mmio_acquire();
    for (u32 lane = 0; lane < 32; ++lane)
        if (output[lane] != 1 || output[32 + lane] != 85 ||
            output[64 + lane] != 0) {
            fail("peer-while-waiting", card, lane);
            goto done;
        }
```

`tu_managed_gpu_fault_service` 对本次 fault 完成 H2D、leaf 发布和 RESUME 后才返回成功，后续 CPU 回访仍走独立 D2H 迁移。对象的 BO、VA 和 RAM 引用在两次所有权切换期间不变，只有显式 FREE 且 quiet 才归还。

```c
    wrong = wait;
    wrong.token++;
    if (tu_managed_gpu_fault_service(&fixture.owner, fixture.managed,
                                      &wrong) != TU_UAPI_STALE ||
        tu_managed_gpu_fault_service(&fixture.foreign, fixture.managed,
                                      &wait) != TU_UAPI_STALE ||
        tu_ring_poll(ring, seqno) != TU_UAPI_NOT_READY) {
        fail("stale-foreign", card, -1);
        goto done;
    }
    status = tu_managed_gpu_fault_service(&fixture.owner, fixture.managed,
                                           &wait);
    if (status != TU_UAPI_OK || tu_ring_wait(ring, seqno) != 0) {
        fail("fault-h2d-resume", card, status);
        goto done;
    }
    mmio_acquire();
    for (u32 lane = 0; lane < 32; ++lane)
        if (output[64 + lane] != 0x3501U + lane * 3U) {
            fail("gpu-result", card, lane);
            goto done;
        }
    if (tu_managed_gpu_fault_service(&fixture.owner, fixture.managed,
                                      &wait) != TU_UAPI_NOT_READY) {
        fail("late-idempotent", card, -1);
        goto done;
    }
    status = tu_managed_cpu_fault(&fixture.owner,
                                   fixture.managed_va + 97U, true);
    if (status != TU_UAPI_OK ||
        tu_managed_query(&fixture.owner, fixture.managed, &info) !=
            TU_UAPI_OK || info.residency != TU_MANAGED_CPU_RESIDENT ||
        PageTable_user_range(&fixture.owner.user_table,
                             fixture.managed_va,
                             TU_MANAGED_BLOCK_BYTES,
                             PTE_R | PTE_W, &physical,
                             &contiguous) != 0 || !contiguous) {
        fail("cpu-reclaim", card, status);
        goto done;
    }
    for (u32 lane = 0; lane < 32; ++lane)
        if (((volatile u32 *)info.ram_physical)[lane] !=
            0x3501U + lane * 3U) {
            fail("d2h-result", card, lane);
            goto done;
        }
```

`TU_MANAGED_BLOCK_BYTES` 定义整块 64 KiB 的转移范围，DMA 单段与 GPU leaf 尺寸不能混用。失败回滚维持可追踪的 backing 与 residency，只有新侧数据完整可见、权限核对成功才发布映射。

```c
    for (u32 page = 1; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE;
         ++page) {
        volatile u32 *word = (volatile u32 *)(info.ram_physical +
                                              (u64)page * PAGE_SIZE);
        if (word[0] != (0x35000000U | (card << 16) | page) ||
            word[1023] != (0x35ff0000U | (card << 8) | page)) {
            fail("unmigrated-pages", card, page);
            goto done;
        }
    }
    result = 0;
done:
    if (mapped)
        tu_bo_map_release(mapped);
    if (cleanup() != 0)
        result = -1;
    return result;
}

int tu_test_unit35(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (run_card(card) != 0)
            return -1;
    tu_puts("TU U35 CHECK lease=1 h2d=1 resume=1 d2h=1 rollback=1 cards=");
    tu_print_dec(tu_device_count);
    tu_puts("\n");
    return 0;
}
```

程序让 Warp 0 先写 pre-fault 标记，再对 Managed 目标执行 LW、加一、SW；Warp 1 在等待期间写 peer 标记。固定用例确认提交时 CPU PTE 已失效、residency 为 GPU_LEASED、fault 前无成功 fence、peer 已推进、目标后写尚未发生。错误 token、foreign owner 和等待中 free 均被拒绝；正确服务后逐 lane 核对 GPU 写回，随后 CPU fault D2H 并核对 16 个 CPU 页与原哨兵。迟到的旧 token 查询返回 NOT_READY，不重复搬运。

U35 的单/六卡验收分别要求 `TU RUN PASS ... markers=36`，并核对 GPU lease、故障前未完成 fence、peer Warp 前进、真实 H2D/D2H 及 CPU 16 页回读。复现要绑定本轮源码、固件和 QEMU 指纹；U34 的预填 VRAM 重试结果不能替代这一轮迁移证据。[U36](../part-08-graphs/36-graph-capture.md) 在稳定的 BO/GPUVA、Stream 与所有权寿命上记录可重复工作的 Graph 模板，迁移页仍须遵守既有 lease 和 quiet 条件。
