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

#if TU_HAS_UNIT_25
bool tu_managed_owns_va(TuTask *owner, u64 context_handle,
                         u64 address, u64 bytes)
{
    if (!owner || !bytes || address > ~0ULL - bytes)
        return false;
    for (u32 i = 0; i < TU_MANAGED_CAPACITY; ++i) {
        const TuManagedObject *object = &tu_managed_objects[i];

        if (object->active && object->owner == owner &&
            object->context_handle == context_handle &&
            address < object->address + object->bytes &&
            object->address < address + bytes)
            return true;
    }
    return false;
}

bool tu_managed_owns_bo(TuTask *owner, u64 context_handle,
                         u64 bo_handle)
{
    if (!owner || !bo_handle)
        return false;
    for (u32 i = 0; i < TU_MANAGED_CAPACITY; ++i) {
        const TuManagedObject *object = &tu_managed_objects[i];

        if (object->active && object->owner == owner &&
            object->context_handle == context_handle &&
            object->bo_handle == bo_handle)
            return true;
    }
    return false;
}
#endif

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
