#include "gpu_vm.h"
#include <rvos/mmio.h>
#if TU_HAS_UNIT_26
#include "fence.h"
#endif
#if TU_HAS_UNIT_30
#include "stream.h"
#endif
#if TU_HAS_UNIT_23
#include "managed.h"
#endif
#if TU_IOMMU
#include "iommu.h"
#endif

#define TU_VM_PT_BYTES (17ULL * 65536ULL)
#define TU_VM_PAGE_BYTES (1ULL << TU_VM_PAGE_SHIFT)

typedef struct TuVmSpace {
    TuContext *context; /* Borrowed; BO/range refs hold it while mapped. */
    DmaBuffer bounce;
    u64 root;
    u32 device;
    u32 generation;
#if TU_HAS_UNIT_35
    u32 device_generation; /* Ring epoch, distinct from VM PTE generation. */
#endif
    bool allocated;
    bool enabled;
    bool configured;
    bool poisoned;
    bool unsafe;
#if TU_HAS_UNIT_17
    bool pool_touched; /* No generic Reset recovery for this Context. */
#endif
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
#if TU_HAS_UNIT_35
    u32 copy_refs;
#endif
#if TU_HAS_UNIT_38
    u32 graph_refs;
#endif
#if TU_HAS_UNIT_29
    bool module_private;
#endif
#if TU_HAS_UNIT_17
    TuPool *pool;
#endif
} TuVmMapping;

static TuVmSpace tu_vm_spaces[TU_VM_MAX_CONTEXTS];
static TuVmMapping tu_vm_mappings[TU_GPUVA_CAPACITY];
static u32 tu_vm_last_generation[TU_CARD_COUNT];
#if TU_HAS_UNIT_26
static u32 tu_vm_execution_holds[TU_VM_MAX_CONTEXTS];
#endif
#if TU_HAS_UNIT_25
/* One hart enters the private UAPI at a time; never put 64 records on its stack. */
static TuVmMapping tu_vm_bind_result[TU_GPUVA_CAPACITY];
static bool tu_vm_bind_new[TU_GPUVA_CAPACITY];
static TuVmSpace tu_vm_bind_shadow;
static TuVmSpace tu_vm_bind_retired;
static bool tu_vm_bind_busy;
typedef struct TuVmBindPending {
    TuBo *bo;
    TuGpuVaRange *range;
    u64 physical;
    bool active;
} TuVmBindPending;
static TuVmBindPending tu_vm_bind_pending[TU_VM_BIND_MAX_OPS];
#if TU_HAS_UNIT_26
typedef enum TuAsyncState {
    TU_ASYNC_NONE,
    TU_ASYNC_PREPARED,
    TU_ASYNC_WAIT_DEP,
    TU_ASYNC_COMMITTING,
} TuAsyncState;
typedef struct TuAsyncBind {
    TuTask *owner;
    TuContext *context;
    TuFence *input;
    TuFence *output;
    u64 context_handle;
    u32 owner_slot;
    u32 owner_generation;
    TuAsyncState state;
} TuAsyncBind;
static TuAsyncBind tu_vm_async;
#endif
#endif

#if TU_HAS_UNIT_26
bool tu_gpu_vm_bind_pending_for(TuTask *owner, u64 context_handle)
{
    return owner && tu_vm_async.state != TU_ASYNC_NONE &&
           tu_vm_async.owner == owner &&
           tu_vm_async.owner_slot == owner->slot &&
           tu_vm_async.owner_generation == owner->generation &&
           tu_vm_async.context_handle == context_handle;
}
#endif

static volatile u32 *tu_vm_regs(u32 device)
{
    return (volatile u32 *)tu_devices[device].bar[0].addr;
}

#if TU_HAS_UNIT_21
static u64 tu_vm_reg64(volatile u32 *regs, u32 low, u32 high)
{
    u32 first;
    u32 last;
    u32 value;

    do {
        first = regs[high / sizeof(u32)];
        value = regs[low / sizeof(u32)];
        last = regs[high / sizeof(u32)];
    } while (first != last);
    return ((u64)last << 32) | value;
}

int tu_gpu_vm_fault_query(TuTask *owner, u64 context_handle,
                          TuGpuFaultInfo *info)
{
    TuContext *context;
    volatile u32 *regs;
    int status;

    if (!info)
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    regs = tu_vm_regs(tu_context_device(context));
    if (!regs) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
    mmio_acquire();
    *info = (TuGpuFaultInfo) {
        .seqno = tu_vm_reg64(regs, GPGPU_REG_FAULT_SEQ_LO,
                             GPGPU_REG_FAULT_SEQ_HI),
        .completed_seqno = tu_vm_reg64(regs,
                                       GPGPU_REG_COMPLETED_SEQ_LO,
                                       GPGPU_REG_COMPLETED_SEQ_HI),
        .address = regs[TU_REG_VM_FAULT_VA / sizeof(u32)],
        .context = regs[TU_REG_VM_FAULT_CONTEXT / sizeof(u32)],
        .access = regs[TU_REG_VM_FAULT_ACCESS / sizeof(u32)],
        .reason = regs[TU_REG_VM_FAULT_REASON / sizeof(u32)],
        .error = regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)],
        .reset_generation =
            regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)],
    };
    status = TU_UAPI_OK;
    if (!(info->error & GPGPU_ERR_PAGE_FAULT) || !info->seqno)
        status = TU_UAPI_NOT_READY;
    else if (info->context != tu_context_slot(context) ||
             !info->access ||
             info->access & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W |
                              TU_VM_ACCESS_X) ||
             info->reason < TU_VM_REASON_MISSING ||
             info->reason > TU_VM_REASON_MANAGED)
        status = TU_UAPI_EXECUTION;
    tu_context_put(context);
    return status;
}
#endif

#if TU_HAS_UNIT_22
int tu_gpu_vm_wait_query(TuTask *owner, u64 context_handle,
                         TuGpuWaitInfo *info)
{
    TuContext *context;
    volatile u32 *regs;
    u32 first, last;
    int status;

    if (!info)
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    regs = tu_vm_regs(tu_context_device(context));
    if (!regs) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
    first = regs[TU_REG_VM_WAIT_TOKEN / sizeof(u32)];
    if (!first ||
        regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] != TU_VM_WAITING) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
    mmio_acquire();
    *info = (TuGpuWaitInfo){
        .seqno = tu_vm_reg64(regs, TU_REG_VM_WAIT_SEQ_LO,
                             TU_REG_VM_WAIT_SEQ_HI),
        .reset_generation =
            regs[TU_REG_VM_WAIT_GENERATION / sizeof(u32)],
        .token = first,
        .context = regs[TU_REG_VM_WAIT_CONTEXT / sizeof(u32)],
        .address = regs[TU_REG_VM_WAIT_VA / sizeof(u32)],
        .page = regs[TU_REG_VM_WAIT_PAGE / sizeof(u32)],
        .access = regs[TU_REG_VM_WAIT_ACCESS / sizeof(u32)],
    };
    mmio_acquire();
    last = regs[TU_REG_VM_WAIT_TOKEN / sizeof(u32)];
    if (first != last ||
        regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] != TU_VM_WAITING)
        status = TU_UAPI_NOT_READY;
    else if (info->context != tu_context_slot(context) ||
             info->reset_generation !=
                 regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] ||
             (u32)(info->seqno >> 32) != info->reset_generation ||
             info->page !=
                 (info->address & ~((1U << TU_VM_PAGE_SHIFT) - 1U)) ||
             (info->access != TU_VM_ACCESS_R &&
              info->access != TU_VM_ACCESS_W))
        status = TU_UAPI_STALE;
    else
        status = TU_UAPI_OK;
    tu_context_put(context);
    return status;
}

static int tu_gpu_vm_wait_control(TuTask *owner, u64 context_handle,
                                   const TuGpuWaitInfo *info, bool abort)
{
    TuGpuWaitInfo current;
    TuContext *context;
    volatile u32 *regs;
    int status;

    if (!info || !info->token)
        return TU_UAPI_INVALID;
    status = tu_gpu_vm_wait_query(owner, context_handle, &current);
    if (status != TU_UAPI_OK)
        return status;
    if (current.token != info->token || current.seqno != info->seqno ||
        current.reset_generation != info->reset_generation ||
        current.context != info->context ||
        current.page != info->page || current.address != info->address ||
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
    if (!abort)
        regs[TU_REG_VM_WAIT_INVALIDATE / sizeof(u32)] = info->token;
    mmio_release();
    regs[(abort ? TU_REG_VM_WAIT_ABORT : TU_REG_VM_WAIT_RESUME) /
         sizeof(u32)] = info->token;
    mmio_mb();
    tu_context_put(context);
    return TU_UAPI_OK;
}

int tu_gpu_vm_wait_resume(TuTask *owner, u64 context_handle,
                          const TuGpuWaitInfo *info)
{
    return tu_gpu_vm_wait_control(owner, context_handle, info, false);
}

int tu_gpu_vm_wait_abort(TuTask *owner, u64 context_handle,
                         const TuGpuWaitInfo *info)
{
    return tu_gpu_vm_wait_control(owner, context_handle, info, true);
}
#endif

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

static int tu_vm_dma_page(TuVmSpace *space, u64 offset, bool from_vram,
                          bool recover)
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
    if (!recover ||
#if TU_HAS_UNIT_35
        tu_ring_recover(ring) != 0)
#else
        tu_ring_init(ring, &tu_devices[space->device],
                     TU_RING_OFFSET, TU_RING_ENTRIES) != 0)
#endif
        space->unsafe = true;
    return TU_UAPI_EXECUTION;
}

static int tu_vm_reserve(TuVmSpace *space, TuContext *context)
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
#if TU_HAS_UNIT_35
    space->device_generation = ring->generation;
#endif
    return TU_UAPI_OK;
}

static int tu_vm_initialize(TuVmSpace *space, bool recover)
{
    int status;

    if (!space->allocated || !space->bounce.cpu_addr)
        return TU_UAPI_INVALID;
    memset(space->bounce.cpu_addr, 0, TU_DMA_PAGE_BYTES);
    for (u64 at = 0; at < TU_VM_PT_BYTES; at += TU_DMA_PAGE_BYTES) {
        status = tu_vm_dma_page(space, space->root + at, false, recover);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}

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
                              u64 physical, u32 permissions, bool install,
                              bool recover)
{
    u64 end = address + bytes;

    for (u64 va = address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 next = ((va >> 24) + 1U) << 24;
        int status = tu_vm_dma_page(space, table, true, recover);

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

static int tu_vm_write_tables(TuVmSpace *space, u64 address, u64 bytes,
                              u64 physical, u32 permissions, bool install,
                              bool recover)
{
    u64 end = address + bytes;

    for (u64 va = address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 next = ((va >> 24) + 1U) << 24;
        int status = tu_vm_dma_page(space, table, true, recover);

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
        status = tu_vm_dma_page(space, table, false, recover);
        if (status != TU_UAPI_OK)
            return status;
        va = next;
    }
    if (!install)
        return TU_UAPI_OK;
    if (tu_vm_dma_page(space, space->root, true, recover) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    for (u64 va = address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u8 *at = (u8 *)space->bounce.cpu_addr + l1 * sizeof(u64);
        u64 entry = (space->root + TU_VM_TABLE_ALIGN * (1U + l1)) |
                    TU_VM_PTE_VALID;

        tu_vm_store_le64(at, entry);
        va = ((va >> 24) + 1U) << 24;
    }
    return tu_vm_dma_page(space, space->root, false, recover);
}

static void tu_vm_release_mapping(TuVmMapping *mapping)
{
#if TU_HAS_UNIT_35
    if (mapping->copy_refs)
        panic("tutorial VM mapping Copy reference still live");
#endif
#if TU_HAS_UNIT_38
    if (mapping->graph_refs)
        panic("tutorial VM mapping Graph reference still live");
#endif
    tu_bo_map_release(mapping->bo);
    tu_gpuva_map_release(mapping->range);
    *mapping = (TuVmMapping){0};
}

#if TU_HAS_UNIT_35
int tu_gpu_vm_copy_endpoint_acquire(TuTask *owner, TuContext *context,
                                     u64 address, u64 bytes, u32 access,
                                     TuVmCopyEndpoint *endpoint)
{
    TuVmSpace *space;

    if (!owner || !context || !endpoint || !bytes ||
        address < TU_VM_PAGE_BYTES || address >= 0x100000000ULL ||
        bytes > 0x100000000ULL - address ||
        (access != TU_VM_ACCESS_R && access != TU_VM_ACCESS_W))
        return TU_UAPI_INVALID;
    *endpoint = (TuVmCopyEndpoint){0};
    space = &tu_vm_spaces[tu_context_slot(context)];
    if (!space->allocated || !space->configured || !space->enabled ||
        space->context != context || space->unsafe || space->poisoned)
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        TuVmMapping *mapping = &tu_vm_mappings[i];
        u64 offset;
        int status;

        if (!mapping->active || mapping->context != context ||
            address < mapping->address ||
            address - mapping->address >= mapping->bytes)
            continue;
        if (mapping->owner_slot != owner->slot ||
            mapping->owner_generation != owner->generation)
            return TU_UAPI_STALE;
        offset = address - mapping->address;
        if (bytes > mapping->bytes - offset ||
            !(mapping->permissions & access))
            return TU_UAPI_INVALID;
        if (mapping->module_private)
            return TU_UAPI_BUSY;
#if TU_HAS_UNIT_17
        if (mapping->pool) {
            status = tu_pool_span_check(mapping->pool, context,
                                          address - mapping->address,
                                          bytes);
            if (status != TU_UAPI_OK)
                return status;
        }
#endif
        if (mapping->copy_refs == ~0U)
            return TU_UAPI_NO_MEMORY;
        status = tu_bo_copy_acquire_mapped(owner, context, mapping->bo,
                                           mapping->physical + offset,
                                           bytes, &endpoint->lease);
        if (status != TU_UAPI_OK)
            return status;
        ++mapping->copy_refs;
        endpoint->mapping = mapping;
        endpoint->address = address;
        endpoint->bytes = bytes;
        endpoint->physical = mapping->physical + offset;
        endpoint->active = true;
        return TU_UAPI_OK;
    }
    return TU_UAPI_INVALID;
}

void tu_gpu_vm_copy_endpoint_release(TuVmCopyEndpoint *endpoint)
{
    if (!endpoint || !endpoint->active || !endpoint->mapping ||
        !endpoint->mapping->copy_refs)
        panic("tutorial VM Copy endpoint reference underflow");
    --endpoint->mapping->copy_refs;
    tu_bo_copy_release(&endpoint->lease);
    *endpoint = (TuVmCopyEndpoint){0};
}

void tu_gpu_vm_copy_poison(TuContext *context)
{
    u32 slot = tu_context_slot(context);

    if (slot < TU_VM_MAX_CONTEXTS &&
        tu_vm_spaces[slot].context == context)
        tu_vm_spaces[slot].poisoned = true;
}
#endif

#if TU_HAS_UNIT_38
int tu_gpu_vm_graph_acquire(TuTask *owner, TuContext *context,
                            u64 address, TuVmMapping **token)
{
    if (!owner || !context || !token)
        return TU_UAPI_INVALID;
    *token = NULL;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        TuVmMapping *mapping = &tu_vm_mappings[i];

        if (!mapping->active || mapping->context != context ||
            address < mapping->address ||
            address - mapping->address >= mapping->bytes)
            continue;
        if (mapping->owner_slot != owner->slot ||
            mapping->owner_generation != owner->generation)
            return TU_UAPI_STALE;
        if (mapping->module_private || mapping->pool)
            return TU_UAPI_NOT_SUPPORTED;
        if (mapping->graph_refs == ~0U)
            return TU_UAPI_NO_MEMORY;
        ++mapping->graph_refs;
        *token = mapping;
        return TU_UAPI_OK;
    }
    return TU_UAPI_NOT_READY;
}

void tu_gpu_vm_graph_release(TuVmMapping *mapping)
{
    if (!mapping || !mapping->active || !mapping->graph_refs)
        panic("tutorial VM Graph reference underflow");
    --mapping->graph_refs;
}
#endif

#if TU_HAS_UNIT_17
bool tu_gpu_vm_external_busy(TuContext *context)
{
    u32 slot = tu_context_slot(context);

    if (slot >= TU_VM_MAX_CONTEXTS)
        return true;
#if TU_HAS_UNIT_26
    return tu_vm_execution_holds[slot] != 0;
#else
    /* Before Async VM_BIND there is no external VM-hold producer. */
    return false;
#endif
}
#endif

#if TU_HAS_UNIT_26
static int tu_gpu_vm_hold_begin_inner(TuContext *context,
                                      bool allow_unmapped_copy)
{
    u32 slot = tu_context_slot(context);
    TuVmSpace *space;

    if (slot >= TU_VM_MAX_CONTEXTS)
        return TU_UAPI_INVALID;
    space = &tu_vm_spaces[slot];
    if (space->unsafe || space->poisoned || tu_vm_bind_busy ||
        (space->allocated &&
         (space->context != context || !space->enabled)) ||
        (!space->allocated &&
         (!allow_unmapped_copy ||
          (space->context && space->context != context))))
        return TU_UAPI_BUSY;
    if (tu_vm_execution_holds[slot] == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++tu_vm_execution_holds[slot];
    return TU_UAPI_OK;
}

int tu_gpu_vm_hold_begin(TuContext *context)
{
    return tu_gpu_vm_hold_begin_inner(context, false);
}

#if TU_HAS_UNIT_33
int tu_gpu_vm_copy_hold_begin(TuContext *context)
{
    return tu_gpu_vm_hold_begin_inner(context, true);
}
#endif

void tu_gpu_vm_hold_end(TuContext *context)
{
    u32 slot = tu_context_slot(context);

    if (slot >= TU_VM_MAX_CONTEXTS || !tu_vm_execution_holds[slot])
        panic("tutorial GPUVM execution hold underflow");
    --tu_vm_execution_holds[slot];
}
#endif

#if TU_HAS_UNIT_25
static int tu_vm_bind_publish(TuVmSpace *space)
{
    volatile u32 *regs = tu_vm_regs(space->device);
    u32 slot = tu_context_slot(space->context);
    u32 serial;

    if (tu_vm_quiet(space) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    regs[TU_REG_VM_SELECT / sizeof(u32)] = slot;
    regs[TU_REG_VM_ROOT_LO / sizeof(u32)] = (u32)space->root;
    regs[TU_REG_VM_ROOT_HI / sizeof(u32)] = (u32)(space->root >> 32);
    regs[TU_REG_VM_GENERATION / sizeof(u32)] = space->generation;
    mmio_mb();
    if (regs[TU_REG_VM_SELECT / sizeof(u32)] != slot ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != (u32)space->root ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != (u32)(space->root >> 32) ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != space->generation ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
        return TU_UAPI_EXECUTION;
    serial = regs[TU_REG_VM_INVALIDATE / sizeof(u32)];
    if (serial == ~0U)
        return TU_UAPI_EXECUTION;
    regs[TU_REG_VM_INVALIDATE / sizeof(u32)] = TU_VM_INVALIDATE_CONTEXT;
    mmio_mb();
    if (regs[TU_REG_VM_INVALIDATE / sizeof(u32)] != serial + 1U ||
        regs[TU_REG_VM_SELECT / sizeof(u32)] != slot ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != (u32)space->root ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != (u32)(space->root >> 32) ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != space->generation ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
        return TU_UAPI_EXECUTION;
    regs[TU_REG_VM_CONTROL / sizeof(u32)] = TU_VM_CONTROL_ENABLE;
    mmio_mb();
    if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != TU_VM_CONTROL_ENABLE ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != space->generation)
        return TU_UAPI_EXECUTION;
    space->enabled = space->configured = true;
    return TU_UAPI_OK;
}

static int tu_vm_bind_syntax(const TuVmBindOp *ops, u32 count)
{
    for (u32 opno = 0; opno < count; ++opno) {
        const TuVmBindOp *op = &ops[opno];
        u32 valid = TU_VM_ACCESS_R | TU_VM_ACCESS_W | TU_VM_ACCESS_X;

        if (op->reserved || !tu_vm_valid_range(op->address, op->bytes) ||
            (op->permissions & ~valid))
            return TU_UAPI_INVALID;
        for (u32 prior = 0; prior < opno; ++prior) {
            u64 first = ops[prior].address;
            u64 last = first + ops[prior].bytes;

            if (op->address < last && first < op->address + op->bytes)
                return TU_UAPI_INVALID;
        }
        if (op->operation == TU_VM_BIND_MAP) {
            if (!op->permissions || !op->bo_handle)
                return TU_UAPI_INVALID;
        } else if (op->operation == TU_VM_BIND_UNMAP) {
            if (op->permissions || op->bo_handle || op->bo_offset)
                return TU_UAPI_INVALID;
        } else if (op->operation == TU_VM_BIND_PROTECT) {
            if (!op->permissions || op->bo_handle || op->bo_offset)
                return TU_UAPI_INVALID;
        } else {
            return TU_UAPI_INVALID;
        }
    }
    return TU_UAPI_OK;
}

static void tu_vm_bind_release_pending(void)
{
    for (u32 i = 0; i < TU_VM_BIND_MAX_OPS; ++i) {
        if (!tu_vm_bind_pending[i].active)
            continue;
        tu_bo_map_release(tu_vm_bind_pending[i].bo);
        tu_gpuva_map_release(tu_vm_bind_pending[i].range);
        tu_vm_bind_pending[i] = (TuVmBindPending){0};
    }
}

static int tu_vm_bind_prepare(TuTask *owner, u64 handle,
                              const TuVmBindOp *ops, u32 count,
                              TuContext *context)
{
    /* Validate referenced objects in caller order before changing the image. */
    for (u32 opno = 0; opno < count; ++opno) {
        const TuVmBindOp *op = &ops[opno];
        TuVmMapping *match = NULL;
        int status;

        if (op->operation == TU_VM_BIND_MAP) {
            TuVmBindPending *pending = &tu_vm_bind_pending[opno];

            if (tu_managed_owns_bo(owner, handle, op->bo_handle))
                return TU_UAPI_BUSY;
            status = tu_bo_map_acquire(owner, handle, op->bo_handle,
                                       op->bo_offset, op->bytes,
                                       &pending->bo, &pending->physical);
            if (status != TU_UAPI_OK)
                return status;
            status = tu_gpuva_map_acquire(owner, handle, op->address,
                                          op->bytes, &pending->range);
            if (status != TU_UAPI_OK) {
                tu_bo_map_release(pending->bo);
                *pending = (TuVmBindPending){0};
                return status;
            }
            pending->active = true;
            continue;
        }
        if (tu_managed_owns_va(owner, handle, op->address, op->bytes))
            return TU_UAPI_BUSY;
        for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
            TuVmMapping *entry = &tu_vm_mappings[i];

            if (entry->active && entry->context == context &&
                entry->address == op->address &&
                entry->bytes == op->bytes)
                match = entry;
        }
        if (!match)
            return TU_UAPI_INVALID;
#if TU_HAS_UNIT_29
        if (match->module_private)
            return TU_UAPI_BUSY;
#endif
#if TU_HAS_UNIT_38
        if (match->graph_refs)
            return TU_UAPI_BUSY;
#endif
#if TU_HAS_UNIT_17
        if (match->pool)
            return TU_UAPI_BUSY;
#endif
    }
    memcpy(tu_vm_bind_result, tu_vm_mappings, sizeof(tu_vm_mappings));
    /* The syntax pass rejects overlapping operations, so slot edits commute. */
    for (u32 opno = 0; opno < count; ++opno) {
        const TuVmBindOp *op = &ops[opno];

        if (op->operation != TU_VM_BIND_MAP) {
            for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
                TuVmMapping *entry = &tu_vm_bind_result[i];

                if (!entry->active || entry->context != context ||
                    entry->address != op->address ||
                    entry->bytes != op->bytes)
                    continue;
                if (op->operation == TU_VM_BIND_UNMAP)
                    entry->active = false;
                else
                    entry->permissions = op->permissions;
                break;
            }
        }
    }
    for (u32 opno = 0; opno < count; ++opno) {
        const TuVmBindOp *op = &ops[opno];

        if (op->operation != TU_VM_BIND_MAP)
            continue;
        for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
            TuVmMapping *entry = &tu_vm_bind_result[i];
            TuVmBindPending *pending = &tu_vm_bind_pending[opno];

            if (entry->active)
                continue;
            *entry = (TuVmMapping){context, pending->bo, pending->range,
                                    op->address, op->bytes,
                                    pending->physical, op->permissions,
                                    owner->slot, owner->generation, true};
            tu_vm_bind_new[i] = true;
            *pending = (TuVmBindPending){0};
            break;
        }
        if (tu_vm_bind_pending[opno].active)
            return TU_UAPI_NO_MEMORY;
    }
    return TU_UAPI_OK;
}

/* Read the live root at commit time: a WAIT fault may have changed a Managed
 * leaf after async prepare.  Only canonical leaves may enter the shadow. */
static u64 tu_vm_managed_leaf(u64 physical);

static int tu_vm_bind_copy_existing(TuVmSpace *old, TuVmSpace *shadow,
                                     const TuVmMapping *prior,
                                     const TuVmMapping *result, bool recover)
{
    u64 end = result->address + result->bytes;

    if (!prior->active || prior->context != result->context ||
        prior->bo != result->bo || prior->range != result->range ||
        prior->address != result->address || prior->bytes != result->bytes ||
        prior->physical != result->physical ||
        prior->owner_slot != result->owner_slot ||
        prior->owner_generation != result->owner_generation)
        return TU_UAPI_EXECUTION;
    for (u64 va = result->address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u64 old_table = old->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 new_table = shadow->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 next = ((va >> 24) + 1U) << 24;
        u8 *at;
        int status = tu_vm_dma_page(old, old->root, true, recover);

        if (status != TU_UAPI_OK)
            return status;
        at = (u8 *)old->bounce.cpu_addr + l1 * sizeof(u64);
        if (tu_vm_load_le64(at) != (old_table | TU_VM_PTE_VALID))
            return TU_UAPI_EXECUTION;
        status = tu_vm_dma_page(old, old_table, true, recover);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_vm_dma_page(shadow, new_table, true, recover);
        if (status != TU_UAPI_OK)
            return status;
        if (next > end)
            next = end;
        for (u64 page = va; page < next; page += TU_VM_PAGE_BYTES) {
            u32 l2 = ((u32)page >> TU_VM_PAGE_SHIFT) & 0xffU;
            u64 physical = prior->physical + page - prior->address;
            u64 previous = tu_vm_load_le64((u8 *)old->bounce.cpu_addr +
                                           l2 * sizeof(u64));
            u64 wanted;

            at = (u8 *)shadow->bounce.cpu_addr + l2 * sizeof(u64);
            if (tu_vm_load_le64(at) != 0)
                return TU_UAPI_EXECUTION;
            if (previous == tu_vm_leaf(physical, prior->permissions))
                wanted = tu_vm_leaf(physical, result->permissions);
            else if (previous == tu_vm_managed_leaf(physical))
                wanted = tu_vm_managed_leaf(physical);
            else
                return TU_UAPI_EXECUTION;
            tu_vm_store_le64(at, wanted);
        }
        status = tu_vm_dma_page(shadow, new_table, false, recover);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_vm_dma_page(shadow, shadow->root, true, recover);
        if (status != TU_UAPI_OK)
            return status;
        at = (u8 *)shadow->bounce.cpu_addr + l1 * sizeof(u64);
        if (tu_vm_load_le64(at) != 0 &&
            tu_vm_load_le64(at) != (new_table | TU_VM_PTE_VALID))
            return TU_UAPI_EXECUTION;
        tu_vm_store_le64(at, new_table | TU_VM_PTE_VALID);
        status = tu_vm_dma_page(shadow, shadow->root, false, recover);
        if (status != TU_UAPI_OK)
            return status;
        va = next;
    }
    return TU_UAPI_OK;
}

static int tu_vm_bind_execute(TuTask *owner, u64 context_handle,
                              TuContext *context, bool reserved)
{
    TuVmSpace *old = &tu_vm_spaces[tu_context_slot(context)];
    TuVmSpace *shadow = &tu_vm_bind_shadow;
    bool updating = false;
    bool existing = false;
#if TU_HAS_UNIT_17
    bool recover = !shadow->pool_touched;
#else
    bool recover = true;
#endif
    int status;

    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_bind_result[i].active &&
            tu_vm_bind_result[i].context == context && !tu_vm_bind_new[i])
            existing = true;
    status = tu_vm_quiet(shadow);
    if (status == TU_UAPI_OK && existing && old->allocated)
        status = tu_vm_quiet(old);
    if (status != TU_UAPI_OK) {
#if TU_HAS_UNIT_26
        if (reserved && shadow->allocated) {
            if (tu_bo_backing_free(shadow->device, shadow->root,
                                    TU_VM_PT_BYTES) != TU_UAPI_OK)
                panic("tutorial unused shadow release failed");
            dma_free_pages(&shadow->bounce);
        }
#else
        (void)reserved;
#endif
        goto rollback;
    }
    if (!reserved) {
        status = tu_vm_reserve(shadow, context);
        if (status != TU_UAPI_OK && !shadow->allocated)
            goto rollback;
        if (status != TU_UAPI_OK)
            goto failed_update;
    }
    status = tu_vm_initialize(shadow, recover);
    if (status != TU_UAPI_OK)
        goto failed_update;
    if (existing && (!old->allocated || !old->enabled ||
                     !old->configured || old->context != context ||
                     old->unsafe || old->poisoned)) {
        status = TU_UAPI_EXECUTION;
        goto failed_update;
    }
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        TuVmMapping *mapping = &tu_vm_bind_result[i];

        if (!mapping->active || mapping->context != context)
            continue;
        status = tu_vm_bind_new[i] ?
            tu_vm_write_tables(shadow, mapping->address,
                                mapping->bytes, mapping->physical,
                                mapping->permissions, true, recover) :
            tu_vm_bind_copy_existing(old, shadow, &tu_vm_mappings[i],
                                      mapping, recover);
        if (status != TU_UAPI_OK)
            goto failed_update;
    }
    /* A reset during DMA makes the original owner epoch unusable. */
    {
        TuContext *current;

        status = tu_context_acquire(owner, context_handle, &current);
        if (status != TU_UAPI_OK)
            goto failed_update;
        tu_context_put(current);
    }
    status = tu_vm_disable(shadow);
    if (status != TU_UAPI_OK)
        goto failed_update;
    updating = true;
    status = tu_vm_bind_publish(shadow);
    if (status != TU_UAPI_OK)
        goto failed_update;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
#if TU_HAS_UNIT_26
        if (!tu_vm_bind_new[i] &&
            (!tu_vm_mappings[i].active ||
             tu_vm_mappings[i].context != context))
            continue; /* Other Tasks can retire their own Context meanwhile. */
#endif
        if (tu_vm_mappings[i].active &&
            (!tu_vm_bind_result[i].active || tu_vm_bind_new[i]))
            tu_vm_release_mapping(&tu_vm_mappings[i]);
        tu_vm_mappings[i] = tu_vm_bind_result[i];
    }
    {
        TuVmSpace replaced = *old;

        *old = *shadow;
        *shadow = (TuVmSpace){0};
        if (replaced.allocated) {
            /* Both roots are now quiet; old PTE storage owns no live map. */
            if (tu_bo_backing_free(replaced.device, replaced.root,
                                    TU_VM_PT_BYTES) != TU_UAPI_OK) {
                tu_vm_bind_retired = replaced;
                old->unsafe = true;
                status = TU_UAPI_EXECUTION;
            } else {
                dma_free_pages(&replaced.bounce);
            }
        }
    }
    tu_vm_bind_busy = status != TU_UAPI_OK;
    return status;

failed_update:
    old->poisoned = true;
    if (shadow->allocated) {
        if (tu_vm_disable(shadow) != TU_UAPI_OK ||
            tu_vm_quiet(shadow) != TU_UAPI_OK)
            shadow->unsafe = true;
    }
    if (shadow->unsafe) {
        /* Keep shadow PT, bounce, and provisional refs in static storage. */
        old->unsafe = true;
        return TU_UAPI_EXECUTION;
    }
    if (shadow->allocated) {
        if (tu_bo_backing_free(shadow->device, shadow->root,
                                TU_VM_PT_BYTES) != TU_UAPI_OK) {
            old->unsafe = true;
            return TU_UAPI_EXECUTION;
        }
        dma_free_pages(&shadow->bounce);
        *shadow = (TuVmSpace){0};
    }
    if (updating && old->allocated &&
        tu_vm_disable(old) != TU_UAPI_OK) {
        old->unsafe = true;
        return TU_UAPI_EXECUTION;
    }
rollback:
    tu_vm_bind_release_pending();
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_bind_new[i])
            tu_vm_release_mapping(&tu_vm_bind_result[i]);
    *shadow = (TuVmSpace){0};
    tu_vm_bind_busy = false;
    return status;
}

int tu_gpu_vm_bind(TuTask *owner, u64 context_handle,
                   const TuVmBindOp *ops, u32 count)
{
    TuContext *context;
    TuVmSpace *old;
    int status;

    if (!owner || !ops || !count || count > TU_VM_BIND_MAX_OPS)
        return TU_UAPI_INVALID;
    status = tu_vm_bind_syntax(ops, count);
    if (status != TU_UAPI_OK)
        return status;
    if (tu_vm_bind_busy)
        return TU_UAPI_BUSY;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_external_busy(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    old = &tu_vm_spaces[tu_context_slot(context)];
    if (old->unsafe || old->poisoned ||
        (old->allocated && old->context != context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#if TU_HAS_UNIT_30
    if (tu_stream_device_busy(tu_context_device(context))) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    tu_vm_bind_busy = true;
    memset(tu_vm_bind_new, 0, sizeof(tu_vm_bind_new));
    memset(tu_vm_bind_pending, 0, sizeof(tu_vm_bind_pending));
    status = tu_vm_bind_prepare(owner, context_handle, ops, count, context);
    if (status != TU_UAPI_OK) {
        tu_vm_bind_release_pending();
        for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
            if (tu_vm_bind_new[i])
                tu_vm_release_mapping(&tu_vm_bind_result[i]);
        tu_vm_bind_busy = false;
        tu_context_put(context);
        return status;
    }
    tu_vm_bind_shadow = (TuVmSpace){.context = context,
                                   .device = tu_context_device(context)};
#if TU_HAS_UNIT_17
    tu_vm_bind_shadow.pool_touched = old->pool_touched;
#endif
    status = tu_vm_bind_execute(owner, context_handle, context, false);
    tu_context_put(context);
    return status;
}

#if TU_HAS_UNIT_26
static void tu_vm_async_discard(int result, bool armed)
{
    TuAsyncBind pending = tu_vm_async;
    TuVmSpace *shadow = &tu_vm_bind_shadow;

    if (shadow->allocated) {
        /* Accept did not submit DMA: no old device state needs disabling. */
        if (tu_bo_backing_free(shadow->device, shadow->root,
                                TU_VM_PT_BYTES) != TU_UAPI_OK)
            panic("tutorial unused async PT release failed");
        dma_free_pages(&shadow->bounce);
    }
    tu_vm_bind_release_pending();
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_bind_new[i])
            tu_vm_release_mapping(&tu_vm_bind_result[i]);
    if (pending.input)
        tu_fence_input_put(pending.input);
    if (armed)
        tu_fence_finish(pending.output, result);
    else
        tu_fence_abort_reserved(pending.output);
    *shadow = (TuVmSpace){0};
    tu_vm_async = (TuAsyncBind){0};
    tu_vm_bind_busy = false;
}

int tu_gpu_vm_async_prepare(TuTask *owner, u64 context_handle,
                            const TuVmBindOp *ops, u32 count,
                            u64 input_handle, TuFence **output,
                            u64 *out_handle)
{
    TuContext *context;
    TuFence *input = NULL;
    TuFence *ticket;
    TuVmSpace *old;
    int status;

    if (!owner || !ops || !output || !out_handle || !count ||
        count > TU_VM_BIND_MAX_OPS)
        return TU_UAPI_INVALID;
    status = tu_vm_bind_syntax(ops, count);
    if (status != TU_UAPI_OK)
        return status;
    if (tu_vm_bind_busy)
        return TU_UAPI_BUSY;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    old = &tu_vm_spaces[tu_context_slot(context)];
    if (old->unsafe || old->poisoned ||
        (old->allocated && old->context != context)) {
        status = TU_UAPI_BUSY;
        goto put_context;
    }
    if (input_handle) {
        status = tu_fence_input_acquire(owner, input_handle, context,
                                        &input);
        if (status != TU_UAPI_OK)
            goto put_context;
    }
#if TU_HAS_UNIT_30
    if (tu_stream_device_busy(tu_context_device(context))) {
        if (input)
            tu_fence_input_put(input);
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    tu_vm_bind_busy = true;
    memset(tu_vm_bind_new, 0, sizeof(tu_vm_bind_new));
    memset(tu_vm_bind_pending, 0, sizeof(tu_vm_bind_pending));
    status = tu_vm_bind_prepare(owner, context_handle, ops, count, context);
    if (status != TU_UAPI_OK)
        goto release_prepared;
    tu_vm_bind_shadow = (TuVmSpace){.context = context,
                                   .device = tu_context_device(context)};
#if TU_HAS_UNIT_17
    tu_vm_bind_shadow.pool_touched = old->pool_touched;
#endif
    status = tu_vm_reserve(&tu_vm_bind_shadow, context);
    if (status != TU_UAPI_OK)
        goto release_prepared;
    status = tu_fence_reserve_adopt(owner, context, &ticket, out_handle);
    if (status != TU_UAPI_OK)
        goto release_prepared;
    tu_vm_async = (TuAsyncBind){.owner = owner, .context = context,
                                .input = input, .output = ticket,
                                .context_handle = context_handle,
                                .owner_slot = owner->slot,
                                .owner_generation = owner->generation,
                                .state = TU_ASYNC_PREPARED};
    *output = ticket;
    return TU_UAPI_OK;

release_prepared:
    if (tu_vm_bind_shadow.allocated) {
        if (tu_bo_backing_free(tu_vm_bind_shadow.device,
                                tu_vm_bind_shadow.root,
                                TU_VM_PT_BYTES) != TU_UAPI_OK)
            panic("tutorial async prepare PT release failed");
        dma_free_pages(&tu_vm_bind_shadow.bounce);
    }
    tu_vm_bind_release_pending();
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_bind_new[i])
            tu_vm_release_mapping(&tu_vm_bind_result[i]);
    tu_vm_bind_shadow = (TuVmSpace){0};
    tu_vm_bind_busy = false;
    if (input)
        tu_fence_input_put(input);
put_context:
    tu_context_put(context);
    return status;
}

void tu_gpu_vm_async_arm(TuFence *output)
{
    if (tu_vm_async.state != TU_ASYNC_PREPARED ||
        tu_vm_async.output != output)
        panic("tutorial async arm state");
    tu_fence_arm_bind(output);
    tu_vm_async.state = TU_ASYNC_WAIT_DEP;
}

void tu_gpu_vm_async_rollback(TuFence *output)
{
    if (tu_vm_async.state != TU_ASYNC_PREPARED ||
        tu_vm_async.output != output)
        panic("tutorial async copyout rollback state");
    tu_vm_async_discard(TU_UAPI_FAULT, false);
}

int tu_gpu_vm_async_progress(void)
{
    TuAsyncBind *pending = &tu_vm_async;
    TuContext *current;
    int status;

    if (pending->state != TU_ASYNC_WAIT_DEP)
        return TU_UAPI_OK;
    if (pending->input &&
        tu_fence_state(pending->input) == TU_FENCE_PENDING)
        return TU_UAPI_OK;
    if (pending->input &&
        tu_fence_state(pending->input) == TU_FENCE_FAILED) {
        tu_vm_async_discard(tu_fence_result(pending->input), true);
        return TU_UAPI_OK;
    }
    if (tu_gpu_vm_external_busy(pending->context))
        return TU_UAPI_OK;
#if TU_HAS_UNIT_30
    if (tu_stream_device_busy(tu_context_device(pending->context)))
        return TU_UAPI_OK;
#endif
    status = tu_context_acquire(pending->owner,
                                pending->context_handle, &current);
    if (status != TU_UAPI_OK) {
        tu_vm_async_discard(status, true);
        return TU_UAPI_OK;
    }
    tu_context_put(current);
    pending->state = TU_ASYNC_COMMITTING;
    status = tu_vm_bind_execute(pending->owner, pending->context_handle,
                                pending->context, true);
    if (pending->input)
        tu_fence_input_put(pending->input);
    pending->input = NULL;
    tu_fence_finish(pending->output, status);
    if (tu_vm_bind_busy) {
        /* Poison/unsafe or retained old PT: keep the static owner record. */
        return TU_UAPI_EXECUTION;
    }
    tu_vm_async = (TuAsyncBind){0};
    return TU_UAPI_OK;
}

int tu_gpu_vm_async_cancel_owner(TuTask *owner)
{
    if (!owner || tu_vm_async.state == TU_ASYNC_NONE ||
        tu_vm_async.owner_slot != owner->slot ||
        tu_vm_async.owner_generation != owner->generation)
        return TU_UAPI_OK;
    if (tu_vm_async.state != TU_ASYNC_WAIT_DEP)
        return TU_UAPI_EXECUTION;
    tu_vm_async_discard(TU_UAPI_EXECUTION, true);
    return TU_UAPI_OK;
}
#endif
#endif

static int tu_gpu_vm_map_inner(TuTask *owner, u64 context_handle,
                                u64 address, u64 bo_handle, u64 bo_offset,
                                u64 bytes, u32 permissions,
                                bool module_private, void *pool_token)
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
    bool recover = !module_private && !pool_token;
    int status;

    if (!tu_vm_valid_range(address, bytes) || !permissions ||
        (permissions & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W |
                         TU_VM_ACCESS_X)))
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_25
    if (tu_managed_owns_bo(owner, context_handle, bo_handle))
        return TU_UAPI_BUSY;
#endif
#if TU_HAS_UNIT_26
    if (tu_vm_bind_busy)
        return TU_UAPI_BUSY;
#endif
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_external_busy(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    slot = tu_context_slot(context);
    if (slot >= TU_VM_MAX_CONTEXTS) {
        tu_context_put(context);
        return TU_UAPI_EXECUTION;
    }
    space = &tu_vm_spaces[slot];
#if TU_HAS_UNIT_17
    recover = recover && !space->pool_touched;
#endif
    if (space->unsafe || space->poisoned ||
        (space->allocated && space->context != context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#if TU_HAS_UNIT_30
    if (!module_private &&
        tu_stream_device_busy(tu_context_device(context))) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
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
#if TU_HAS_UNIT_17
    status = pool_token ?
        tu_bo_pool_map_acquire(owner, context_handle, bo_handle,
                               bo_offset, bytes, pool_token, &bo, &physical) :
        tu_bo_map_acquire(owner, context_handle, bo_handle,
                           bo_offset, bytes, &bo, &physical);
#else
    status = tu_bo_map_acquire(owner, context_handle, bo_handle,
                               bo_offset, bytes, &bo, &physical);
#endif
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
#if TU_HAS_UNIT_17
    status = pool_token ?
        tu_gpuva_pool_map_acquire(owner, context_handle, address,
                                  bytes, pool_token, &range) :
        tu_gpuva_map_acquire(owner, context_handle, address,
                              bytes, &range);
#else
    status = tu_gpuva_map_acquire(owner, context_handle, address,
                                   bytes, &range);
#endif
    if (status != TU_UAPI_OK) {
        tu_bo_map_release(bo);
        tu_context_put(context);
        return status;
    }
#if TU_HAS_UNIT_17
    if (pool_token)
        space->pool_touched = true;
#endif
    if (!space->allocated) {
        space->context = context;
        space->device = tu_context_device(context);
    }
    if (tu_vm_quiet(space) != TU_UAPI_OK) {
        status = TU_UAPI_BUSY;
        goto release_new;
    }
    if (!space->allocated) {
        status = tu_vm_reserve(space, context);
        if (status == TU_UAPI_OK)
            status = tu_vm_initialize(space, recover);
        if (status != TU_UAPI_OK) {
            zero_failed = space->allocated;
            goto release_new;
        }
    }
    status = tu_vm_check_tables(space, address, bytes, physical,
                                permissions, true, recover);
    if (status == TU_UAPI_OK) {
        status = tu_vm_disable(space);
        if (status == TU_UAPI_OK)
            updating = true;
    }
    if (status == TU_UAPI_OK)
        status = tu_vm_write_tables(space, address, bytes, physical,
                                    permissions, true, recover);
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
#if TU_HAS_UNIT_29
    mapping->module_private = module_private;
#else
    (void)module_private;
#endif
#if TU_HAS_UNIT_17
    mapping->pool = pool_token;
#endif
    tu_context_put(context);
    return TU_UAPI_OK;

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
#if TU_HAS_UNIT_29
        mapping->module_private = module_private;
#endif
#if TU_HAS_UNIT_17
        mapping->pool = pool_token;
#endif
    } else {
        tu_bo_map_release(bo);
        tu_gpuva_map_release(range);
    }
    tu_context_put(context);
    return status;
}

int tu_gpu_vm_map(TuTask *owner, u64 context_handle, u64 address,
                  u64 bo_handle, u64 bo_offset, u64 bytes, u32 permissions)
{
    return tu_gpu_vm_map_inner(owner, context_handle, address, bo_handle,
                                bo_offset, bytes, permissions, false, NULL);
}

#if TU_HAS_UNIT_29
int tu_gpu_vm_module_map(TuTask *owner, u64 context_handle,
                         u64 address, u64 bo_handle, u64 bytes,
                         u32 permissions)
{
    return tu_gpu_vm_map_inner(owner, context_handle, address, bo_handle,
                                0, bytes, permissions, true, NULL);
}
#endif

#if TU_HAS_UNIT_17
int tu_gpu_vm_pool_map(TuTask *owner, u64 context_handle, u64 address,
                       u64 bo_handle, u64 bytes, TuPool *pool)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_gpu_vm_map_inner(owner, context_handle, address, bo_handle,
                                0, bytes, TU_VM_ACCESS_R | TU_VM_ACCESS_W,
                                false, pool);
}
#endif

static int tu_vm_quiet_or_recover(TuVmSpace *space)
{
    TuRing *ring = tu_bo_device_ring(space->device);
    int status = tu_vm_quiet(space);

#if TU_HAS_UNIT_17
    if (space->pool_touched)
        return status;
#endif

    if ((status == TU_UAPI_STALE || status == TU_UAPI_EXECUTION) && ring &&
#if TU_HAS_UNIT_35
        tu_ring_recover(ring) == 0)
#else
        tu_ring_init(ring, &tu_devices[space->device],
                     TU_RING_OFFSET, TU_RING_ENTRIES) == 0)
#endif
        status = tu_vm_quiet(space);
    return status;
}

#if TU_HAS_UNIT_35
/* An explicit Reset joined the old worker; its PTEs are no longer installed. */
static bool tu_vm_retired_generation_quiet(TuVmSpace *space)
{
    TuRing *ring = tu_bo_device_ring(space->device);
    volatile u32 *regs = tu_vm_regs(space->device);

    return ring && regs &&
           space->device_generation != ring->generation &&
           regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] ==
               ring->generation &&
           !regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] &&
           regs[GPGPU_REG_RING_HEAD / sizeof(u32)] ==
               regs[GPGPU_REG_RING_TAIL / sizeof(u32)] &&
           !(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
             GPGPU_STATUS_BUSY);
}
#endif

static int tu_gpu_vm_unmap_inner(TuTask *owner, u64 context_handle,
                                  u64 address, u64 bytes,
                                  bool module_private, void *pool_token)
{
    TuContext *context;
    TuVmMapping *mapping = NULL;
    TuVmSpace *space;
    bool recover = !module_private && !pool_token;
    int status;

    if (!tu_vm_valid_range(address, bytes))
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_26
    if (tu_vm_bind_busy)
        return TU_UAPI_BUSY;
#endif
    status = tu_context_resolve(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_external_busy(context)) {
        return TU_UAPI_BUSY;
    }
#endif
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        TuVmMapping *candidate = &tu_vm_mappings[i];

        if (candidate->active && candidate->context == context &&
            candidate->address == address && candidate->bytes == bytes) {
            mapping = candidate;
            break;
        }
    }
    if (!mapping) {
        return TU_UAPI_INVALID;
    }
#if TU_HAS_UNIT_25
    if (tu_managed_owns_va(owner, context_handle, address, bytes))
        return TU_UAPI_BUSY;
#endif
#if TU_HAS_UNIT_38
    if (mapping->graph_refs)
        return TU_UAPI_BUSY;
#endif
#if TU_HAS_UNIT_29
    if (mapping->module_private != module_private) {
        return TU_UAPI_BUSY;
    }
#else
    (void)module_private;
#endif
#if TU_HAS_UNIT_17
    if (mapping->pool != pool_token) {
        return TU_UAPI_BUSY;
    }
#else
    (void)pool_token;
#endif
    space = &tu_vm_spaces[tu_context_slot(context)];
#if TU_HAS_UNIT_17
    recover = recover && !space->pool_touched;
#endif
    if (!space->allocated || space->unsafe) {
        return TU_UAPI_EXECUTION;
    }
#if TU_HAS_UNIT_30
    if (!module_private &&
        tu_stream_device_busy(tu_context_device(context))) {
        return TU_UAPI_BUSY;
    }
#endif
#if TU_HAS_UNIT_35
    if (space->device_generation !=
        tu_bo_device_ring(space->device)->generation) {
        if (!tu_vm_retired_generation_quiet(space)) {
            return TU_UAPI_EXECUTION;
        }
        tu_vm_release_mapping(mapping);
        return TU_UAPI_OK;
    }
#endif
    status = (module_private || pool_token) ? tu_vm_quiet(space) :
                              tu_vm_quiet_or_recover(space);
    if (status != TU_UAPI_OK) {
        return (module_private || pool_token) ? status : TU_UAPI_EXECUTION;
    }
    {
        TuContext *current;
        int generation_status = tu_context_acquire(owner, context_handle,
                                                   &current);

        if (generation_status == TU_UAPI_STALE) {
            /* Old device generation: retire refs without touching old PTEs. */
            if (tu_vm_disable(space) != TU_UAPI_OK) {
                return TU_UAPI_EXECUTION;
            }
            tu_vm_release_mapping(mapping);
            return TU_UAPI_OK;
        }
        if (generation_status != TU_UAPI_OK) {
            return generation_status;
        }
        tu_context_put(current);
    }
    if (space->poisoned) {
        if (tu_vm_disable(space) != TU_UAPI_OK) {
            return TU_UAPI_EXECUTION;
        }
        tu_vm_release_mapping(mapping);
        return TU_UAPI_OK;
    }
    status = tu_vm_check_tables(space, address, bytes, mapping->physical,
                                mapping->permissions, false,
                                recover);
    if (status != TU_UAPI_OK) {
        return status;
    }
    status = tu_vm_disable(space);
    if (status == TU_UAPI_OK)
        status = tu_vm_write_tables(space, address, bytes,
                                    mapping->physical,
                                    mapping->permissions, false,
                                    recover);
    if (status == TU_UAPI_OK) {
        TuContext *current;
        int generation_status = tu_context_acquire(owner, context_handle,
                                                   &current);

        if (generation_status == TU_UAPI_STALE) {
            /* Reset made this old Context unusable; never re-enable it. */
            tu_vm_release_mapping(mapping);
            return TU_UAPI_OK;
        }
        if (generation_status != TU_UAPI_OK) {
            return generation_status;
        }
        tu_context_put(current);
        status = tu_vm_publish(space, address, bytes);
    }
    if (status != TU_UAPI_OK) {
        space->poisoned = true;
        if (tu_vm_disable(space) != TU_UAPI_OK)
            space->unsafe = true;
        return TU_UAPI_EXECUTION;
    }
    tu_vm_release_mapping(mapping);
    return TU_UAPI_OK;
}

int tu_gpu_vm_unmap(TuTask *owner, u64 context_handle,
                    u64 address, u64 bytes)
{
    return tu_gpu_vm_unmap_inner(owner, context_handle, address, bytes,
                                  false, NULL);
}

#if TU_HAS_UNIT_29
int tu_gpu_vm_module_unmap(TuTask *owner, u64 context_handle,
                           u64 address, u64 bytes)
{
    return tu_gpu_vm_unmap_inner(owner, context_handle, address, bytes,
                                  true, NULL);
}
#endif

#if TU_HAS_UNIT_17
int tu_gpu_vm_pool_unmap(TuTask *owner, u64 context_handle, u64 address,
                         u64 bytes, TuPool *pool)
{
    return pool ? tu_gpu_vm_unmap_inner(owner, context_handle, address,
                                        bytes, false, pool) : TU_UAPI_INVALID;
}

bool tu_gpu_vm_pool_retained(const TuPool *pool)
{
    if (!pool)
        return false;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_mappings[i].active && tu_vm_mappings[i].pool == pool)
            return true;
    return false;
}
#endif

#if TU_HAS_UNIT_19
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
#if TU_HAS_UNIT_22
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
#if TU_HAS_UNIT_29
            mapping->module_private ||
#endif
            mapping->pool) {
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

#if TU_HAS_UNIT_22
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
#if TU_HAS_UNIT_23
int tu_gpu_vm_fault_dma_page(TuTask *owner, u64 context_handle,
                              u64 guest_physical, u64 vram_physical,
                              const TuGpuWaitInfo *info)
{
    TuGpuWaitInfo current;
    TuContext *context;
    volatile u32 *regs;
    int status;
#if TU_IOMMU
    TuIommuMap *dma_mapping = NULL;
    u64 dma_iova;
#endif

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
#if TU_IOMMU
    /* WAIT_DMA_EXEC completes pci_dma_read inside its MMIO write. */
    if (tu_iommu_map(tu_context_device(context), guest_physical,
                     TU_VM_PAGE_BYTES, false, &dma_mapping, &dma_iova)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    status = TU_UAPI_OK;
    for (u64 offset = 0; offset < TU_VM_PAGE_BYTES;
         offset += TU_DMA_PAGE_BYTES) {
#if TU_IOMMU
        u64 guest = dma_iova + offset;
#else
        u64 guest = guest_physical + offset;
#endif
        u64 vram = vram_physical + offset;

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
#if TU_IOMMU
    mmio_acquire();
    if (tu_iommu_unmap(dma_mapping))
        tu_iommu_failstop("managed WAIT DMA unmap");
#endif
    tu_context_put(context);
    return status;
}
#endif
#endif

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
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_bind_pending_for(owner, context_handle)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    space = &tu_vm_spaces[tu_context_slot(context)];
    if (!space->allocated || !space->enabled || space->context != context ||
        space->unsafe || space->poisoned ||
        tu_gpu_vm_external_busy(context)
#if TU_HAS_UNIT_30
        || tu_stream_device_busy(space->device)
#endif
        ) {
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

    if (status != TU_UAPI_OK)
        return status;
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_bind_pending_for(owner, context_handle)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
#if TU_HAS_UNIT_38
    if (mapping->graph_refs) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    space = &tu_vm_spaces[tu_context_slot(context)];
    if (!space->allocated || !space->enabled || space->context != context ||
        space->unsafe || space->poisoned ||
        tu_gpu_vm_external_busy(context)
#if TU_HAS_UNIT_30
        || tu_stream_device_busy(space->device)
#endif
        ) {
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

int tu_gpu_vm_drop_context(TuContext *context)
{
    u32 slot = tu_context_slot(context);
    TuVmSpace *space;

    if (slot >= TU_VM_MAX_CONTEXTS)
        return TU_UAPI_INVALID;
    space = &tu_vm_spaces[slot];
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_external_busy(context))
        return TU_UAPI_BUSY;
#endif
    if (!space->allocated) {
#if TU_HAS_UNIT_25
        if (space->unsafe)
            return TU_UAPI_EXECUTION;
        /* A failed first shadow may poison a slot without owning a PT. */
        *space = (TuVmSpace){0};
#endif
        return TU_UAPI_OK;
    }
    if (space->context != context || space->unsafe)
        return TU_UAPI_EXECUTION;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_mappings[i].active &&
            tu_vm_mappings[i].context == context)
            return TU_UAPI_BUSY;
#if TU_HAS_UNIT_30
    if (tu_stream_device_busy(space->device))
        return TU_UAPI_BUSY;
#endif
#if TU_HAS_UNIT_35
    if (space->device_generation !=
        tu_bo_device_ring(space->device)->generation) {
        if (!tu_vm_retired_generation_quiet(space))
            return TU_UAPI_EXECUTION;
        if (tu_bo_backing_free(space->device, space->root,
                                TU_VM_PT_BYTES) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        dma_free_pages(&space->bounce);
        *space = (TuVmSpace){0};
        return TU_UAPI_OK;
    }
#endif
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
#if TU_HAS_UNIT_26
        if (tu_gpu_vm_external_busy(mapping->context))
            return TU_UAPI_EXECUTION;
#endif
        space = &tu_vm_spaces[tu_context_slot(mapping->context)];
#if TU_HAS_UNIT_35
        if (space->device_generation !=
            tu_bo_device_ring(space->device)->generation) {
            if (!tu_vm_retired_generation_quiet(space))
                return TU_UAPI_EXECUTION;
            tu_vm_release_mapping(mapping);
            continue;
        }
#endif
        if (space->unsafe || tu_vm_quiet_or_recover(space) != TU_UAPI_OK ||
            tu_vm_disable(space) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        tu_vm_release_mapping(mapping);
    }
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_28
int tu_gpu_vm_scope_preflight(TuContext *context)
{
    u32 slot = tu_context_slot(context);
    TuVmSpace *space;

    if (slot >= TU_VM_MAX_CONTEXTS)
        return TU_UAPI_INVALID;
    if (tu_vm_execution_holds[slot] ||
        (tu_vm_async.state != TU_ASYNC_NONE &&
         tu_vm_async.context == context))
        return TU_UAPI_BUSY;
    space = &tu_vm_spaces[slot];
    if (space->unsafe || space->poisoned ||
        (space->allocated && space->context != context))
        return TU_UAPI_EXECUTION;
    if (!space->allocated)
        for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
            if (tu_vm_mappings[i].active &&
                tu_vm_mappings[i].context == context)
                return TU_UAPI_EXECUTION;
    return TU_UAPI_OK;
}

int tu_gpu_vm_scope_drop(TuContext *context)
{
    u32 slot = tu_context_slot(context);
    TuVmSpace *space;
    volatile u32 *regs;
    u32 serial;
    int status = tu_gpu_vm_scope_preflight(context);

    if (status != TU_UAPI_OK)
        return status;
    space = &tu_vm_spaces[slot];
    if (space->allocated) {
        /* Caller already checked this card quiet; never recover by Reset. */
        regs = tu_vm_regs(space->device);
        if (!regs || regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] ||
            regs[GPGPU_REG_RING_HEAD / sizeof(u32)] !=
                regs[GPGPU_REG_RING_TAIL / sizeof(u32)] ||
            (regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
             GPGPU_STATUS_BUSY))
            return TU_UAPI_BUSY;
        serial = regs[TU_REG_VM_INVALIDATE / sizeof(u32)];
        if (serial == ~0U)
            return TU_UAPI_EXECUTION;
        regs[TU_REG_VM_SELECT / sizeof(u32)] = slot;
        mmio_mb();
        if (regs[TU_REG_VM_SELECT / sizeof(u32)] != slot)
            goto unsafe;
        regs[TU_REG_VM_CONTROL / sizeof(u32)] = 0;
        mmio_mb();
        if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0)
            goto unsafe;
        regs[TU_REG_VM_INVALIDATE / sizeof(u32)] =
            TU_VM_INVALIDATE_CONTEXT;
        mmio_mb();
        if (regs[TU_REG_VM_INVALIDATE / sizeof(u32)] != serial + 1U ||
            regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
            goto unsafe;
        mmio_acquire();
        if (tu_bo_backing_free(space->device, space->root,
                                TU_VM_PT_BYTES) != TU_UAPI_OK)
            goto unsafe;
        dma_free_pages(&space->bounce);
    }
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_mappings[i].active &&
            tu_vm_mappings[i].context == context)
            tu_vm_release_mapping(&tu_vm_mappings[i]);
    *space = (TuVmSpace){0};
    return TU_UAPI_OK;
unsafe:
    space->unsafe = true; /* Keep PT and refs for fail-stop diagnosis. */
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
                            u64 code_va, u64 args_va, u32 grid,
                            u32 block, u32 shared, u64 *handle)
{
    TuContext *context;
    TuFence *fence;
    TuRing *ring;
    u64 seqno;
#if TU_HAS_UNIT_36
    TuEngineTicket engine_ticket = {0};
#endif
    int status;

    if (!handle)
        return TU_UAPI_INVALID;
    status = tu_fence_reserve(owner, context_handle, &fence, handle);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        goto abort;
    status = tu_gpu_vm_hold_begin(context);
    if (status != TU_UAPI_OK)
        goto put;
    ring = tu_bo_device_ring(tu_context_device(context));
    status = tu_vm_submit_inner(owner, context_handle, code_va, args_va,
                                grid, block, shared, &seqno, true
#if TU_HAS_UNIT_36
                                , &engine_ticket
#endif
                                );
    if (status != TU_UAPI_OK) {
        tu_gpu_vm_hold_end(context);
        goto put;
    }
#if TU_HAS_UNIT_36
    tu_fence_arm_engine(fence, ring, &engine_ticket);
#else
    tu_fence_arm_ring(fence, ring, seqno);
#endif
    tu_context_put(context);
    return TU_UAPI_OK;
put:
    tu_context_put(context);
abort:
    tu_fence_abort_reserved(fence);
    return status;
}
#endif
