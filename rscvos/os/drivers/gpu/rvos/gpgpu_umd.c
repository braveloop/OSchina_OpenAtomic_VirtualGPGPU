#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/gpgpu_uapi.h>
#include <rvos/gpu_kernels.h>
#include <rvos/gpuva.h>
#include <rvos/pci.h>
#include <rvos/spinlock.h>
#include <rvos/vram.h>
#include <rvos/weights.h>
#define TGPU_CONTEXTS_PER_DEVICE 8U
#define TGPU_MAX_CONTEXTS (GPU_MAX_DEVICES * TGPU_CONTEXTS_PER_DEVICE)
#define TGPU_MAX_MEMORY_OBJECTS 64U
#define TGPU_MAX_RESERVATIONS 64U
#define TGPU_MAX_STREAMS 8U
#define TGPU_MAX_EVENTS 16U
#define TGPU_VM_BIND_QUEUE_DEPTH 4U
#define TGPU_DEVICE_SYNC_MAX_FENCES (TGPU_MAX_STREAMS + 1U)
#define TGPU_ASYNC_COPY_SLOTS 32U
#define TGPU_MAX_HOST_REGIONS 16U
#define TGPU_MAX_HOST_BACKINGS 128U
#define TGPU_MAX_HOST_COMPLETIONS 512U
#define TGPU_HOST_MAX_READERS TGPU_ASYNC_COPY_SLOTS
#define TGPU_HOST_MAX_PREDECESSORS (TGPU_HOST_MAX_READERS + 1U)
#define TGPU_MAX_MANAGED_OBJECTS 8U
#define TGPU_MAX_MANAGED_BLOCKS 256U
#define TGPU_MAX_GRAPH_EXECS 8U
#define TGPU_MAX_MEM_POOLS 8U
#define TGPU_STREAM_QUEUE_DEPTH 64U
#define TGPU_GRAPH_RING_CHUNK 64U
#define TGPU_GRAPH_IB_SLOTS 8U
#define TGPU_GRAPH_IB_CHUNKS \
    ((TGPU_GRAPH_MAX_NODES + GPGPU_IB_MAX_COMMANDS - 1U) / \
     GPGPU_IB_MAX_COMMANDS)
#define TGPU_GRAPH_EXEC_POOL_ORDER 5U
#define TGPU_ASYNC_DMA_POOL_ORDER 12U
#define TGPU_ASYNC_DMA_POOL_PAGES (1U << TGPU_ASYNC_DMA_POOL_ORDER)
#define TGPU_ASYNC_DMA_BITMAP_WORDS (TGPU_ASYNC_DMA_POOL_PAGES / 32U)
#define TGPU_HANDLE_INDEX_MASK 0xffU
#define TGPU_DMA_BOUNCE_SIZE 4096U
#define TGPU_HOST_VA_BASE 0x20000000ULL
#define TGPU_HOST_CONTEXT_STRIDE 0x10000000ULL
#define TGPU_HOST_SLOT_STRIDE GPGPU_DMA_MAX_BYTES
#define TGPU_STREAM_WORK_COMMAND 1U
#define TGPU_STREAM_WORK_EVENT   2U
#define TGPU_STREAM_WORK_GRAPH   3U
#define TGPU_STREAM_WORK_MEMPOOL 4U
#define TGPU_MEMPOOL_MARK_ALLOC  1U
#define TGPU_MEMPOOL_MARK_FREE   2U
#define TGPU_EVENT_TIMESTAMP_SLOTS \
    ((TGPU_MAX_STREAMS + 1U) * TGPU_STREAM_QUEUE_DEPTH)
_Static_assert(TGPU_EVENT_TIMESTAMP_SLOTS * sizeof(u64) <= 2U * PAGE_SIZE,
               "event timestamp allocation is too small");
_Static_assert(TGPU_MAX_GRAPH_EXECS * TGPU_GRAPH_IB_CHUNKS <=
               (1U << TGPU_GRAPH_EXEC_POOL_ORDER),
               "resident GraphExec IB pool is too small");
typedef struct {
    TgpuStream stream;
    u32 stream_generation;
    u32 reset_generation;
    u64 ticket;
} TgpuTimelinePoint;
typedef struct {
    bool active;
    bool imported;
    bool read_only;
    u32 generation;
    u64 physical_offset;
    u64 gpu_va;
    u64 size;
    u64 mapped_size;
    TgpuVaReservation legacy_reservation;
    u32 map_refs;
    u32 graph_refs;
    bool managed;
    u16 managed_first_block;
    u16 managed_block_count;
    TgpuVaReservation managed_reservation;
    u64 managed_gpu_faults;
    u64 managed_cpu_faults;
    u64 managed_h2d;
    u64 managed_d2h;
    u64 managed_failures;
    u64 managed_resumes;
    bool pool_owned;
    bool pool_lease;
    bool pool_free_completed;
    bool pool_host_observed;
    bool pool_async_destroy;
    u8 pool_index;
    u32 pool_generation;
    u32 pool_lease_generation;
    TgpuTimelinePoint pool_free_point;
    int pool_terminal_status;
} TgpuKmdMemory;
typedef enum {
    TGPU_MANAGED_CPU_RESIDENT = 1,
    TGPU_MANAGED_MIGRATING_TO_GPU,
    TGPU_MANAGED_GPU_RESIDENT,
    TGPU_MANAGED_MIGRATING_TO_CPU,
    TGPU_MANAGED_POISONED,
} TgpuManagedResidency;
typedef struct {
    bool active;
    u8 memory_index;
    u8 residency;
    bool dirty;
    DmaBuffer ram;
} TgpuManagedBlock;
typedef struct {
    bool active;
    u32 generation;
    u64 address;
    u64 size;
} TgpuKmdReservation;
typedef struct {
    bool active;
    bool submitted;
    u32 kind;
    u64 ticket;
    u64 enqueue_order;
    GpuTraceIdentity trace;
    u64 batch_id;
    GPGPUCommand command;
    GpuFence fence;
    int async_copy_index;
    TgpuEvent event;
    u32 event_record_generation;
    u32 timestamp_index;
    u32 dependency_count;
    TgpuTimelinePoint dependencies[TGPU_DEVICE_SYNC_MAX_FENCES];
    TgpuGraphExecutable graph_exec;
    u32 graph_chunk_count;
    u64 graph_ib_phys[TGPU_GRAPH_IB_CHUNKS];
    u32 graph_ib_count[TGPU_GRAPH_IB_CHUNKS];
    u32 pool_memory_index;
    u32 pool_lease_generation;
    u32 pool_marker;
    u16 host_wait_completion;
    u16 host_finish_completion;
    u8 host_graph_wait_count;
    u8 host_graph_finish_count;
    u16 host_graph_wait[TGPU_MAX_HOST_REGIONS];
    u16 host_graph_finish[TGPU_MAX_HOST_REGIONS];
} TgpuStreamWork;
typedef struct {
    u32 head;
    u32 count;
    u64 next_ticket;
    u64 submitted_ticket;
    u64 completed_ticket;
    u64 error_ticket;
    int error_status;
    GpuFence last_fence;
    u32 pending_dependency_count;
    TgpuTimelinePoint pending_dependencies[
        TGPU_DEVICE_SYNC_MAX_FENCES];
    TgpuStreamWork work[TGPU_STREAM_QUEUE_DEPTH];
} TgpuStreamQueue;
typedef struct {
    bool active;
    bool retiring;
    u32 generation;
    u32 flags;
    int priority;
    TgpuStreamQueue queue;
} TgpuKmdStream;
typedef struct {
    bool active;
    u32 generation;
    u32 flags;
    u32 record_generation;
    bool recorded;
    bool timestamp_valid;
    u64 timestamp_ns;
    TgpuTimelinePoint point;
    int status;
    u32 graph_refs;
    u32 dependency_count;
    TgpuTimelinePoint dependencies[TGPU_DEVICE_SYNC_MAX_FENCES];
} TgpuKmdEvent;
typedef struct {
    bool active;
    bool retiring;
    bool is_default;
    bool reuse_follow_event;
    bool reuse_opportunistic;
    bool reuse_internal;
    u32 generation;
    u32 block_count;
    u64 release_threshold;
    u64 reserved_current;
    u64 reserved_high;
    u64 used_current;
    u64 used_high;
} TgpuKmdMemPool;
typedef struct {
    bool active;
    bool allocated;
    bool physically_contiguous;
    u32 generation;
    u32 inflight;
    u32 graph_refs;
    u64 user_ptr;
    u64 size;
    u64 mapped_size;
    u64 physical_address;
    DmaBuffer buffer;
    u16 backing_index;
    u16 noncontig_index;
} TgpuKmdHostMemory;
typedef struct {
    bool active;
    bool submitted;
    bool direct;
    u32 kind;
    TgpuMemory memory;
    TgpuMemory target_memory;
    TgpuStream stream;
    u64 ticket;
    bool work_terminal;
    int terminal_status;
    u64 source_va;
    u64 target_va;
    u32 pool_page;
    u32 pool_pages;
    u64 user_ptr;
    u64 size;
    u32 dma_size;
    u32 width;
    u32 height;
    u64 host_pitch;
    int host_region_index;
    GpuFence fence;
    u16 host_completion;
} TgpuAsyncCopy;
typedef struct {
    bool active;
    TgpuVmFence fence;
    TgpuVmFence input_fence;
    u32 execution_point_count;
    TgpuTimelinePoint execution_points[TGPU_DEVICE_SYNC_MAX_FENCES];
    u64 start;
    u64 end;
    u64 new_l2[GPGPU_VM_TABLE_ENTRIES];
    TgpuVaSpace shadow;
} TgpuPendingBind;
typedef struct {
    bool active;
    bool resident;
    u32 generation;
    u32 node_count;
    u32 reset_generation;
    u32 vm_generation;
    u32 inflight;
    u32 chunk_count;
    u64 ib_phys[TGPU_GRAPH_IB_CHUNKS];
    u32 ib_count[TGPU_GRAPH_IB_CHUNKS];
    TgpuGraphNode nodes[TGPU_GRAPH_MAX_NODES];
    GPGPUCommand commands[TGPU_GRAPH_MAX_NODES];
} TgpuKmdGraphExec;
typedef struct {
    bool in_use;
    GpuFence fence;
} TgpuGraphIbSlot;
typedef struct {
    bool active;
    bool closing;
    u32 kind;
    bool resources_active;
    u32 resource_epoch;
    u32 primary_retain_count;
    u32 generation;
    TaskControlBlock *owner;
    GpuDevice *device;
    u32 device_ordinal;
    u32 context_id;
    u32 vm_generation;
    u64 vm_root;
    u64 l2_table[GPGPU_VM_TABLE_ENTRIES];
    u32 page_table_pages;
    RvosSpinLock vm_lock;
    TgpuVaSpace va_space;
    TgpuKmdReservation reservations[TGPU_MAX_RESERVATIONS];
    TgpuPendingBind binds[TGPU_VM_BIND_QUEUE_DEPTH];
    u32 bind_head;
    u32 bind_count;
    TgpuVmFence bind_submitted;
    TgpuVmFence bind_completed;
    TgpuVmFence bind_acknowledged;
    u64 page_table_publishes;
    u64 range_invalidates;
    TgpuStreamQueue default_queue;
    u64 stream_enqueue_order;
    u32 stream_schedule_cursor;
    u64 next_graph_batch_id;
    u64 enqueue_batch_id;
    bool defer_stream_schedule;
    TgpuKmdMemory memory[TGPU_MAX_MEMORY_OBJECTS];
    TgpuKmdStream streams[TGPU_MAX_STREAMS];
    TgpuKmdEvent events[TGPU_MAX_EVENTS];
    DmaBuffer event_timestamps;
    TgpuKmdHostMemory host_memory[TGPU_MAX_HOST_REGIONS];
    TgpuManagedBlock managed_blocks[TGPU_MAX_MANAGED_BLOCKS];
    u32 managed_object_count;
    u32 managed_block_count;
    u32 residency_generation;
    u32 managed_reset_generation;
    bool managed_lease;
    TgpuAsyncCopy async_copies[TGPU_ASYNC_COPY_SLOTS];
    TgpuKmdGraphExec graph_execs[TGPU_MAX_GRAPH_EXECS];
    TgpuKmdMemPool mem_pools[TGPU_MAX_MEM_POOLS];
    TgpuMemPool default_mem_pool;
    TgpuMemPool current_mem_pool;
    DmaBuffer graph_ib_pool;
    DmaBuffer graph_exec_ib_pool;
    TgpuGraphIbSlot graph_ib_slots[TGPU_GRAPH_IB_SLOTS];
    u32 graph_ib_cursor;
    TgpuStreamWork *graph_submit_works[TGPU_GRAPH_RING_CHUNK];
    GpuTraceIdentity graph_trace_nodes[TGPU_GRAPH_MAX_NODES];
    bool kernel_mapped[GPU_KERNEL_COUNT];
} TgpuKmdContext;
typedef struct {
    TgpuTimelinePoint points[TGPU_DEVICE_SYNC_MAX_FENCES];
    u32 point_count;
    TgpuVmFence vm_fence;
    u32 reset_generation;
    u64 max_seqno;
} TgpuDeviceSyncSnapshot;
typedef union {
    TgpuDeviceProperties properties;
    TgpuContextRequest context;
    TgpuContextInfoRequest context_info;
    TgpuPrimaryContextRequest primary_context;
    TgpuDeviceSynchronizeRequest device_sync;
    TgpuMemoryRequest memory;
    TgpuMemPoolRequest mem_pool;
    TgpuMemoryAllocAsyncRequest memory_alloc_async;
    TgpuMemoryFreeAsyncRequest memory_free_async;
    TgpuManagedRequest managed;
    TgpuMemcpyRequest memcpy;
    TgpuMemcpyAsyncRequest memcpy_async;
    TgpuMemcpyD2DAsyncRequest memcpy_d2d_async;
    TgpuTransportEndpointRequest transport_endpoint;
    TgpuTransportWindowRequest transport_window;
    TgpuMemcpy2DAsyncRequest memcpy_2d_async;
    TgpuHostMemoryRequest host_memory;
    TgpuStreamRequest stream;
    TgpuStreamConfigRequest stream_config;
    TgpuStreamWaitEventRequest stream_wait_event;
    TgpuLaunchRequest launch;
    TgpuEventRequest event;
    TgpuEventCreateRequest event_create;
    TgpuEventElapsedTimeRequest event_elapsed;
    TgpuGraphInstantiateRequest graph_instantiate;
    TgpuGraphExecRequest graph_exec;
    TgpuGraphLaunchRequest graph_launch;
    TgpuPreloadImportRequest preload_import;
    TgpuVaRequest va;
    TgpuMemoryCreateRequest memory_create;
    TgpuVmBindRequest vm_bind;
    TgpuVmFenceRequest vm_fence;
    TgpuVmStats vm_stats;
    TgpuTraceBeginRequest trace_begin;
} TgpuRequest;
static TgpuKmdContext contexts[TGPU_MAX_CONTEXTS];
static void finish_deferred_recoveries(void)
{
    for (u32 ordinal = 0; ordinal < gpu_device_count(); ordinal++)
        gpu_finish_deferred_recovery(gpu_device_get(ordinal));
}
static u64 kernel_offsets[GPU_MAX_DEVICES][GPU_KERNEL_COUNT];
static bool kernel_uploaded[GPU_MAX_DEVICES][GPU_KERNEL_COUNT];
static u8 dma_bounce[GPU_MAX_DEVICES][TGPU_DMA_BOUNCE_SIZE]
    __attribute__((aligned(4096)));
static RvosSpinLock dma_bounce_locks[GPU_MAX_DEVICES];
static DmaBuffer async_dma_pool;
static u32 async_dma_bitmap[TGPU_ASYNC_DMA_BITMAP_WORDS];
static RvosSpinLock async_dma_lock = RVOS_SPINLOCK_INITIALIZER;
static u64 zero_vm_table[GPGPU_VM_TABLE_ENTRIES]
    __attribute__((aligned(16)));
static RvosSpinLock contexts_lock = RVOS_SPINLOCK_INITIALIZER;
static RvosSpinLock graph_scratch_lock = RVOS_SPINLOCK_INITIALIZER;
static RvosSpinLock object_generation_lock = RVOS_SPINLOCK_INITIALIZER;
static u32 object_generation;
/* Index zero is reserved as the null reference.  A completion retains every
 * predecessor until it becomes terminal; a backing retains its current
 * writer/readers, so stream slot reuse cannot change a dependency's meaning. */
typedef struct {
    bool active;
    bool terminal;
    bool write;
    u16 refs;
    u16 backing_index;
    u16 predecessor_count;
    u16 predecessors[TGPU_HOST_MAX_PREDECESSORS];
    TgpuKmdContext *context;
    u32 context_generation;
    u32 resource_epoch;
    TgpuTimelinePoint point;
    int status;
    bool published;
} TgpuHostCompletion;
typedef struct {
    bool active;
    bool allocated;
    TaskControlBlock *owner;
    u64 physical_address;
    u64 size;
    u64 user_ptr;
    u64 mapped_size;
    DmaBuffer buffer;
    u16 attachments;
    u16 last_writer;
    u16 reader_count;
    u16 readers[TGPU_HOST_MAX_READERS];
#if RVOS_SHARED_HOST_FIXTURE
    u32 hold_device_mask;
    u32 force_prepub_mask;
    u32 force_submit_mask;
#endif
} TgpuHostBacking;
static TgpuHostBacking host_backings[TGPU_MAX_HOST_BACKINGS + 1U];
static TgpuHostCompletion host_completions[TGPU_MAX_HOST_COMPLETIONS + 1U];
typedef struct {
    bool active;
    TaskControlBlock *owner;
    u32 page_count;
    DmaBuffer pages;
} TgpuNoncontigPin;
static TgpuNoncontigPin host_noncontig_pins[TGPU_MAX_HOST_BACKINGS + 1U];
static RvosSpinLock host_backing_lock = RVOS_SPINLOCK_INITIALIZER;
/* Admissions span reservation and software queue publication.  They never
 * wait for GPU progress while held, and no other context VM lock is taken. */
static RvosSpinLock host_admission_lock = RVOS_SPINLOCK_INITIALIZER;
#if RVOS_SHARED_HOST_FIXTURE
u64 gpu_umd_shared_host_test_control(u64 action, u64 user_ptr, u64 mask)
{
    TaskControlBlock *owner = task_current();
    TgpuHostBacking *backing = NULL;
    reg_t flags;
    u64 result = (u64)TGPU_ERROR_INVALID;

    if (!owner || !user_ptr) return result;
    flags = spin_lock_irqsave(&host_backing_lock);
    for (u32 i = 1; i <= TGPU_MAX_HOST_BACKINGS; i++) {
        TgpuHostBacking *candidate = &host_backings[i];
        if (candidate->active && candidate->owner == owner &&
            user_ptr >= candidate->user_ptr &&
            user_ptr - candidate->user_ptr < candidate->size) {
            backing = candidate;
            break;
        }
    }
    if (backing && (action == GPU_WAIT_SHARED_HOST_HOLD ||
                    action == GPU_WAIT_SHARED_HOST_RELEASE)) {
        if (mask & ~((1U << GPU_MAX_DEVICES) - 1U)) {
            result = (u64)TGPU_ERROR_INVALID;
        } else {
            if (action == GPU_WAIT_SHARED_HOST_HOLD)
                backing->hold_device_mask |= (u32)mask;
            else
                backing->hold_device_mask &= ~(u32)mask;
            result = TGPU_SUCCESS;
        }
    } else if (backing && action == GPU_WAIT_SHARED_HOST_SNAPSHOT) {
        u32 ready_readers = 0;
        u32 pending_writers = 0;
        u32 published_writers = 0;
        u16 index = (u16)(backing - host_backings);
        for (u32 i = 1; i <= TGPU_MAX_HOST_COMPLETIONS; i++) {
            TgpuHostCompletion *completion = &host_completions[i];
            if (!completion->active || completion->terminal ||
                completion->backing_index != index) continue;
            if (completion->write) {
                pending_writers++;
                published_writers += completion->published;
            } else {
                bool ready = true;
                for (u32 p = 0; p < completion->predecessor_count; p++) {
                    TgpuHostCompletion *before = &host_completions[
                        completion->predecessors[p]];
                    if (!before->terminal ||
                        before->status != TGPU_SUCCESS) ready = false;
                }
                ready_readers += ready;
            }
        }
        result = (ready_readers & 0xffU) |
                 ((u64)(pending_writers & 0xffU) << 8) |
                 ((u64)(published_writers & 0xffU) << 16) |
                 ((u64)backing->hold_device_mask << 24);
    } else if (backing &&
               (action == GPU_WAIT_SHARED_HOST_FORCE_PREPUB_ERROR ||
                action == GPU_WAIT_SHARED_HOST_FORCE_SUBMIT_ERROR)) {
        if (mask & ~((1U << GPU_MAX_DEVICES) - 1U)) {
            result = (u64)TGPU_ERROR_INVALID;
        } else {
            if (action == GPU_WAIT_SHARED_HOST_FORCE_PREPUB_ERROR)
                backing->force_prepub_mask |= (u32)mask;
            else
                backing->force_submit_mask |= (u32)mask;
            result = TGPU_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&host_backing_lock, flags);
    if (backing && action == GPU_WAIT_SHARED_HOST_RELEASE &&
        result == TGPU_SUCCESS) gpu_umd_progress();
    return result;
}
static bool host_test_take_fault(u16 completion_index, u32 device_ordinal,
                                 bool before_submit)
{
    bool inject = false;
    reg_t flags;
    if (!completion_index) return false;
    flags = spin_lock_irqsave(&host_backing_lock);
    TgpuHostCompletion *completion = &host_completions[completion_index];
    if (completion->active) {
        TgpuHostBacking *backing =
            &host_backings[completion->backing_index];
        u32 *mask = before_submit ? &backing->force_prepub_mask
                                  : &backing->force_submit_mask;
        u32 bit = 1U << device_ordinal;
        inject = (*mask & bit) != 0;
        *mask &= ~bit;
    }
    spin_unlock_irqrestore(&host_backing_lock, flags);
    return inject;
}
#endif
typedef struct {
    bool active;
    TaskControlBlock *owner;
    TgpuKmdContext *context;
    u64 address;
    u64 size;
} TgpuOwnerManagedRange;
#define TGPU_MAX_OWNER_MANAGED_RANGES \
    (TGPU_MAX_CONTEXTS * TGPU_MAX_MANAGED_OBJECTS)
static TgpuOwnerManagedRange
    owner_managed_ranges[TGPU_MAX_OWNER_MANAGED_RANGES];
static RvosSpinLock owner_managed_lock = RVOS_SPINLOCK_INITIALIZER;
/* Instantiate copies user nodes here instead of consuming the small RVOS
 * kernel stack.  Launch reads only the context-resident executable. */
static TgpuGraphNode graph_instantiate_nodes[TGPU_GRAPH_MAX_NODES];
static u32 next_generation(u32 generation);
static int vm_fence_wait(TgpuKmdContext *context, TgpuVmFence fence);
static int async_copy_finalize_through(TgpuKmdContext *context,
                                       u64 seqno, bool copy_to_host);
static void managed_unmap_cpu_block(TgpuKmdContext *context, u64 va);
static int timeline_dependency_merge(TgpuTimelinePoint *points, u32 *count,
                                     const TgpuTimelinePoint *point);
static int mem_pool_release_block_locked(TgpuKmdContext *context,
                                         u32 memory_index);
static void mem_pool_host_synchronize(TgpuKmdContext *context,
                                      const TgpuTimelinePoint *points,
                                      u32 point_count);
static bool owner_managed_reserve(TgpuKmdContext *context, u64 address,
                                  u64 size)
{
    int free_index = -1;
    reg_t flags;

    if (!context || !context->owner || !size || address + size < address) {
        return false;
    }
    flags = spin_lock_irqsave(&owner_managed_lock);
    for (u32 index = 0; index < TGPU_MAX_OWNER_MANAGED_RANGES; index++) {
        TgpuOwnerManagedRange *range = &owner_managed_ranges[index];

        if (!range->active) {
            if (free_index < 0) {
                free_index = index;
            }
            continue;
        }
        if (range->owner == context->owner &&
            address < range->address + range->size &&
            range->address < address + size) {
            spin_unlock_irqrestore(&owner_managed_lock, flags);
            return false;
        }
    }
    if (free_index >= 0) {
        owner_managed_ranges[free_index] = (TgpuOwnerManagedRange) {
            .active = true,
            .owner = context->owner,
            .context = context,
            .address = address,
            .size = size,
        };
    }
    spin_unlock_irqrestore(&owner_managed_lock, flags);
    return free_index >= 0;
}
static void owner_managed_release(TgpuKmdContext *context, u64 address,
                                  u64 size)
{
    reg_t flags = spin_lock_irqsave(&owner_managed_lock);

    for (u32 index = 0; index < TGPU_MAX_OWNER_MANAGED_RANGES; index++) {
        TgpuOwnerManagedRange *range = &owner_managed_ranges[index];

        if (range->active && range->context == context &&
            range->address == address && range->size == size) {
            memset(range, 0, sizeof(*range));
            break;
        }
    }
    spin_unlock_irqrestore(&owner_managed_lock, flags);
}
static u64 align_up_vm(u64 value)
{
    if (value > ~(u64)0 - GPGPU_VM_PAGE_MASK) {
        return VRAM_ALLOC_FAIL;
    }
    return (value + GPGPU_VM_PAGE_MASK) & ~GPGPU_VM_PAGE_MASK;
}
static bool async_dma_page_used(u32 page)
{
    return async_dma_bitmap[page / 32U] & (1U << (page % 32U));
}
static void async_dma_mark(u32 first, u32 count, bool used)
{
    for (u32 page = first; page < first + count; page++) {
        u32 mask = 1U << (page % 32U);
        if (used) {
            async_dma_bitmap[page / 32U] |= mask;
        } else {
            async_dma_bitmap[page / 32U] &= ~mask;
        }
    }
}
static int async_dma_alloc(u32 size, u32 *first_page, u32 *page_count,
                           u64 *phys_addr, void **cpu_addr)
{
    u32 pages;
    u32 run = 0;
    reg_t flags;
    if (!size || size > GPGPU_DMA_MAX_BYTES || !first_page ||
        !page_count || !phys_addr || !cpu_addr) {
        return TGPU_ERROR_INVALID;
    }
    pages = (size + PAGE_SIZE - 1U) / PAGE_SIZE;
    flags = spin_lock_irqsave(&async_dma_lock);
    if (!async_dma_pool.cpu_addr) {
        spin_unlock_irqrestore(&async_dma_lock, flags);
        return TGPU_ERROR_NO_MEMORY;
    }
    for (u32 page = 0; page < TGPU_ASYNC_DMA_POOL_PAGES; page++) {
        if (async_dma_page_used(page)) {
            run = 0;
            continue;
        }
        run++;
        if (run == pages) {
            u32 first = page + 1U - pages;
            async_dma_mark(first, pages, true);
            *first_page = first;
            *page_count = pages;
            *phys_addr = async_dma_pool.phys_addr +
                         (u64)first * PAGE_SIZE;
            *cpu_addr = (u8 *)async_dma_pool.cpu_addr +
                        (u64)first * PAGE_SIZE;
            spin_unlock_irqrestore(&async_dma_lock, flags);
            return TGPU_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&async_dma_lock, flags);
    return TGPU_ERROR_BUSY;
}
int gpu_umd_init(void)
{
    reg_t flags = spin_lock_irqsave(&async_dma_lock);
    if (async_dma_pool.cpu_addr) {
        spin_unlock_irqrestore(&async_dma_lock, flags);
        return 0;
    }
    if (dma_alloc_pages(TGPU_ASYNC_DMA_POOL_ORDER,
                        &async_dma_pool) != 0) {
        spin_unlock_irqrestore(&async_dma_lock, flags);
        return -1;
    }
    memset(async_dma_bitmap, 0, sizeof(async_dma_bitmap));
    spin_unlock_irqrestore(&async_dma_lock, flags);
    return 0;
}
static void async_dma_free(u32 first_page, u32 page_count)
{
    reg_t flags;
    if (!page_count || first_page >= TGPU_ASYNC_DMA_POOL_PAGES ||
        page_count > TGPU_ASYNC_DMA_POOL_PAGES - first_page) {
        return;
    }
    flags = spin_lock_irqsave(&async_dma_lock);
    async_dma_mark(first_page, page_count, false);
    spin_unlock_irqrestore(&async_dma_lock, flags);
}
static u64 vm_pte_permissions(u32 permissions)
{
    u64 pte = 0;
    if (permissions & TGPU_VM_READ) {
        pte |= GPGPU_VM_PTE_READ;
    }
    if (permissions & TGPU_VM_WRITE) {
        pte |= GPGPU_VM_PTE_WRITE;
    }
    if (permissions & TGPU_VM_EXEC) {
        pte |= GPGPU_VM_PTE_EXEC;
    }
    return pte;
}
static u64 vm_effective_l2(const TgpuKmdContext *context, u32 l1)
{
    if (context->l2_table[l1]) {
        return context->l2_table[l1];
    }
    for (u32 offset = 0; offset < context->bind_count; offset++) {
        u32 index = (context->bind_head + offset) %
                    TGPU_VM_BIND_QUEUE_DEPTH;
        if (context->binds[index].active &&
            context->binds[index].new_l2[l1]) {
            return context->binds[index].new_l2[l1];
        }
    }
    return 0;
}
static void vm_free_prepared_tables(TgpuKmdContext *context,
                                    TgpuPendingBind *bind)
{
    for (u32 l1 = 0; l1 < GPGPU_VM_TABLE_ENTRIES; l1++) {
        if (bind->new_l2[l1]) {
            vram_free_ctrl(context->device, bind->new_l2[l1], GPGPU_VM_TABLE_ALIGN);
            bind->new_l2[l1] = 0;
        }
    }
}
static int vm_prepare_tables(TgpuKmdContext *context,
                             TgpuPendingBind *bind)
{
    for (u64 va = bind->start; va < bind->end;
         va += GPGPU_VM_PAGE_SIZE) {
        const TgpuVma *vma = gpuva_lookup(&bind->shadow, va);
        u32 l1 = (va >> 24) & 0xff;
        if (vma && vma->memory && !vm_effective_l2(context, l1) &&
            !bind->new_l2[l1]) {
            u64 table = vram_alloc_ctrl_aligned(context->device, GPGPU_VM_TABLE_ALIGN,
                                                GPGPU_VM_TABLE_ALIGN);
            if (table == VRAM_ALLOC_FAIL) {
                vm_free_prepared_tables(context, bind);
                return TGPU_ERROR_NO_MEMORY;
            }
            gpu_upload(context->device, table, zero_vm_table, sizeof(zero_vm_table));
            bind->new_l2[l1] = table;
        }
    }
    return TGPU_SUCCESS;
}
static void vm_recount_memory_refs(TgpuKmdContext *context)
{
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        TgpuKmdMemory *memory = &context->memory[index];
        if (memory->active) {
            memory->map_refs = gpuva_memory_refs(
                &context->va_space,
                ((memory->generation << 8) | (index + 1)));
        }
    }
}
static int vm_publish(TgpuKmdContext *context, TgpuPendingBind *bind)
{
    for (u32 l1 = 0; l1 < GPGPU_VM_TABLE_ENTRIES; l1++) {
        if (bind->new_l2[l1]) {
            u64 entry = bind->new_l2[l1] | GPGPU_VM_PTE_VALID;
            context->l2_table[l1] = bind->new_l2[l1];
            bind->new_l2[l1] = 0;
            context->page_table_pages++;
            gpu_upload(context->device, context->vm_root + (u64)l1 * sizeof(entry),
                       &entry, sizeof(entry));
        }
    }
    for (u64 va = bind->start; va < bind->end;
         va += GPGPU_VM_PAGE_SIZE) {
        const TgpuVma *vma = gpuva_lookup(&bind->shadow, va);
        u32 l1 = (va >> 24) & 0xff;
        u32 l2 = (va >> 16) & 0xff;
        u64 entry = 0;
        if (vma && vma->memory) {
            entry = vma->physical + (va - vma->start) |
                    vm_pte_permissions(vma->permissions) |
                    GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF;
        }
        if (context->l2_table[l1]) {
            gpu_upload(context->device, context->l2_table[l1] +
                       (u64)l2 * sizeof(entry), &entry, sizeof(entry));
        }
    }
    if (gpu_vm_range_invalidate(context->device, context->context_id, bind->start,
            (u32)((bind->end - bind->start) / GPGPU_VM_PAGE_SIZE)) != 0) {
        return TGPU_ERROR_INVALID;
    }
    context->va_space = bind->shadow;
    context->vm_generation = next_generation(context->vm_generation);
    context->page_table_publishes++;
    context->range_invalidates++;
    vm_recount_memory_refs(context);
    return TGPU_SUCCESS;
}
static int vm_map_identity_page(TgpuKmdContext *context, u64 address,
                                u64 permissions)
{
    u64 page = address & ~GPGPU_VM_PAGE_MASK;
    u32 l1 = (page >> 24) & 0xff;
    u32 l2 = (page >> 16) & 0xff;
    u64 entry;
    if (!context->l2_table[l1]) {
        u64 table = vram_alloc_ctrl_aligned(context->device, GPGPU_VM_TABLE_ALIGN,
                                            GPGPU_VM_TABLE_ALIGN);
        u64 root_entry;
        if (table == VRAM_ALLOC_FAIL) {
            return TGPU_ERROR_NO_MEMORY;
        }
        gpu_upload(context->device, table, zero_vm_table, sizeof(zero_vm_table));
        context->l2_table[l1] = table;
        context->page_table_pages++;
        root_entry = table | GPGPU_VM_PTE_VALID;
        gpu_upload(context->device, context->vm_root + (u64)l1 * sizeof(root_entry),
                   &root_entry, sizeof(root_entry));
    }
    entry = page | permissions | GPGPU_VM_PTE_VALID |
            GPGPU_VM_PTE_LEAF;
    gpu_write_pte(context->device, context->l2_table[l1] + (u64)l2 * sizeof(entry), entry);
    if (gpu_vm_range_invalidate(context->device, context->context_id, page, 1) != 0) {
        return TGPU_ERROR_INVALID;
    }
    context->page_table_publishes++;
    context->range_invalidates++;
    return TGPU_SUCCESS;
}
static u32 next_generation(u32 generation)
{
    generation = (generation + 1) & 0x00ffffffU;
    return generation ? generation : 1;
}
static u32 allocate_object_generation(void)
{
    reg_t flags = spin_lock_irqsave(&object_generation_lock);
    u32 generation = next_generation(object_generation);

    object_generation = generation;
    spin_unlock_irqrestore(&object_generation_lock, flags);
    return generation;
}
static u32 make_handle(u32 index, u32 generation)
{
    return (generation << 8) | (index + 1);
}
static int decode_handle(u32 handle, u32 limit, u32 *index, u32 *generation)
{
    u32 low = handle & TGPU_HANDLE_INDEX_MASK;
    if (!low || low > limit) {
        return -1;
    }
    *index = low - 1;
    *generation = handle >> 8;
    return *generation ? 0 : -1;
}
static TgpuKmdContext *get_context_identity(TgpuContext handle)
{
    u32 index;
    u32 generation;
    TaskControlBlock *owner = task_current();
    TgpuKmdContext *context = NULL;
    reg_t flags;
    if (!owner || decode_handle(handle, TGPU_MAX_CONTEXTS,
                                &index, &generation) != 0) {
        return NULL;
    }
    flags = spin_lock_irqsave(&contexts_lock);
    if (contexts[index].active && !contexts[index].closing &&
        contexts[index].generation == generation &&
        contexts[index].owner == owner) {
        context = &contexts[index];
    }
    spin_unlock_irqrestore(&contexts_lock, flags);
    return context;
}
static TgpuKmdContext *get_context(TgpuContext handle)
{
    TgpuKmdContext *context = get_context_identity(handle);

    return context && context->resources_active ? context : NULL;
}
#define DEFINE_CONTEXT_HANDLE_GETTER(name, type, field, limit) \
static type *name(TgpuKmdContext *context, u32 handle) \
{ \
    u32 index; \
    u32 generation; \
    if (!context || decode_handle(handle, limit, &index, &generation) != 0 || \
        !context->field[index].active || \
        context->field[index].generation != generation) { \
        return NULL; \
    } \
    return &context->field[index]; \
}
static TgpuKmdMemory *get_memory(TgpuKmdContext *context, TgpuMemory handle)
{
    u32 index;
    u32 generation;

    if (!context || decode_handle(handle, TGPU_MAX_MEMORY_OBJECTS,
                                  &index, &generation) != 0 ||
        !context->memory[index].active ||
        context->memory[index].generation != generation ||
        (context->memory[index].pool_owned &&
         !context->memory[index].pool_lease)) {
        return NULL;
    }
    return &context->memory[index];
}
DEFINE_CONTEXT_HANDLE_GETTER(get_mem_pool, TgpuKmdMemPool, mem_pools,
                             TGPU_MAX_MEM_POOLS)
static TgpuKmdHostMemory *get_host_memory(TgpuKmdContext *context,
                                          TgpuHostMemory handle,
                                          u32 *object_index)
{
    u32 index;
    u32 generation;
    if (!context ||
        decode_handle(handle, TGPU_MAX_HOST_REGIONS,
                      &index, &generation) != 0 ||
        !context->host_memory[index].active ||
        context->host_memory[index].generation != generation) {
        return NULL;
    }
    if (object_index) {
        *object_index = index;
    }
    return &context->host_memory[index];
}
static TgpuKmdHostMemory *find_host_range(TgpuKmdContext *context,
                                          u64 address, u64 size,
                                          u32 *object_index)
{
    if (!context || !size || address + size < address) {
        return NULL;
    }
    for (u32 index = 0; index < TGPU_MAX_HOST_REGIONS; index++) {
        TgpuKmdHostMemory *host = &context->host_memory[index];
        u64 offset;
        if (!host->active || address < host->user_ptr) {
            continue;
        }
        offset = address - host->user_ptr;
        if (offset > host->size || size > host->size - offset) {
            continue;
        }
        if (object_index) {
            *object_index = index;
        }
        return host;
    }
    return NULL;
}
static bool host_physical_overlap(u64 physical, u64 size,
                                  const TgpuHostBacking *backing)
{
    return physical < backing->physical_address + backing->size &&
           backing->physical_address < physical + size;
}
static bool host_pin_contains_page(const TgpuNoncontigPin *pin, u64 page)
{
    const u64 *pages = pin->pages.cpu_addr;
    u32 low = 0;
    u32 high = pin->page_count;

    while (low < high) {
        u32 middle = low + (high - low) / 2U;
        if (pages[middle] < page) low = middle + 1U;
        else high = middle;
    }
    return low < pin->page_count && pages[low] == page;
}
static bool host_noncontig_overlap_locked(u64 physical, u64 size)
{
    u64 first = physical & ~(u64)(PAGE_SIZE - 1);
    u64 last = (physical + size - 1U) & ~(u64)(PAGE_SIZE - 1);

    for (u32 i = 1; i <= TGPU_MAX_HOST_BACKINGS; i++) {
        TgpuNoncontigPin *pin = &host_noncontig_pins[i];
        if (!pin->active) continue;
        for (u64 page = first;; page += PAGE_SIZE) {
            if (host_pin_contains_page(pin, page)) return true;
            if (page == last) break;
        }
    }
    return false;
}
static void host_noncontig_detach(u16 index)
{
    TgpuNoncontigPin pin = { 0 };
    reg_t flags;

    if (!index) return;
    flags = spin_lock_irqsave(&host_backing_lock);
    pin = host_noncontig_pins[index];
    memset(&host_noncontig_pins[index], 0,
           sizeof(host_noncontig_pins[index]));
    spin_unlock_irqrestore(&host_backing_lock, flags);
    if (pin.active) dma_free_pages(&pin.pages);
}
static int host_noncontig_attach(TaskControlBlock *owner, u64 address,
                                 u64 size, u16 *pin_index)
{
    DmaBuffer buffer = { 0 };
    u64 first = address & ~(u64)(PAGE_SIZE - 1);
    u64 last = (address + size - 1U) & ~(u64)(PAGE_SIZE - 1);
    u32 count = (last - first) / PAGE_SIZE + 1U;
    u32 order = 0;
    u64 *pages;
    u16 slot = 0;
    reg_t flags;

    while (((u64)PAGE_SIZE << order) < (u64)count * sizeof(u64)) {
        order++;
    }
    if (dma_alloc_pages(order, &buffer) != 0) {
        return TGPU_ERROR_NO_MEMORY;
    }
    pages = buffer.cpu_addr;
    for (u32 i = 0; i < count; i++) {
        u64 physical;
        if (PageTable_user_range(&owner->pagetable,
                first + (u64)i * PAGE_SIZE, 1, PTE_R | PTE_W,
                &physical, NULL) != 0) {
            dma_free_pages(&buffer);
            return TGPU_ERROR_INVALID;
        }
        pages[i] = physical;
    }
    /* Registration is cold.  Sorting outside the metadata lock enables
     * bounded binary searches when later aliases arrive. */
    for (u32 i = 1; i < count; i++) {
        u64 value = pages[i];
        u32 j = i;
        while (j && pages[j - 1U] > value) {
            pages[j] = pages[j - 1U];
            j--;
        }
        pages[j] = value;
    }
    flags = spin_lock_irqsave(&host_backing_lock);
    for (u32 i = 0; i < count; i++) {
        for (u32 j = 1; j <= TGPU_MAX_HOST_BACKINGS; j++) {
            if ((host_backings[j].active &&
                 host_physical_overlap(pages[i], PAGE_SIZE,
                                       &host_backings[j])) ||
                (host_noncontig_pins[j].active &&
                 host_pin_contains_page(&host_noncontig_pins[j], pages[i]))) {
                spin_unlock_irqrestore(&host_backing_lock, flags);
                dma_free_pages(&buffer);
                return TGPU_ERROR_NOT_SUPPORTED;
            }
        }
    }
    for (u16 i = 1; i <= TGPU_MAX_HOST_BACKINGS; i++) {
        if (!host_noncontig_pins[i].active) {
            slot = i;
            break;
        }
    }
    if (slot) {
        host_noncontig_pins[slot] = (TgpuNoncontigPin) {
            .active = true,
            .owner = owner,
            .page_count = count,
            .pages = buffer,
        };
    }
    spin_unlock_irqrestore(&host_backing_lock, flags);
    if (!slot) {
        dma_free_pages(&buffer);
        return TGPU_ERROR_BUSY;
    }
    *pin_index = slot;
    return TGPU_SUCCESS;
}
/* Physical page inspection is required even for an unregistered pointer:
 * otherwise an alias of pinned RAM could silently enter the bounce path. */
static int host_check_unregistered_alias(TaskControlBlock *owner,
                                         u64 address, u64 size,
                                         u8 required_permissions)
{
    u64 end;
    u64 page;
    reg_t flags;

    if (!owner || !size || address > ~(u64)0 - size) {
        return TGPU_ERROR_INVALID;
    }
    end = address + size;
    flags = spin_lock_irqsave(&host_backing_lock);
    for (page = address & ~(u64)(PAGE_SIZE - 1); page < end;
         page += PAGE_SIZE) {
        u64 physical;
        u64 first = address > page ? address : page;
        u64 last = end < page + PAGE_SIZE ? end : page + PAGE_SIZE;
        if (PageTable_user_range(&owner->pagetable, page, 1,
                                 required_permissions,
                                 &physical, NULL) != 0) {
            spin_unlock_irqrestore(&host_backing_lock, flags);
            return TGPU_ERROR_INVALID;
        }
        for (u32 i = 1; i <= TGPU_MAX_HOST_BACKINGS; i++) {
            if (host_backings[i].active &&
                host_physical_overlap(physical + first - page,
                                      last - first,
                                      &host_backings[i])) {
                spin_unlock_irqrestore(&host_backing_lock, flags);
                return TGPU_ERROR_NOT_SUPPORTED;
            }
        }
        if (host_noncontig_overlap_locked(physical + first - page,
                                          last - first)) {
            spin_unlock_irqrestore(&host_backing_lock, flags);
            return TGPU_ERROR_NOT_SUPPORTED;
        }
    }
    spin_unlock_irqrestore(&host_backing_lock, flags);
    return TGPU_SUCCESS;
}
static int host_backing_attach(TaskControlBlock *owner, u64 physical,
                               u64 size, bool allocated, u64 user_ptr,
                               u64 mapped_size, const DmaBuffer *buffer,
                               u16 *backing_index)
{
    u16 match = 0;
    u16 free_index = 0;
    reg_t flags;

    if (!owner || !size || physical > ~(u64)0 - size) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&host_backing_lock);
    if (host_noncontig_overlap_locked(physical, size)) {
        spin_unlock_irqrestore(&host_backing_lock, flags);
        return TGPU_ERROR_NOT_SUPPORTED;
    }
    for (u16 i = 1; i <= TGPU_MAX_HOST_BACKINGS; i++) {
        TgpuHostBacking *backing = &host_backings[i];
        if (!backing->active) {
            if (!free_index) free_index = i;
            continue;
        }
        if (!host_physical_overlap(physical, size, backing)) continue;
        if (allocated || backing->owner != owner ||
            physical < backing->physical_address ||
            size > backing->size - (physical - backing->physical_address) ||
            match) {
            spin_unlock_irqrestore(&host_backing_lock, flags);
            return TGPU_ERROR_NOT_SUPPORTED;
        }
        match = i;
    }
    if (!match && !free_index) {
        spin_unlock_irqrestore(&host_backing_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    if (!match) {
        match = free_index;
        host_backings[match] = (TgpuHostBacking) {
            .active = true,
            .allocated = allocated,
            .owner = owner,
            .physical_address = physical,
            .size = size,
            .user_ptr = user_ptr,
            .mapped_size = mapped_size,
            .buffer = buffer ? *buffer : (DmaBuffer){ 0 },
        };
    }
    host_backings[match].attachments++;
    *backing_index = match;
    spin_unlock_irqrestore(&host_backing_lock, flags);
    return TGPU_SUCCESS;
}

static bool managed_range_intersects_locked(const TgpuKmdContext *context,
                                            u64 address, u64 size)
{
    u64 end = address + size;

    if (!context || !size || end < address) {
        return false;
    }
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        const TgpuKmdMemory *memory = &context->memory[index];

        if (memory->active && memory->managed &&
            address < memory->gpu_va + memory->mapped_size &&
            memory->gpu_va < end) {
            return true;
        }
    }
    return false;
}
static void host_region_put_locked(TgpuKmdContext *context, int index)
{
    if (context && index >= 0 && index < TGPU_MAX_HOST_REGIONS &&
        context->host_memory[index].active &&
        context->host_memory[index].inflight) {
        context->host_memory[index].inflight--;
    }
}
static void host_completion_put_locked(u16 index)
{
    TgpuHostCompletion *completion;

    if (!index || index > TGPU_MAX_HOST_COMPLETIONS) {
        return;
    }
    completion = &host_completions[index];
    if (completion->active && completion->refs && !--completion->refs) {
        /* Every predecessor reference was released at terminal transition. */
        memset(completion, 0, sizeof(*completion));
    }
}
static void host_completion_finish_locked(u16 index, int status)
{
    TgpuHostCompletion *completion;

    if (!index || index > TGPU_MAX_HOST_COMPLETIONS) {
        return;
    }
    completion = &host_completions[index];
    if (!completion->active || completion->terminal) {
        return;
    }
    completion->terminal = true;
    completion->status = status;
    for (u32 i = 0; i < completion->predecessor_count; i++) {
        host_completion_put_locked(completion->predecessors[i]);
    }
    completion->predecessor_count = 0;
    host_completion_put_locked(index); /* producer reference */
}
static int host_completion_ready_locked(u16 index)
{
    TgpuHostCompletion *completion;

    if (!index || index > TGPU_MAX_HOST_COMPLETIONS ||
        !host_completions[index].active) {
        return TGPU_ERROR_STALE;
    }
    completion = &host_completions[index];
    if (completion->context_generation != completion->context->generation ||
        completion->resource_epoch != completion->context->resource_epoch) {
        return TGPU_ERROR_STALE;
    }
    for (u32 i = 0; i < completion->predecessor_count; i++) {
        TgpuHostCompletion *before =
            &host_completions[completion->predecessors[i]];
        if (!before->active) {
            return TGPU_ERROR_STALE;
        }
        if (!before->terminal) {
            return TGPU_ERROR_NOT_READY;
        }
        if (before->status != TGPU_SUCCESS) {
            return before->status;
        }
    }
#if RVOS_SHARED_HOST_FIXTURE
    if (host_backings[completion->backing_index].hold_device_mask &
        (1U << completion->context->device_ordinal)) {
        return TGPU_ERROR_NOT_READY;
    }
#endif
    return TGPU_SUCCESS;
}
static int host_completion_ready(u16 index)
{
    reg_t flags = spin_lock_irqsave(&host_backing_lock);
    int status = host_completion_ready_locked(index);
    spin_unlock_irqrestore(&host_backing_lock, flags);
    return status;
}
static void host_completion_publish(u16 index)
{
    if (index) {
        reg_t flags = spin_lock_irqsave(&host_backing_lock);
        if (host_completions[index].active) {
            host_completions[index].published = true;
        }
        spin_unlock_irqrestore(&host_backing_lock, flags);
    }
}
static void host_completion_finish(u16 index, int status)
{
    if (index) {
        reg_t flags = spin_lock_irqsave(&host_backing_lock);
        host_completion_finish_locked(index, status);
        spin_unlock_irqrestore(&host_backing_lock, flags);
    }
}
/* Reclaim only successful terminal frontier references.  Pending children
 * keep their own predecessor refs, and failed frontier records stay visible
 * so later access returns the original error. */
static void host_prune_success_frontiers_locked(void)
{
    for (u32 b = 1; b <= TGPU_MAX_HOST_BACKINGS; b++) {
        TgpuHostBacking *backing = &host_backings[b];
        u32 kept = 0;
        if (!backing->active) continue;
        if (backing->last_writer) {
            TgpuHostCompletion *writer =
                &host_completions[backing->last_writer];
            if (writer->active && writer->terminal &&
                writer->status == TGPU_SUCCESS) {
                host_completion_put_locked(backing->last_writer);
                backing->last_writer = 0;
            }
        }
        for (u32 i = 0; i < backing->reader_count; i++) {
            u16 index = backing->readers[i];
            TgpuHostCompletion *reader = &host_completions[index];
            if (reader->active && reader->terminal &&
                reader->status == TGPU_SUCCESS) {
                host_completion_put_locked(index);
            } else {
                backing->readers[kept++] = index;
            }
        }
        backing->reader_count = kept;
    }
}
/* Caller holds its own vm_lock.  Its stream ticket is reserved conceptually
 * before publication, and the global lock serializes admission across cards.
 * A failed admission preserves accepted work and queue order; capacity
 * pressure may reclaim only terminal-success frontier bookkeeping. */
static int host_access_reserve_locked(TgpuKmdContext *context,
                                      u16 backing_index, bool write,
                                      TgpuTimelinePoint point,
                                      u16 *completion_index)
{
    TgpuHostBacking *backing;
    TgpuHostCompletion *completion = NULL;
    u16 predecessors[TGPU_HOST_MAX_PREDECESSORS];
    u32 predecessor_count = 0;
    u16 free_index = 0;
    reg_t flags;

    if (!backing_index || backing_index > TGPU_MAX_HOST_BACKINGS ||
        !completion_index) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&host_backing_lock);
    backing = &host_backings[backing_index];
    if (!backing->active || backing->owner != context->owner) {
        spin_unlock_irqrestore(&host_backing_lock, flags);
        return TGPU_ERROR_STALE;
    }
    if (backing->last_writer) {
        TgpuHostCompletion *last =
            &host_completions[backing->last_writer];
        if (last->terminal && last->status != TGPU_SUCCESS) {
            int status = last->status;
            spin_unlock_irqrestore(&host_backing_lock, flags);
            return status;
        }
        if (!last->terminal) {
            predecessors[predecessor_count++] = backing->last_writer;
        }
    }
    if (write) {
        for (u32 i = 0; i < backing->reader_count; i++) {
            TgpuHostCompletion *reader =
                &host_completions[backing->readers[i]];
            if (reader->terminal && reader->status != TGPU_SUCCESS) {
                int status = reader->status;
                spin_unlock_irqrestore(&host_backing_lock, flags);
                return status;
            }
            if (!reader->terminal) {
                predecessors[predecessor_count++] = backing->readers[i];
            }
        }
    } else {
        u32 live = 0;
        for (u32 i = 0; i < backing->reader_count; i++) {
            TgpuHostCompletion *reader =
                &host_completions[backing->readers[i]];
            if (reader->terminal && reader->status != TGPU_SUCCESS) {
                int status = reader->status;
                spin_unlock_irqrestore(&host_backing_lock, flags);
                return status;
            }
            live += !reader->terminal;
        }
        if (live >= TGPU_HOST_MAX_READERS) {
            spin_unlock_irqrestore(&host_backing_lock, flags);
            return TGPU_ERROR_BUSY;
        }
    }
    for (u32 attempt = 0; attempt < 2U && !free_index; attempt++) {
        for (u16 i = 1; i <= TGPU_MAX_HOST_COMPLETIONS; i++) {
            if (!host_completions[i].active) {
                free_index = i;
                break;
            }
        }
        if (!free_index && !attempt) host_prune_success_frontiers_locked();
    }
    if (!free_index) {
        spin_unlock_irqrestore(&host_backing_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    completion = &host_completions[free_index];
    memset(completion, 0, sizeof(*completion));
    completion->active = true;
    completion->write = write;
    completion->refs = 2; /* producer + backing */
    completion->backing_index = backing_index;
    completion->context = context;
    completion->context_generation = context->generation;
    completion->resource_epoch = context->resource_epoch;
    completion->point = point;
    completion->predecessor_count = predecessor_count;
    for (u32 i = 0; i < predecessor_count; i++) {
        completion->predecessors[i] = predecessors[i];
        host_completions[predecessors[i]].refs++;
    }
    if (write) {
        for (u32 i = 0; i < backing->reader_count; i++) {
            host_completion_put_locked(backing->readers[i]);
        }
        backing->reader_count = 0;
        host_completion_put_locked(backing->last_writer);
        backing->last_writer = free_index;
    } else {
        u32 kept = 0;
        for (u32 i = 0; i < backing->reader_count; i++) {
            u16 old = backing->readers[i];
            if (host_completions[old].terminal &&
                host_completions[old].status == TGPU_SUCCESS) {
                host_completion_put_locked(old);
            } else {
                backing->readers[kept++] = old;
            }
        }
        backing->reader_count = kept;
        backing->readers[backing->reader_count++] = free_index;
    }
    *completion_index = free_index;
    spin_unlock_irqrestore(&host_backing_lock, flags);
    return TGPU_SUCCESS;
}
static void host_access_cancel(u16 index)
{
    reg_t flags;
    TgpuHostCompletion *completion;
    TgpuHostBacking *backing;

    if (!index) return;
    flags = spin_lock_irqsave(&host_backing_lock);
    completion = &host_completions[index];
    backing = &host_backings[completion->backing_index];
    if (completion->active && !completion->terminal) {
        if (completion->write) {
            backing->last_writer = 0;
            backing->reader_count = 0;
            for (u32 i = 0; i < completion->predecessor_count; i++) {
                u16 before = completion->predecessors[i];
                TgpuHostCompletion *prior = &host_completions[before];
                if (prior->write) {
                    backing->last_writer = before;
                } else {
                    backing->readers[backing->reader_count++] = before;
                }
                prior->refs++; /* restored backing reference */
            }
        } else {
            for (u32 i = 0; i < backing->reader_count; i++) {
                if (backing->readers[i] == index) {
                    for (u32 j = i + 1; j < backing->reader_count; j++) {
                        backing->readers[j - 1] = backing->readers[j];
                    }
                    backing->reader_count--;
                    break;
                }
            }
        }
        for (u32 i = 0; i < completion->predecessor_count; i++) {
            host_completion_put_locked(completion->predecessors[i]);
        }
        memset(completion, 0, sizeof(*completion));
    }
    spin_unlock_irqrestore(&host_backing_lock, flags);
}
static void host_backing_detach(u16 index)
{
    TgpuHostBacking old = { 0 };
    reg_t flags;

    if (!index) {
        return;
    }
    flags = spin_lock_irqsave(&host_backing_lock);
    TgpuHostBacking *backing = &host_backings[index];
    if (backing->active && backing->attachments &&
        !--backing->attachments) {
        for (u32 i = 0; i < backing->reader_count; i++) {
            host_completion_put_locked(backing->readers[i]);
        }
        host_completion_put_locked(backing->last_writer);
        old = *backing;
        memset(backing, 0, sizeof(*backing));
    }
    spin_unlock_irqrestore(&host_backing_lock, flags);
    if (old.allocated) {
        PageTable_unmap_range(&old.owner->pagetable,
                              old.user_ptr, old.mapped_size);
        dma_free_pages(&old.buffer);
    }
}
DEFINE_CONTEXT_HANDLE_GETTER(get_reservation, TgpuKmdReservation,
                             reservations, TGPU_MAX_RESERVATIONS)
static TgpuKmdStream *get_stream(TgpuKmdContext *context,
                                TgpuStream handle)
{
    u32 index;
    u32 generation;
    if (!context || handle == TGPU_STREAM_DEFAULT ||
        decode_handle(handle, TGPU_MAX_STREAMS,
                      &index, &generation) != 0 ||
        !context->streams[index].active ||
        context->streams[index].generation != generation) {
        return NULL;
    }
    return &context->streams[index];
}
static TgpuStreamQueue *get_stream_queue(TgpuKmdContext *context,
                                         TgpuStream handle)
{
    TgpuKmdStream *stream;
    if (!context) {
        return NULL;
    }
    if (handle == TGPU_STREAM_DEFAULT) {
        return &context->default_queue;
    }
    stream = get_stream(context, handle);
    return stream ? &stream->queue : NULL;
}
static u32 stream_handle_generation(TgpuStream handle)
{
    return handle == TGPU_STREAM_DEFAULT ? 0 : handle >> 8;
}
static TgpuTimelinePoint stream_queue_point(TgpuKmdContext *context,
                                            TgpuStream stream,
                                            TgpuStreamQueue *queue)
{
    TgpuTimelinePoint point = {
        .stream = stream,
        .stream_generation = stream_handle_generation(stream),
        .reset_generation = gpu_reset_generation(context->device),
        .ticket = queue ? queue->next_ticket : 0,
    };
    return point;
}
static TgpuStreamQueue *get_point_queue(TgpuKmdContext *context,
                                        const TgpuTimelinePoint *point,
                                        bool allow_retiring)
{
    u32 index;
    u32 generation;
    if (!context || !point) {
        return NULL;
    }
    if (point->stream == TGPU_STREAM_DEFAULT) {
        return &context->default_queue;
    }
    if (decode_handle(point->stream, TGPU_MAX_STREAMS,
                      &index, &generation) != 0 ||
        generation != point->stream_generation ||
        context->streams[index].generation != generation ||
        (!context->streams[index].active &&
         !(allow_retiring && context->streams[index].retiring))) {
        return NULL;
    }
    return &context->streams[index].queue;
}
DEFINE_CONTEXT_HANDLE_GETTER(get_event, TgpuKmdEvent, events,
                             TGPU_MAX_EVENTS)
DEFINE_CONTEXT_HANDLE_GETTER(get_graph_exec, TgpuKmdGraphExec, graph_execs,
                             TGPU_MAX_GRAPH_EXECS)
#undef DEFINE_CONTEXT_HANDLE_GETTER
static int wait_optional_fence(GpuFence *fence)
{
    int status;
    if (!fence || !fence->seqno) {
        return TGPU_SUCCESS;
    }
    status = gpu_wait_fence(fence->device, fence, TGPU_TIMEOUT_DEFAULT);
    if (status == 0) {
        return TGPU_SUCCESS;
    }
    if (status == -3) {
        return TGPU_ERROR_TIMEOUT;
    }
    if (status == -4) {
        return TGPU_ERROR_STALE;
    }
    return TGPU_ERROR_EXECUTION;
}
static int query_optional_fence(GpuFence *fence)
{
    int status;
    if (!fence || !fence->seqno) {
        return TGPU_SUCCESS;
    }
    status = gpu_query_fence(fence->device, fence);
    if (status == 0) {
        return TGPU_SUCCESS;
    }
    if (status == 1) {
        return TGPU_ERROR_NOT_READY;
    }
    if (status == -4) {
        return TGPU_ERROR_STALE;
    }
    return TGPU_ERROR_EXECUTION;
}
/* A CUDA-style stream is represented by a software FIFO.  Hardware still
 * exposes one physical ring, so the scheduler publishes one FIFO head at a
 * time and records the returned hardware fence in the software work item. */
static TgpuStreamWork *stream_queue_first_unsubmitted(
    TgpuStreamQueue *queue)
{
    if (!queue) {
        return NULL;
    }
    for (u32 offset = 0; offset < queue->count; offset++) {
        TgpuStreamWork *work = &queue->work[
            (queue->head + offset) % TGPU_STREAM_QUEUE_DEPTH];
        if (work->active && !work->submitted) {
            return work;
        }
    }
    return NULL;
}
static bool stream_queue_has_unsubmitted_before(TgpuStreamQueue *queue,
                                                u64 enqueue_order)
{
    if (!queue) {
        return false;
    }
    for (u32 offset = 0; offset < queue->count; offset++) {
        TgpuStreamWork *work = &queue->work[
            (queue->head + offset) % TGPU_STREAM_QUEUE_DEPTH];
        if (work->active && !work->submitted &&
            work->enqueue_order < enqueue_order) {
            return true;
        }
    }
    return false;
}
static TgpuStreamQueue *stream_queue_by_slot(TgpuKmdContext *context,
                                             u32 slot,
                                             TgpuStream *handle,
                                             u32 *flags,
                                             int *priority)
{
    if (!context || slot > TGPU_MAX_STREAMS) {
        return NULL;
    }
    if (slot == 0) {
        if (handle) {
            *handle = TGPU_STREAM_DEFAULT;
        }
        if (flags) {
            *flags = 0;
        }
        if (priority) {
            *priority = TGPU_STREAM_PRIORITY_LEAST;
        }
        return &context->default_queue;
    }
    TgpuKmdStream *stream = &context->streams[slot - 1];
    if (!stream->active && !stream->retiring) {
        return NULL;
    }
    if (handle) {
        *handle = make_handle(slot - 1, stream->generation);
    }
    if (flags) {
        *flags = stream->flags;
    }
    if (priority) {
        *priority = stream->priority;
    }
    return &stream->queue;
}
static int timeline_point_status_locked(TgpuKmdContext *context,
                                        const TgpuTimelinePoint *point)
{
    TgpuStreamQueue *queue;
    if (!point || !point->ticket) {
        return TGPU_SUCCESS;
    }
    if (point->reset_generation != gpu_reset_generation(context->device)) {
        return TGPU_ERROR_STALE;
    }
    queue = get_point_queue(context, point, true);
    if (!queue || point->ticket > queue->next_ticket) {
        return TGPU_ERROR_STALE;
    }
    if (queue->error_ticket && queue->error_ticket <= point->ticket) {
        return queue->error_status;
    }
    return queue->completed_ticket >= point->ticket
         ? TGPU_SUCCESS : TGPU_ERROR_NOT_READY;
}
static void event_marker_complete_locked(TgpuKmdContext *context,
                                         TgpuStreamWork *work,
                                         int status)
{
    TgpuKmdEvent *event;
    volatile u64 *timestamps;
    if (!context || !work || work->kind != TGPU_STREAM_WORK_EVENT) {
        return;
    }
    event = get_event(context, work->event);
    if (!event || event->record_generation !=
                  work->event_record_generation) {
        return;
    }
    event->status = status;
    event->timestamp_valid = false;
    if (status != TGPU_SUCCESS ||
        (event->flags & TGPU_EVENT_DISABLE_TIMING) ||
        work->timestamp_index >= TGPU_EVENT_TIMESTAMP_SLOTS ||
        !context->event_timestamps.cpu_addr) {
        return;
    }
    timestamps = context->event_timestamps.cpu_addr;
    event->timestamp_ns = __atomic_load_n(
        &timestamps[work->timestamp_index], __ATOMIC_ACQUIRE);
    event->timestamp_valid = true;
}
static void mem_pool_marker_complete_locked(TgpuKmdContext *context,
                                            TgpuStreamWork *work,
                                            int status)
{
    TgpuKmdMemory *memory;

    if (!context || !work || work->kind != TGPU_STREAM_WORK_MEMPOOL ||
        work->pool_memory_index >= TGPU_MAX_MEMORY_OBJECTS) {
        return;
    }
    memory = &context->memory[work->pool_memory_index];
    if (!memory->active ||
        memory->pool_lease_generation != work->pool_lease_generation) {
        return;
    }
    if (work->pool_marker == TGPU_MEMPOOL_MARK_FREE) {
        memory->pool_free_completed = status == TGPU_SUCCESS;
        memory->pool_terminal_status = status;
        if (memory->pool_async_destroy) {
            (void)mem_pool_release_block_locked(
                context, work->pool_memory_index);
        }
    } else if (work->pool_marker == TGPU_MEMPOOL_MARK_ALLOC &&
               status != TGPU_SUCCESS) {
        memory->pool_terminal_status = status;
    }
}
static int stream_work_dependency_status_locked(TgpuKmdContext *context,
                                                 TgpuStreamWork *work)
{
    int result = TGPU_SUCCESS;
    for (u32 i = 0; i < work->dependency_count; i++) {
        int status = timeline_point_status_locked(
            context, &work->dependencies[i]);
        if (status < TGPU_SUCCESS && status != TGPU_ERROR_NOT_READY) {
            return status;
        }
        if (status == TGPU_ERROR_NOT_READY) result = status;
    }
    if (work->host_wait_completion) {
        int status = host_completion_ready(work->host_wait_completion);
        if (status < TGPU_SUCCESS && status != TGPU_ERROR_NOT_READY) {
            return status;
        }
        if (status == TGPU_ERROR_NOT_READY) result = status;
    }
    for (u32 i = 0; i < work->host_graph_wait_count; i++) {
        int status = host_completion_ready(work->host_graph_wait[i]);
        if (status < TGPU_SUCCESS && status != TGPU_ERROR_NOT_READY) {
            return status;
        }
        if (status == TGPU_ERROR_NOT_READY) result = status;
    }
    return result;
}
static void stream_work_mark_failed_locked(TgpuKmdContext *context,
                                           TgpuStreamQueue *queue,
                                           TgpuStreamWork *work,
                                           int status)
{
    work->submitted = true;
    work->fence.status = status;
    queue->submitted_ticket = work->ticket;
    if (work->async_copy_index >= 0) {
        TgpuAsyncCopy *copy = &context->async_copies[work->async_copy_index];
        if (copy->active) {
            copy->submitted = true;
            copy->fence = work->fence;
        }
    }
}
static void stream_queue_poll_locked(TgpuKmdContext *context,
                                     TgpuStreamQueue *queue)
{
    while (queue && queue->count) {
        TgpuStreamWork *work = &queue->work[queue->head];
        int status;
        if (!work->active || !work->submitted) {
            break;
        }
        status = work->fence.seqno
               ? query_optional_fence(&work->fence)
               : work->fence.status;
        if (status == TGPU_ERROR_NOT_READY) {
            break;
        }
        if (queue->error_ticket && queue->error_ticket < work->ticket) {
            status = queue->error_status;
        }
        if (work->async_copy_index >= 0) {
            TgpuAsyncCopy *copy =
                &context->async_copies[work->async_copy_index];
            if (copy->active && copy->ticket == work->ticket) {
                copy->work_terminal = true;
                copy->terminal_status = status;
            }
        }
        event_marker_complete_locked(context, work, status);
        mem_pool_marker_complete_locked(context, work, status);
        if (work->host_finish_completion) {
            host_completion_finish(work->host_finish_completion, status);
        }
        for (u32 i = 0; i < work->host_graph_finish_count; i++) {
            host_completion_finish(work->host_graph_finish[i], status);
        }
        if (work->kind == TGPU_STREAM_WORK_GRAPH) {
            TgpuKmdGraphExec *executable = get_graph_exec(
                context, work->graph_exec);
            if (executable && executable->inflight) {
                executable->inflight--;
            }
        }
        queue->completed_ticket = work->ticket;
        if (status != TGPU_SUCCESS && !queue->error_ticket) {
            queue->error_ticket = work->ticket;
            queue->error_status = status;
        }
        memset(work, 0, sizeof(*work));
        work->async_copy_index = -1;
        queue->head = (queue->head + 1) % TGPU_STREAM_QUEUE_DEPTH;
        queue->count--;
    }
}
static bool stream_implicit_dependency_ready_locked(
    TgpuKmdContext *context, TgpuStream stream, u32 flags,
    const TgpuStreamWork *work)
{
    if (stream == TGPU_STREAM_DEFAULT) {
        for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
            TgpuKmdStream *other = &context->streams[index];
            if ((other->active || other->retiring) &&
                !(other->flags & TGPU_STREAM_NON_BLOCKING) &&
                stream_queue_has_unsubmitted_before(
                    &other->queue, work->enqueue_order)) {
                return false;
            }
        }
        return true;
    }
    if (!(flags & TGPU_STREAM_NON_BLOCKING) &&
        stream_queue_has_unsubmitted_before(&context->default_queue,
                                            work->enqueue_order)) {
        return false;
    }
    return true;
}
/* An instantiated graph is appended to one software stream with a shared
 * batch_id.  Its descriptors are copied into one KMD-owned, DMA-visible IB;
 * the hardware ring receives only an INDIRECT {address,count} descriptor.
 * Every software ticket shares the outer descriptor's final hardware fence,
 * matching the AMDGPU IB / NVIDIA GPFIFO submission shape. */
static int stream_submit_graph_batch_locked(TgpuKmdContext *context,
                                            TgpuStreamQueue *queue,
                                            TgpuStreamWork *first)
{
    TgpuStreamWork **works = context->graph_submit_works;
    TgpuGraphIbSlot *ib_slot = NULL;
    GPGPUCommand *ib_commands = NULL;
    GPGPUCommand outer;
    GpuTraceNodeList nodes = {
        .identities = context->graph_trace_nodes,
    };
    GpuTraceNodeList *trace_nodes = NULL;
    u64 ib_phys = 0;
    GpuFence fence;
    u32 first_offset = 0;
    u32 count = 0;
    bool copy_engine;
    int status;
    if (!context || !queue || !first || !first->batch_id) {
        return -1;
    }
    copy_engine = first->command.opcode == GPGPU_CMD_DMA ||
                  first->command.opcode == GPGPU_CMD_DMA_2D ||
                  first->command.opcode == GPGPU_CMD_D2D;
    while (first_offset < queue->count &&
           &queue->work[(queue->head + first_offset) %
                        TGPU_STREAM_QUEUE_DEPTH] != first) {
        first_offset++;
    }
    for (u32 offset = first_offset;
         offset < queue->count && count < TGPU_GRAPH_RING_CHUNK;
         offset++) {
        TgpuStreamWork *work = &queue->work[
            (queue->head + offset) % TGPU_STREAM_QUEUE_DEPTH];
        if (!work->active || work->submitted ||
            work->batch_id != first->batch_id ||
            ((work->command.opcode == GPGPU_CMD_DMA ||
              work->command.opcode == GPGPU_CMD_DMA_2D ||
              work->command.opcode == GPGPU_CMD_D2D) != copy_engine)) {
            break;
        }
        if (count && stream_work_dependency_status_locked(context, work) !=
                     TGPU_SUCCESS) {
            break;
        }
        works[count++] = work;
    }
    if (!count) {
        return -1;
    }
    for (u32 scan = 0; scan < TGPU_GRAPH_IB_SLOTS; scan++) {
        u32 index = (context->graph_ib_cursor + scan) %
                    TGPU_GRAPH_IB_SLOTS;
        TgpuGraphIbSlot *candidate = &context->graph_ib_slots[index];
        if (candidate->in_use &&
            query_optional_fence(&candidate->fence) ==
                TGPU_ERROR_NOT_READY) {
            continue;
        }
        candidate->in_use = false;
        memset(&candidate->fence, 0, sizeof(candidate->fence));
        ib_slot = candidate;
        context->graph_ib_cursor = (index + 1U) % TGPU_GRAPH_IB_SLOTS;
        ib_commands = (GPGPUCommand *)((u8 *)context->graph_ib_pool.cpu_addr +
                      (u64)index * PAGE_SIZE);
        ib_phys = context->graph_ib_pool.phys_addr +
                  (u64)index * PAGE_SIZE;
        break;
    }
    if (!ib_slot || !ib_commands || !ib_phys) {
        return -3;
    }
    for (u32 index = 0; index < count; index++) {
        ib_commands[index] = works[index]->command;
        ib_commands[index].seqno = 0;
        if (gpu_trace_enabled(context->device)) {
            context->graph_trace_nodes[index] = works[index]->trace;
        }
    }
    if (gpu_trace_enabled(context->device)) {
        nodes.count = count;
        trace_nodes = &nodes;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    GpuTraceIdentity outer_identity = works[0]->trace;
    outer_identity.work_id = 0;
    memset(&outer, 0, sizeof(outer));
    if (copy_engine) {
        status = gpu_submit_batch_nodes_traced(
            context->device, ib_commands, context->graph_trace_nodes,
            NULL, count, &fence);
    } else {
        outer.version = GPGPU_CMD_VERSION;
        outer.opcode = GPGPU_CMD_INDIRECT;
        outer.kernel_addr = ib_phys;
        outer.grid_dim[0] = count;
        outer.flags = GPGPU_CMD_FLAG_VM | context->context_id;
        status = gpu_submit_batch_nodes_traced(
            context->device, &outer, &outer_identity, trace_nodes, 1,
            &fence);
    }
    if (status == -3) {
        return status;
    }
    if (status == 0) {
        ib_slot->in_use = true;
        ib_slot->fence = fence;
    }
    for (u32 index = 0; index < count; index++) {
        TgpuStreamWork *work = works[index];
        work->submitted = true;
        if (status == 0) {
            work->fence = fence;
            host_completion_publish(work->host_finish_completion);
            for (u32 h = 0; h < work->host_graph_finish_count; h++) {
                host_completion_publish(work->host_graph_finish[h]);
            }
        } else {
            work->fence.status = status == -2
                ? TGPU_ERROR_BUSY : TGPU_ERROR_EXECUTION;
        }
        if (work->async_copy_index >= 0) {
            TgpuAsyncCopy *copy =
                &context->async_copies[work->async_copy_index];
            if (copy->active) {
                copy->submitted = true;
                copy->fence = work->fence;
            }
        }
    }
    queue->submitted_ticket = works[count - 1]->ticket;
    if (status == 0) {
        queue->last_fence = fence;
    }
    return status;
}
static int stream_submit_resident_graph_locked(
    TgpuKmdContext *context, TgpuStreamQueue *queue, TgpuStreamWork *work)
{
    GPGPUCommand descriptors[TGPU_GRAPH_IB_CHUNKS];
    GpuTraceIdentity identities[TGPU_GRAPH_IB_CHUNKS];
    GpuTraceNodeList nodes[TGPU_GRAPH_IB_CHUNKS];
    GpuFence fence;
    u32 node_base = 0;
    bool trace_enabled;
    int status;
    if (!context || !queue || !work ||
        work->kind != TGPU_STREAM_WORK_GRAPH ||
        !work->graph_chunk_count ||
        work->graph_chunk_count > TGPU_GRAPH_IB_CHUNKS) {
        return -1;
    }
    trace_enabled = gpu_trace_enabled(context->device);
    memset(descriptors, 0, sizeof(descriptors));
    memset(nodes, 0, sizeof(nodes));
    for (u32 chunk = 0; chunk < work->graph_chunk_count; chunk++) {
        descriptors[chunk].version = GPGPU_CMD_VERSION;
        descriptors[chunk].opcode = GPGPU_CMD_INDIRECT;
        descriptors[chunk].kernel_addr = work->graph_ib_phys[chunk];
        descriptors[chunk].grid_dim[0] = work->graph_ib_count[chunk];
        descriptors[chunk].flags = GPGPU_CMD_FLAG_VM |
                                   context->context_id;
        if (chunk + 1U < work->graph_chunk_count) {
            descriptors[chunk].flags |= GPGPU_CMD_FLAG_NO_IRQ;
        }
        identities[chunk] = work->trace;
        identities[chunk].node_index = node_base;
        if (trace_enabled) {
            nodes[chunk].identities = &context->graph_trace_nodes[node_base];
            nodes[chunk].count = work->graph_ib_count[chunk];
            for (u32 node = 0; node < nodes[chunk].count; node++) {
                context->graph_trace_nodes[node_base + node] = work->trace;
                context->graph_trace_nodes[node_base + node].node_index =
                    node_base + node;
            }
        }
        node_base += work->graph_ib_count[chunk];
    }
    status = gpu_submit_batch_nodes_traced(
        context->device, descriptors, identities,
        trace_enabled ? nodes : NULL,
        work->graph_chunk_count, &fence);
    if (status == -3) {
        return status;
    }
    work->submitted = true;
    if (status == 0) {
        work->fence = fence;
        queue->last_fence = fence;
    } else {
        work->fence.status = status == -2
            ? TGPU_ERROR_BUSY : TGPU_ERROR_EXECUTION;
    }
    queue->submitted_ticket = work->ticket;
    return status;
}
static void stream_schedule_context_locked(TgpuKmdContext *context)
{
    const u32 slot_count = TGPU_MAX_STREAMS + 1U;
    if (!context || context->defer_stream_schedule) {
        return;
    }
    for (u32 slot = 0; slot < slot_count; slot++) {
        stream_queue_poll_locked(context, stream_queue_by_slot(
            context, slot, NULL, NULL, NULL));
    }
    for (u32 dispatched = 0;
         dispatched < slot_count * TGPU_STREAM_QUEUE_DEPTH;
         dispatched++) {
        TgpuStreamQueue *selected_queue = NULL;
        TgpuStreamWork *selected_work = NULL;
        u32 selected_slot = 0;
        int selected_priority = 0x7fffffff;
        for (u32 scan = 0; scan < slot_count; scan++) {
            u32 slot = (context->stream_schedule_cursor + scan) %
                       slot_count;
            TgpuStream handle;
            u32 flags;
            int priority;
            TgpuStreamQueue *queue = stream_queue_by_slot(
                context, slot, &handle, &flags, &priority);
            TgpuStreamWork *work =
                stream_queue_first_unsubmitted(queue);
            int dependency_status = work
                ? stream_work_dependency_status_locked(context, work)
                : TGPU_SUCCESS;
            if (work && queue->error_ticket &&
                queue->error_ticket < work->ticket) {
                dependency_status = queue->error_status;
            }
            if (work && dependency_status < TGPU_SUCCESS &&
                dependency_status != TGPU_ERROR_NOT_READY) {
                stream_work_mark_failed_locked(context, queue, work,
                                               dependency_status);
                stream_queue_poll_locked(context, queue);
                continue;
            }
            if (!work ||
                (selected_work && priority >= selected_priority) ||
                work->ticket > queue->completed_ticket + 1U ||
                dependency_status == TGPU_ERROR_NOT_READY ||
                !stream_implicit_dependency_ready_locked(
                    context, handle, flags, work)) {
                continue;
            }
            selected_queue = queue;
            selected_work = work;
            selected_slot = slot;
            selected_priority = priority;
        }
        if (!selected_work) {
            break;
        }
        if (selected_work->kind == TGPU_STREAM_WORK_GRAPH) {
            int status = stream_submit_resident_graph_locked(
                context, selected_queue, selected_work);
            if (status == -3) {
                break;
            }
            context->stream_schedule_cursor =
                (selected_slot + 1U) % slot_count;
            stream_queue_poll_locked(context, selected_queue);
            continue;
        }
        if (selected_work->batch_id) {
            int status = stream_submit_graph_batch_locked(
                context, selected_queue, selected_work);
            if (status == -3) {
                break;
            }
            context->stream_schedule_cursor =
                (selected_slot + 1U) % slot_count;
            stream_queue_poll_locked(context, selected_queue);
            continue;
        }
#if RVOS_SHARED_HOST_FIXTURE
        if (host_test_take_fault(selected_work->host_wait_completion,
                                 context->device_ordinal, true)) {
            stream_work_mark_failed_locked(
                context, selected_queue, selected_work,
                TGPU_ERROR_EXECUTION);
            stream_queue_poll_locked(context, selected_queue);
            continue;
        }
#endif
        GpuFence fence;
        int status;
#if RVOS_SHARED_HOST_FIXTURE
        if (host_test_take_fault(selected_work->host_wait_completion,
                                 context->device_ordinal, false)) {
            status = -1;
        } else
#endif
        status = gpu_submit_batch_traced(
            context->device, &selected_work->command,
            &selected_work->trace, 1, &fence);
        if (status == -3) {
            break;
        }
        selected_work->submitted = true;
        if (status == 0) {
            selected_work->fence = fence;
            host_completion_publish(selected_work->host_finish_completion);
            for (u32 h = 0;
                 h < selected_work->host_graph_finish_count; h++) {
                host_completion_publish(
                    selected_work->host_graph_finish[h]);
            }
            selected_queue->last_fence = fence;
            selected_queue->submitted_ticket = selected_work->ticket;
            if (selected_work->async_copy_index >= 0) {
                TgpuAsyncCopy *copy = &context->async_copies[
                    selected_work->async_copy_index];
                if (copy->active) {
                    copy->submitted = true;
                    copy->fence = fence;
                }
            }
        } else {
            stream_work_mark_failed_locked(
                context, selected_queue, selected_work,
                status == -2 ? TGPU_ERROR_BUSY : TGPU_ERROR_EXECUTION);
        }
        context->stream_schedule_cursor =
            (selected_slot + 1U) % slot_count;
        stream_queue_poll_locked(context, selected_queue);
    }
}
static int stream_enqueue_command_locked(TgpuKmdContext *context,
                                         TgpuStream stream,
                                         const GPGPUCommand *command,
                                         int async_copy_index,
                                         u64 *ticket, u32 node_index)
{
    TgpuStreamQueue *queue = get_stream_queue(context, stream);
    TgpuStreamWork *work;
    u32 tail;
    if (!queue || !command || queue->count >= TGPU_STREAM_QUEUE_DEPTH) {
        return queue ? TGPU_ERROR_BUSY : TGPU_ERROR_INVALID;
    }
    tail = (queue->head + queue->count) % TGPU_STREAM_QUEUE_DEPTH;
    work = &queue->work[tail];
    memset(work, 0, sizeof(*work));
    work->active = true;
    work->kind = TGPU_STREAM_WORK_COMMAND;
    work->ticket = ++queue->next_ticket;
    work->enqueue_order = ++context->stream_enqueue_order;
    work->batch_id = context->enqueue_batch_id;
    work->command = *command;
    gpu_trace_work_identity(context->device, context->context_id,
                            (u32)stream, work->ticket, node_index,
                            &work->trace);
    gpu_trace_stream_enqueue(context->device, &work->trace, command);
    work->async_copy_index = async_copy_index;
    work->dependency_count = queue->pending_dependency_count;
    for (u32 dependency = 0;
         dependency < work->dependency_count; dependency++) {
        work->dependencies[dependency] =
            queue->pending_dependencies[dependency];
    }
    queue->count++;
    if (ticket) {
        *ticket = work->ticket;
    }
    if (!context->defer_stream_schedule) {
        stream_schedule_context_locked(context);
    }
    return TGPU_SUCCESS;
}
static int stream_enqueue_resident_graph_locked(
    TgpuKmdContext *context, TgpuStream stream,
    TgpuGraphExecutable graph_exec, TgpuKmdGraphExec *executable)
{
    TgpuStreamQueue *queue = get_stream_queue(context, stream);
    TgpuStreamWork *work;
    u32 tail;
    if (!queue || !executable || !executable->resident ||
        !executable->chunk_count ||
        queue->count >= TGPU_STREAM_QUEUE_DEPTH) {
        return queue ? TGPU_ERROR_BUSY : TGPU_ERROR_INVALID;
    }
    tail = (queue->head + queue->count) % TGPU_STREAM_QUEUE_DEPTH;
    work = &queue->work[tail];
    memset(work, 0, sizeof(*work));
    work->active = true;
    work->kind = TGPU_STREAM_WORK_GRAPH;
    work->ticket = ++queue->next_ticket;
    work->enqueue_order = ++context->stream_enqueue_order;
    work->async_copy_index = -1;
    work->graph_exec = graph_exec;
    work->graph_chunk_count = executable->chunk_count;
    memcpy(work->graph_ib_phys, executable->ib_phys,
           sizeof(work->graph_ib_phys));
    memcpy(work->graph_ib_count, executable->ib_count,
           sizeof(work->graph_ib_count));
    gpu_trace_work_identity(context->device, context->context_id,
                            (u32)stream, work->ticket, 0,
                            &work->trace);
    GPGPUCommand trace_command = {
        .version = GPGPU_CMD_VERSION,
        .opcode = GPGPU_CMD_INDIRECT,
        .flags = GPGPU_CMD_FLAG_VM | context->context_id,
    };
    gpu_trace_stream_enqueue(context->device, &work->trace,
                             &trace_command);
    work->dependency_count = queue->pending_dependency_count;
    for (u32 dependency = 0;
         dependency < work->dependency_count; dependency++) {
        work->dependencies[dependency] =
            queue->pending_dependencies[dependency];
    }
    executable->inflight++;
    queue->count++;
    return TGPU_SUCCESS;
}
static int stream_enqueue_event_locked(TgpuKmdContext *context,
                                       TgpuStream stream,
                                       TgpuEvent event_handle,
                                       TgpuKmdEvent *event,
                                       u32 node_index)
{
    TgpuStreamQueue *queue = get_stream_queue(context, stream);
    TgpuStreamWork *work;
    volatile u64 *timestamps;
    u32 stream_slot = 0;
    u32 stream_index;
    u32 stream_generation;
    u32 tail;
    if (!context || !event || !queue ||
        !context->event_timestamps.cpu_addr) {
        return TGPU_ERROR_INVALID;
    }
    if (queue->count >= TGPU_STREAM_QUEUE_DEPTH) {
        return TGPU_ERROR_BUSY;
    }
    if (stream != TGPU_STREAM_DEFAULT) {
        if (decode_handle(stream, TGPU_MAX_STREAMS, &stream_index,
                          &stream_generation) != 0) {
            return TGPU_ERROR_INVALID;
        }
        stream_slot = stream_index + 1U;
    }
    tail = (queue->head + queue->count) % TGPU_STREAM_QUEUE_DEPTH;
    work = &queue->work[tail];
    memset(work, 0, sizeof(*work));
    work->active = true;
    work->kind = TGPU_STREAM_WORK_EVENT;
    work->ticket = ++queue->next_ticket;
    work->enqueue_order = ++context->stream_enqueue_order;
    work->batch_id = context->enqueue_batch_id;
    work->async_copy_index = -1;
    work->event = event_handle;
    work->event_record_generation = next_generation(
        event->record_generation);
    work->timestamp_index = stream_slot * TGPU_STREAM_QUEUE_DEPTH + tail;
    work->command.version = GPGPU_CMD_VERSION;
    work->command.opcode = GPGPU_CMD_EVENT_RECORD;
    work->command.kernel_addr = context->event_timestamps.phys_addr +
        (u64)work->timestamp_index * sizeof(u64);
    work->command.flags = GPGPU_CMD_FLAG_VM | context->context_id;
    gpu_trace_work_identity(context->device, context->context_id,
                            (u32)stream, work->ticket, node_index,
                            &work->trace);
    gpu_trace_stream_enqueue(context->device, &work->trace,
                             &work->command);
    work->dependency_count = queue->pending_dependency_count;
    for (u32 dependency = 0;
         dependency < work->dependency_count; dependency++) {
        work->dependencies[dependency] =
            queue->pending_dependencies[dependency];
    }
    timestamps = context->event_timestamps.cpu_addr;
    __atomic_store_n(&timestamps[work->timestamp_index], 0,
                     __ATOMIC_RELEASE);
    queue->count++;
    event->record_generation = work->event_record_generation;
    event->recorded = true;
    event->timestamp_valid = false;
    event->timestamp_ns = 0;
    event->status = TGPU_SUCCESS;
    event->dependency_count = work->dependency_count;
    for (u32 dependency = 0;
         dependency < work->dependency_count; dependency++) {
        event->dependencies[dependency] = work->dependencies[dependency];
    }
    event->point = (TgpuTimelinePoint) {
        .stream = stream,
        .stream_generation = stream_handle_generation(stream),
        .reset_generation = gpu_reset_generation(context->device),
        .ticket = work->ticket,
    };
    if (!context->defer_stream_schedule) {
        stream_schedule_context_locked(context);
    }
    return TGPU_SUCCESS;
}
static int stream_enqueue_mem_pool_marker_locked(
    TgpuKmdContext *context, TgpuStream stream, u32 memory_index,
    u32 lease_generation, u32 marker,
    const TgpuTimelinePoint *extra_dependency, TgpuTimelinePoint *point)
{
    TgpuStreamQueue *queue = get_stream_queue(context, stream);
    TgpuStreamWork *work;
    u32 stream_slot = 0;
    u32 stream_index;
    u32 stream_generation;
    u32 tail;

    if (!context || !queue || !context->event_timestamps.cpu_addr ||
        memory_index >= TGPU_MAX_MEMORY_OBJECTS ||
        (marker != TGPU_MEMPOOL_MARK_ALLOC &&
         marker != TGPU_MEMPOOL_MARK_FREE) ||
        queue->count >= TGPU_STREAM_QUEUE_DEPTH) {
        return queue ? TGPU_ERROR_BUSY : TGPU_ERROR_INVALID;
    }
    if (stream != TGPU_STREAM_DEFAULT) {
        if (decode_handle(stream, TGPU_MAX_STREAMS, &stream_index,
                          &stream_generation) != 0) {
            return TGPU_ERROR_INVALID;
        }
        stream_slot = stream_index + 1U;
    }
    tail = (queue->head + queue->count) % TGPU_STREAM_QUEUE_DEPTH;
    work = &queue->work[tail];
    memset(work, 0, sizeof(*work));
    work->active = true;
    work->kind = TGPU_STREAM_WORK_MEMPOOL;
    work->ticket = ++queue->next_ticket;
    work->enqueue_order = ++context->stream_enqueue_order;
    work->async_copy_index = -1;
    work->pool_memory_index = memory_index;
    work->pool_lease_generation = lease_generation;
    work->pool_marker = marker;
    work->command.version = GPGPU_CMD_VERSION;
    work->command.opcode = GPGPU_CMD_EVENT_RECORD;
    work->timestamp_index = stream_slot * TGPU_STREAM_QUEUE_DEPTH + tail;
    work->command.kernel_addr = context->event_timestamps.phys_addr +
        (u64)work->timestamp_index * sizeof(u64);
    work->command.flags = GPGPU_CMD_FLAG_VM | context->context_id;
    gpu_trace_work_identity(context->device, context->context_id,
                            (u32)stream, work->ticket, 0,
                            &work->trace);
    gpu_trace_stream_enqueue(context->device, &work->trace,
                             &work->command);
    work->dependency_count = queue->pending_dependency_count;
    for (u32 dependency = 0;
         dependency < work->dependency_count; dependency++) {
        work->dependencies[dependency] =
            queue->pending_dependencies[dependency];
    }
    if (extra_dependency && timeline_dependency_merge(
            work->dependencies, &work->dependency_count,
            extra_dependency) != TGPU_SUCCESS) {
        memset(work, 0, sizeof(*work));
        work->async_copy_index = -1;
        queue->next_ticket--;
        context->stream_enqueue_order--;
        return TGPU_ERROR_BUSY;
    }
    queue->count++;
    if (point) {
        *point = (TgpuTimelinePoint) {
            .stream = stream,
            .stream_generation = stream_handle_generation(stream),
            .reset_generation = gpu_reset_generation(context->device),
            .ticket = work->ticket,
        };
    }
    return TGPU_SUCCESS;
}
static void stream_snapshot_execution_points_locked(
    TgpuKmdContext *context, TgpuTimelinePoint *points, u32 *point_count)
{
    *point_count = 0;
    if (context->default_queue.next_ticket) {
        points[(*point_count)++] = stream_queue_point(context,
            TGPU_STREAM_DEFAULT, &context->default_queue);
    }
    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        TgpuKmdStream *stream = &context->streams[index];
        if ((stream->active || stream->retiring) &&
            stream->queue.next_ticket) {
            points[(*point_count)++] = stream_queue_point(context,
                make_handle(index, stream->generation), &stream->queue);
        }
    }
}
static int timeline_point_query(TgpuKmdContext *context,
                                const TgpuTimelinePoint *point,
                                GpuFence *last_fence)
{
    int status;
    reg_t flags;
    if (!context || !point) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    stream_schedule_context_locked(context);
    TgpuStreamQueue *queue = get_point_queue(context, point, true);
    if (!queue && point->ticket) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_STALE;
    }
    status = timeline_point_status_locked(context, point);
    if (last_fence) {
        *last_fence = queue ? queue->last_fence : (GpuFence){ 0 };
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static int timeline_point_wait(TgpuKmdContext *context,
                               const TgpuTimelinePoint *point,
                               GpuFence *terminal_fence)
{
    GpuFence waited = { 0 };
    for (;;) {
        GpuFence fence = { 0 };
        int status = timeline_point_query(context, point, &fence);
        if (status != TGPU_ERROR_NOT_READY) {
            if (terminal_fence) {
                *terminal_fence = fence.seqno ? fence : waited;
            }
            return status;
        }
        if (fence.seqno &&
            (fence.seqno != waited.seqno ||
             fence.generation != waited.generation ||
             fence.engine != waited.engine ||
             fence.context_id != waited.context_id)) {
            int wait_status = wait_optional_fence(&fence);
            waited = fence;
            if (wait_status != TGPU_SUCCESS &&
                wait_status != TGPU_ERROR_STALE) {
                return wait_status;
            }
            continue;
        }
        if (task_scheduler_started()) {
            schedule();
        } else {
            gpu_umd_progress();
        }
    }
}
/* cudaStreamDestroy invalidates the public handle immediately.  The slot is
 * retained until its captured fence has reached a terminal state, so a new
 * stream can never inherit work from the old generation.  This helper is
 * called only from the owning task's UAPI path because deferred D2H staging
 * may still need copy_to_user(). */
static void stream_reap_retired(TgpuKmdContext *context)
{
    if (!context || context->owner != task_current()) {
        return;
    }
    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        TgpuTimelinePoint point;
        GpuFence fence;
        int status;
        reg_t flags = spin_lock_irqsave(&context->vm_lock);
        TgpuKmdStream *stream = &context->streams[index];
        if (!stream->retiring) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            continue;
        }
        stream_schedule_context_locked(context);
        point = stream_queue_point(context,
            make_handle(index, stream->generation), &stream->queue);
        fence = stream->queue.last_fence;
        status = timeline_point_status_locked(context, &point);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        if (status == TGPU_ERROR_NOT_READY) {
            continue;
        }
        (void)async_copy_finalize_through(
            context, fence.seqno, status == TGPU_SUCCESS);
        flags = spin_lock_irqsave(&context->vm_lock);
        stream = &context->streams[index];
        if (stream->retiring && !stream->active &&
            stream->generation == point.stream_generation &&
            stream->queue.next_ticket == point.ticket) {
            for (u32 event_index = 0;
                 event_index < TGPU_MAX_EVENTS; event_index++) {
                TgpuKmdEvent *event = &context->events[event_index];
                if (event->active &&
                    event->point.stream == point.stream &&
                    event->point.stream_generation ==
                        point.stream_generation) {
                    event->status = timeline_point_status_locked(
                        context, &event->point);
                    memset(&event->point, 0, sizeof(event->point));
                }
            }
            stream->retiring = false;
            stream->flags = 0;
            stream->priority = TGPU_STREAM_PRIORITY_LEAST;
            memset(&stream->queue, 0, sizeof(stream->queue));
        }
        spin_unlock_irqrestore(&context->vm_lock, flags);
    }
}
static int device_sync_snapshot(TgpuKmdContext *context,
                                TgpuDeviceSyncSnapshot *snapshot)
{
    reg_t flags;
    if (!context || !snapshot) {
        return TGPU_ERROR_INVALID;
    }
    memset(snapshot, 0, sizeof(*snapshot));
    flags = spin_lock_irqsave(&context->vm_lock);
    if (!context->active || context->owner != task_current()) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    stream_schedule_context_locked(context);
    snapshot->reset_generation = gpu_reset_generation(context->device);
    if (context->default_queue.next_ticket) {
        snapshot->points[snapshot->point_count++] = stream_queue_point(context,
            TGPU_STREAM_DEFAULT, &context->default_queue);
        snapshot->max_seqno = context->default_queue.last_fence.seqno;
    }
    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        if ((context->streams[index].active ||
             context->streams[index].retiring) &&
            context->streams[index].queue.next_ticket) {
            snapshot->points[snapshot->point_count++] =
                stream_queue_point(context,
                    make_handle(index,
                        context->streams[index].generation),
                    &context->streams[index].queue);
            if (context->streams[index].queue.last_fence.seqno >
                snapshot->max_seqno) {
                snapshot->max_seqno =
                    context->streams[index].queue.last_fence.seqno;
            }
        }
    }
    snapshot->vm_fence = context->bind_submitted;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
static int wait_device_sync_snapshot(TgpuKmdContext *context,
                                     TgpuDeviceSyncSnapshot *snapshot)
{
    int first_error = TGPU_SUCCESS;
    for (u32 index = 0; index < snapshot->point_count; index++) {
        GpuFence terminal = { 0 };
        int status = timeline_point_wait(
            context, &snapshot->points[index], &terminal);
        if (first_error == TGPU_SUCCESS && status != TGPU_SUCCESS) {
            first_error = status;
        }
        if (terminal.seqno > snapshot->max_seqno) {
            snapshot->max_seqno = terminal.seqno;
        }
    }
    if (snapshot->vm_fence) {
        int status = vm_fence_wait(context, snapshot->vm_fence);
        if (first_error == TGPU_SUCCESS && status != TGPU_SUCCESS) {
            first_error = status;
        }
    }
    if (first_error == TGPU_SUCCESS &&
        snapshot->reset_generation != gpu_reset_generation(context->device)) {
        first_error = TGPU_ERROR_STALE;
    }
    {
        int status = async_copy_finalize_through(
            context, snapshot->max_seqno,
            first_error == TGPU_SUCCESS);
        if (first_error == TGPU_SUCCESS && status != TGPU_SUCCESS) {
            first_error = status;
        }
    }
    stream_reap_retired(context);
    if (first_error == TGPU_SUCCESS) {
        mem_pool_host_synchronize(context, snapshot->points,
                                  snapshot->point_count);
    }
    return first_error;
}
static int synchronize_context_info(TgpuKmdContext *context,
                                    TgpuDeviceSynchronizeRequest *request)
{
    TgpuDeviceSyncSnapshot snapshot;
    int status = device_sync_snapshot(context, &snapshot);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    if (request) {
        request->stream_fence_count = snapshot.point_count;
        request->reset_generation = snapshot.reset_generation;
        request->vm_fence = snapshot.vm_fence;
    }
    return wait_device_sync_snapshot(context, &snapshot);
}
static int synchronize_context(TgpuKmdContext *context)
{
    return synchronize_context_info(context, NULL);
}
static int reservation_create(TgpuKmdContext *context, u64 *address,
                              u64 size, u64 alignment, u32 flags,
                              TgpuVaReservation *handle)
{
    if ((flags & ~TGPU_VA_FIXED) || !size) {
        return TGPU_ERROR_INVALID;
    }
    if (!alignment) {
        alignment = GPGPU_VM_PAGE_SIZE;
    }
    for (u32 index = 0; index < TGPU_MAX_RESERVATIONS; index++) {
        TgpuKmdReservation *reservation = &context->reservations[index];
        if (!reservation->active) {
            u32 generation = allocate_object_generation();
            u32 candidate = make_handle(index, generation);
            int status = gpuva_reserve(&context->va_space, address, size,
                                       alignment, candidate,
                                       flags & TGPU_VA_FIXED);
            if (status != TGPU_SUCCESS) {
                return status;
            }
            reservation->active = true;
            reservation->generation = generation;
            reservation->address = *address;
            reservation->size = align_up_vm(size);
            *handle = candidate;
            return TGPU_SUCCESS;
        }
    }
    return TGPU_ERROR_NO_MEMORY;
}
static int reservation_destroy(TgpuKmdContext *context,
                               TgpuVaReservation handle)
{
    TgpuKmdReservation *reservation = get_reservation(context, handle);
    int status;
    if (!reservation || context->bind_count) {
        return reservation ? TGPU_ERROR_BUSY : TGPU_ERROR_INVALID;
    }
    status = gpuva_release(&context->va_space, handle);
    if (status == TGPU_SUCCESS) {
        reservation->active = false;
        reservation->address = 0;
        reservation->size = 0;
    }
    return status;
}
static int memory_publish_object(TgpuKmdContext *context, u64 physical,
                                 u64 size, bool require_granularity,
                                 bool imported, TgpuMemory *handle)
{
    u64 allocated = align_up_vm(size);
    if (!size || allocated == VRAM_ALLOC_FAIL ||
        (require_granularity && size != allocated) ||
        (imported && (physical & GPGPU_VM_PAGE_MASK))) {
        return TGPU_ERROR_INVALID;
    }
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        TgpuKmdMemory *memory = &context->memory[index];
        if (!memory->active) {
            u32 generation = allocate_object_generation();

            if (!imported) {
                physical = vram_alloc(context->device, allocated);
            }
            if (physical == VRAM_ALLOC_FAIL) {
                return TGPU_ERROR_NO_MEMORY;
            }
            memset(memory, 0, sizeof(*memory));
            memory->generation = generation;
            memory->physical_offset = physical;
            memory->size = size;
            memory->mapped_size = allocated;
            memory->imported = imported;
            memory->read_only = imported;
            memory->active = true;
            *handle = make_handle(index, generation);
            return TGPU_SUCCESS;
        }
    }
    return TGPU_ERROR_NO_MEMORY;
}

static int memory_create_object(TgpuKmdContext *context, u64 size,
                                bool require_granularity,
                                TgpuMemory *handle)
{
    return memory_publish_object(context, 0, size, require_granularity,
                                 false, handle);
}

static bool pending_references_memory(const TgpuKmdContext *context,
                                      TgpuMemory handle)
{
    for (u32 offset = 0; offset < context->bind_count; offset++) {
        u32 index = (context->bind_head + offset) %
                    TGPU_VM_BIND_QUEUE_DEPTH;
        if (gpuva_memory_refs(&context->binds[index].shadow, handle)) {
            return true;
        }
    }
    for (u32 index = 0; index < TGPU_ASYNC_COPY_SLOTS; index++) {
        if (context->async_copies[index].active &&
            (context->async_copies[index].memory == handle ||
             context->async_copies[index].target_memory == handle)) {
            return true;
        }
    }
    return false;
}
static int memory_destroy_object(TgpuKmdContext *context, TgpuMemory handle)
{
    TgpuKmdMemory *memory = get_memory(context, handle);
    if (!memory) {
        return TGPU_ERROR_INVALID;
    }
    if (memory->map_refs || memory->graph_refs ||
        pending_references_memory(context, handle)) {
        return TGPU_ERROR_BUSY;
    }
    if (!memory->imported &&
        vram_free(context->device, memory->physical_offset, memory->mapped_size) != 0) {
        return TGPU_ERROR_INVALID;
    }
    u32 generation = memory->generation;
    memset(memory, 0, sizeof(*memory));
    memory->generation = generation;
    return TGPU_SUCCESS;
}
static int vm_apply_operation(TgpuKmdContext *context,
                              TgpuVaSpace *space,
                              const TgpuVmBindOp *operation,
                              u64 *start, u64 *end)
{
    TgpuKmdMemory *memory;
    int status;
    if (operation->flags || !operation->size ||
        (operation->va & GPGPU_VM_PAGE_MASK) ||
        (operation->size & GPGPU_VM_PAGE_MASK) ||
        operation->va >= (1ULL << 32) ||
        operation->size > (1ULL << 32) - operation->va) {
        return TGPU_ERROR_INVALID;
    }
    if (managed_range_intersects_locked(context, operation->va,
                                        operation->size)) {
        return TGPU_ERROR_NOT_SUPPORTED;
    }
    switch (operation->opcode) {
    case TGPU_VM_BIND_MAP:
        memory = get_memory(context, operation->memory);
        if (memory && memory->managed) {
            return TGPU_ERROR_NOT_SUPPORTED;
        }
        if (!memory || !operation->permissions ||
            (operation->permissions & ~TGPU_VM_PERMISSION_MASK) ||
            (operation->memory_offset & GPGPU_VM_PAGE_MASK) ||
            operation->memory_offset > memory->mapped_size ||
            operation->size > memory->mapped_size -
                              operation->memory_offset) {
            return TGPU_ERROR_INVALID;
        }
        if (memory->read_only &&
            (operation->permissions & (TGPU_VM_WRITE | TGPU_VM_EXEC))) {
            return TGPU_ERROR_INVALID;
        }
        status = gpuva_map(space, operation->va, operation->size,
                           operation->memory,
                           memory->physical_offset +
                           operation->memory_offset,
                           operation->permissions);
        break;
    case TGPU_VM_BIND_UNMAP:
        if (operation->memory || operation->permissions ||
            operation->memory_offset) {
            return TGPU_ERROR_INVALID;
        }
        status = gpuva_unmap(space, operation->va, operation->size);
        break;
    case TGPU_VM_BIND_PROTECT:
        if (operation->memory || operation->memory_offset ||
            !operation->permissions ||
            (operation->permissions & ~TGPU_VM_PERMISSION_MASK)) {
            return TGPU_ERROR_INVALID;
        }
        status = gpuva_protect(space, operation->va, operation->size,
                               operation->permissions);
        break;
    default:
        return TGPU_ERROR_INVALID;
    }
    if (status == TGPU_SUCCESS) {
        if (operation->va < *start) {
            *start = operation->va;
        }
        if (operation->va + operation->size > *end) {
            *end = operation->va + operation->size;
        }
    }
    return status;
}
static int vm_enqueue_bind_locked(TgpuKmdContext *context,
                                  const TgpuVmBindOp *operations, u32 count,
                                  TgpuVmFence input_fence,
                                  TgpuVmFence *output_fence)
{
    u32 tail;
    TgpuPendingBind *bind;
    const TgpuVaSpace *base;
    if (!operations || !count || count > TGPU_VM_BIND_MAX_OPS ||
        context->bind_count == TGPU_VM_BIND_QUEUE_DEPTH ||
        input_fence > context->bind_submitted) {
        return context->bind_count == TGPU_VM_BIND_QUEUE_DEPTH
            ? TGPU_ERROR_BUSY : TGPU_ERROR_INVALID;
    }
    tail = (context->bind_head + context->bind_count) %
           TGPU_VM_BIND_QUEUE_DEPTH;
    bind = &context->binds[tail];
    memset(bind, 0, sizeof(*bind));
    if (context->bind_count) {
        u32 previous = (tail + TGPU_VM_BIND_QUEUE_DEPTH - 1) %
                       TGPU_VM_BIND_QUEUE_DEPTH;
        base = &context->binds[previous].shadow;
    } else {
        base = &context->va_space;
    }
    bind->shadow = *base;
    bind->start = ~(u64)0;
    for (u32 index = 0; index < count; index++) {
        int status = vm_apply_operation(context, &bind->shadow,
                                        &operations[index],
                                        &bind->start, &bind->end);
        if (status != TGPU_SUCCESS) {
            memset(bind, 0, sizeof(*bind));
            return status;
        }
    }
    if (!gpuva_validate(&bind->shadow) || bind->start >= bind->end) {
        memset(bind, 0, sizeof(*bind));
        return TGPU_ERROR_INVALID;
    }
    bind->input_fence = input_fence;
    stream_schedule_context_locked(context);
    stream_snapshot_execution_points_locked(
        context, bind->execution_points, &bind->execution_point_count);
    bind->fence = ++context->bind_submitted;
    bind->active = true;
    if (vm_prepare_tables(context, bind) != TGPU_SUCCESS) {
        context->bind_submitted--;
        memset(bind, 0, sizeof(*bind));
        return TGPU_ERROR_NO_MEMORY;
    }
    context->bind_count++;
    *output_fence = bind->fence;
    return TGPU_SUCCESS;
}
static int vm_enqueue_bind(TgpuKmdContext *context,
                           const TgpuVmBindOp *operations, u32 count,
                           TgpuVmFence input_fence,
                           TgpuVmFence *output_fence)
{
    reg_t flags = spin_lock_irqsave(&context->vm_lock);
    int status = vm_enqueue_bind_locked(context, operations, count,
                                        input_fence, output_fence);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
void gpu_umd_progress(void)
{
    finish_deferred_recoveries();
    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        TgpuKmdContext *context = &contexts[index];
        reg_t flags;
        TgpuPendingBind *bind;
        int dependency;
        if (!context->active || !context->resources_active) {
            continue;
        }
        flags = spin_lock_irqsave(&context->vm_lock);
        if (!context->active || !context->resources_active) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            continue;
        }
        stream_schedule_context_locked(context);
        if (!context->bind_count) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            continue;
        }
        bind = &context->binds[context->bind_head];
        if (bind->input_fence > context->bind_completed) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            continue;
        }
        dependency = TGPU_SUCCESS;
        for (u32 point = 0; point < bind->execution_point_count; point++) {
            int point_status = timeline_point_status_locked(
                context, &bind->execution_points[point]);
            if (point_status != TGPU_SUCCESS) {
                dependency = point_status;
                break;
            }
        }
        if (dependency == TGPU_ERROR_NOT_READY) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            continue;
        }
        if (vm_publish(context, bind) != TGPU_SUCCESS) {
            panic("GPU VM prepared publication failed");
        }
        context->bind_completed = bind->fence;
        memset(bind, 0, sizeof(*bind));
        context->bind_head = (context->bind_head + 1) %
                             TGPU_VM_BIND_QUEUE_DEPTH;
        context->bind_count--;
        spin_unlock_irqrestore(&context->vm_lock, flags);
    }
    finish_deferred_recoveries();
}
static int vm_fence_query(TgpuKmdContext *context, TgpuVmFence fence)
{
    reg_t flags;
    int status;
    if (!context || !fence) {
        return TGPU_ERROR_INVALID;
    }
    gpu_umd_progress();
    flags = spin_lock_irqsave(&context->vm_lock);
    status = fence > context->bind_submitted ? TGPU_ERROR_INVALID :
             fence <= context->bind_completed ? TGPU_SUCCESS :
             TGPU_ERROR_NOT_READY;
    if (status == TGPU_SUCCESS && fence > context->bind_acknowledged) {
        context->bind_acknowledged = fence;
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static int vm_fence_wait(TgpuKmdContext *context, TgpuVmFence fence)
{
    if (!context || !fence || fence > context->bind_submitted) {
        return TGPU_ERROR_INVALID;
    }
    for (u64 spin = 0; spin < TGPU_TIMEOUT_DEFAULT; spin++) {
        int status = vm_fence_query(context, fence);
        if (status != TGPU_ERROR_NOT_READY) {
            return status;
        }
    }
    return TGPU_ERROR_TIMEOUT;
}
static int context_resources_init(TgpuKmdContext *context)
{
    u64 root;
    DmaBuffer event_timestamps = { 0 };
    DmaBuffer graph_ib_pool = { 0 };
    DmaBuffer graph_exec_ib_pool = { 0 };
    u32 pool_generation;

    if (!context || !context->active || context->resources_active ||
        !context->owner || !context->device) {
        return TGPU_ERROR_INVALID;
    }
    root = vram_alloc_ctrl_aligned(context->device, GPGPU_VM_TABLE_ALIGN,
                                   GPGPU_VM_TABLE_ALIGN);
    if (root == VRAM_ALLOC_FAIL) {
        return TGPU_ERROR_NO_MEMORY;
    }
    if (dma_alloc_pages(1, &event_timestamps) != 0) {
        vram_free_ctrl(context->device, root, GPGPU_VM_TABLE_ALIGN);
        return TGPU_ERROR_NO_MEMORY;
    }
    if (dma_alloc_pages(3, &graph_ib_pool) != 0) {
        dma_free_pages(&event_timestamps);
        vram_free_ctrl(context->device, root, GPGPU_VM_TABLE_ALIGN);
        return TGPU_ERROR_NO_MEMORY;
    }
    if (dma_alloc_pages(TGPU_GRAPH_EXEC_POOL_ORDER,
                        &graph_exec_ib_pool) != 0) {
        dma_free_pages(&graph_ib_pool);
        dma_free_pages(&event_timestamps);
        vram_free_ctrl(context->device, root, GPGPU_VM_TABLE_ALIGN);
        return TGPU_ERROR_NO_MEMORY;
    }
    context->vm_generation = next_generation(context->vm_generation);
    context->managed_reset_generation =
        gpu_reset_generation(context->device);
    context->vm_root = root;
    context->event_timestamps = event_timestamps;
    context->graph_ib_pool = graph_ib_pool;
    context->graph_exec_ib_pool = graph_exec_ib_pool;
    context->page_table_pages = 1;
    gpuva_init(&context->va_space);
    pool_generation = allocate_object_generation();
    context->mem_pools[0] = (TgpuKmdMemPool) {
        .active = true,
        .is_default = true,
        .reuse_follow_event = true,
        .reuse_opportunistic = true,
        .reuse_internal = true,
        .generation = pool_generation,
    };
    context->default_mem_pool = make_handle(0, pool_generation);
    context->current_mem_pool = context->default_mem_pool;
    gpu_upload(context->device, root, zero_vm_table,
               sizeof(zero_vm_table));
    if (gpu_vm_context_program(context->device, context->context_id,
                               root, context->vm_generation,
                               true) != 0) {
        memset(&context->mem_pools[0], 0,
               sizeof(context->mem_pools[0]));
        context->default_mem_pool = 0;
        context->current_mem_pool = 0;
        dma_free_pages(&context->graph_exec_ib_pool);
        dma_free_pages(&context->graph_ib_pool);
        dma_free_pages(&context->event_timestamps);
        vram_free_ctrl(context->device, root, GPGPU_VM_TABLE_ALIGN);
        context->vm_root = 0;
        context->page_table_pages = 0;
        return TGPU_ERROR_INVALID;
    }
    context->resources_active = true;
    return TGPU_SUCCESS;
}
static int context_create_kind(TgpuContextRequest *request, u32 kind,
                               bool make_current)
{
    TaskControlBlock *owner = task_current();
    GpuDevice *device = gpu_device_get(request->device);
    u32 first = request->device * TGPU_CONTEXTS_PER_DEVICE;
    u32 limit = first + TGPU_CONTEXTS_PER_DEVICE;
    reg_t flags = spin_lock_irqsave(&contexts_lock);
    if (!owner || !device || request->reserved ||
        (kind != TGPU_CONTEXT_KIND_REGULAR &&
         kind != TGPU_CONTEXT_KIND_PRIMARY) ||
        (make_current && owner->gpu_context_stack_depth >=
                         TGPU_CONTEXT_STACK_DEPTH)) {
        spin_unlock_irqrestore(&contexts_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    for (u32 index = first; index < limit; index++) {
        if (!contexts[index].active) {
            u32 generation = next_generation(contexts[index].generation);
            memset(&contexts[index], 0, sizeof(contexts[index]));
            contexts[index].generation = generation;
            contexts[index].kind = kind;
            contexts[index].resource_epoch = 1;
            contexts[index].primary_retain_count =
                kind == TGPU_CONTEXT_KIND_PRIMARY ? 1U : 0U;
            contexts[index].owner = owner;
            contexts[index].device = device;
            contexts[index].device_ordinal = request->device;
            contexts[index].context_id = (index % TGPU_CONTEXTS_PER_DEVICE) + 1;
            contexts[index].active = true;
            if (context_resources_init(&contexts[index]) != TGPU_SUCCESS) {
                contexts[index].active = false;
                contexts[index].owner = NULL;
                spin_unlock_irqrestore(&contexts_lock, flags);
                return TGPU_ERROR_NO_MEMORY;
            }
            request->context = make_handle(index, generation);
            if (make_current) {
                owner->gpu_context_stack[
                    owner->gpu_context_stack_depth++] = request->context;
            }
            spin_unlock_irqrestore(&contexts_lock, flags);
            return TGPU_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&contexts_lock, flags);
    return TGPU_ERROR_NO_MEMORY;
}
static int context_create(TgpuContextRequest *request)
{
    return context_create_kind(request, TGPU_CONTEXT_KIND_REGULAR, true);
}
/* Context destruction drains the physical users before dropping any BO,
 * host mapping, timestamp page, or Graph IB.  Prefix errors can make a
 * timeline wait return early, so the drain examines each submitted fence
 * independently and waits without vm_lock held. */
static int context_drain_quiet(TgpuKmdContext *context, int cause)
{
    int first_error = cause;
    u32 timeout_count = 0;

    for (;;) {
        GpuFence pending = { 0 };
        bool work_left = false;
        bool copy_left = false;
        reg_t flags;

        gpu_umd_progress();
        flags = spin_lock_irqsave(&context->vm_lock);
        stream_schedule_context_locked(context);
        for (u32 slot = 0; slot <= TGPU_MAX_STREAMS; slot++) {
            TgpuStreamQueue *queue = stream_queue_by_slot(
                context, slot, NULL, NULL, NULL);
            TgpuStreamWork *work;
            if (!queue) continue;
            while ((work = stream_queue_first_unsubmitted(queue)) != NULL) {
                stream_work_mark_failed_locked(
                    context, queue, work,
                    first_error == TGPU_SUCCESS
                        ? TGPU_ERROR_STALE : first_error);
            }
            stream_queue_poll_locked(context, queue);
            for (u32 offset = 0; offset < queue->count; offset++) {
                work = &queue->work[(queue->head + offset) %
                                    TGPU_STREAM_QUEUE_DEPTH];
                work_left = true;
                if (!pending.seqno && work->submitted &&
                    work->fence.seqno &&
                    query_optional_fence(&work->fence) ==
                        TGPU_ERROR_NOT_READY) {
                    pending = work->fence;
                }
            }
        }
        for (u32 i = 0; i < TGPU_ASYNC_COPY_SLOTS; i++) {
            TgpuAsyncCopy *copy = &context->async_copies[i];
            if (!copy->active) continue;
            copy_left = true;
            if (!pending.seqno && copy->submitted &&
                copy->fence.seqno &&
                query_optional_fence(&copy->fence) ==
                    TGPU_ERROR_NOT_READY) {
                pending = copy->fence;
            }
        }
        for (u32 i = 0; i < TGPU_GRAPH_IB_SLOTS; i++) {
            TgpuGraphIbSlot *slot = &context->graph_ib_slots[i];
            if (!slot->in_use) continue;
            if (query_optional_fence(&slot->fence) ==
                TGPU_ERROR_NOT_READY) {
                if (!pending.seqno) pending = slot->fence;
            } else {
                slot->in_use = false;
            }
        }
        spin_unlock_irqrestore(&context->vm_lock, flags);
        if (pending.seqno) {
            int status = wait_optional_fence(&pending);
            if (first_error == TGPU_SUCCESS && status != TGPU_SUCCESS)
                first_error = status;
            if (status == TGPU_ERROR_TIMEOUT && ++timeout_count > 2U)
                panic("GPU context cleanup cannot prove DMA quiet");
            finish_deferred_recoveries();
            continue;
        }
        if (copy_left) {
            int status = async_copy_finalize_through(
                context, ~(u64)0, first_error == TGPU_SUCCESS);
            if (first_error == TGPU_SUCCESS && status != TGPU_SUCCESS)
                first_error = status;
        }
        if (!work_left && !copy_left) return first_error;
        if (++timeout_count > TGPU_STREAM_QUEUE_DEPTH +
                              TGPU_ASYNC_COPY_SLOTS + 2U)
            panic("GPU context cleanup stalled without a live fence");
        if (task_scheduler_started()) schedule();
    }
}
static int context_cleanup(TgpuKmdContext *context, TgpuContext handle,
                           TaskControlBlock *owner, bool destroy_identity)
{
    reg_t context_flags;
    reg_t vm_flags;
    int first_error = TGPU_SUCCESS;

    if (!context || !owner) {
        return TGPU_ERROR_INVALID;
    }
    context_flags = spin_lock_irqsave(&contexts_lock);
    if (!context->active || context->owner != owner || context->closing ||
        !context->resources_active) {
        spin_unlock_irqrestore(&contexts_lock, context_flags);
        return TGPU_ERROR_INVALID;
    }
    context->closing = true;
    spin_unlock_irqrestore(&contexts_lock, context_flags);
    for (;;) {
        TgpuVmFence fence;
        int status;

        vm_flags = spin_lock_irqsave(&context->vm_lock);
        fence = context->bind_count ? context->bind_submitted : 0;
        spin_unlock_irqrestore(&context->vm_lock, vm_flags);
        if (!fence) {
            break;
        }
        status = vm_fence_wait(context, fence);
        if (status != TGPU_SUCCESS) {
            first_error = status;
            break;
        }
    }
    {
        int status = synchronize_context(context);

        if (first_error == TGPU_SUCCESS && status != TGPU_SUCCESS) {
            first_error = status;
        }
    }
    first_error = context_drain_quiet(context, first_error);
    context_flags = spin_lock_irqsave(&contexts_lock);
    vm_flags = spin_lock_irqsave(&context->vm_lock);
    if (!context->active || context->owner != owner || !context->closing ||
        !context->resources_active) {
        spin_unlock_irqrestore(&context->vm_lock, vm_flags);
        spin_unlock_irqrestore(&contexts_lock, context_flags);
        return TGPU_ERROR_INVALID;
    }
    context->resources_active = false;
    spin_unlock_irqrestore(&contexts_lock, vm_flags);
    gpu_vm_context_program(context->device, context->context_id, context->vm_root,
                           context->vm_generation, false);
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        if (context->memory[index].active) {
            TgpuKmdMemory *memory = &context->memory[index];

            if (memory->managed) {
                owner_managed_release(context, memory->gpu_va,
                                      memory->mapped_size);
                for (u32 block = 0;
                     block < memory->managed_block_count; block++) {
                    TgpuManagedBlock *managed =
                        &context->managed_blocks[
                            memory->managed_first_block + block];

                    managed_unmap_cpu_block(
                        context, memory->gpu_va +
                        (u64)block * TGPU_MANAGED_BLOCK_SIZE);
                    dma_free_pages(&managed->ram);
                    memset(managed, 0, sizeof(*managed));
                }
            }
            if (!memory->imported &&
                vram_free(context->device, memory->physical_offset,
                          memory->mapped_size) != 0 &&
                first_error == TGPU_SUCCESS) {
                first_error = TGPU_ERROR_INVALID;
            }
            memory->active = false;
        }
    }
    sfence_vma();
    context->managed_object_count = 0;
    context->managed_block_count = 0;
    context->managed_lease = false;
    for (u32 l1 = 0; l1 < GPGPU_VM_TABLE_ENTRIES; l1++) {
        if (context->l2_table[l1] &&
            vram_free_ctrl(context->device, context->l2_table[l1],
                           GPGPU_VM_TABLE_ALIGN) != 0 &&
            first_error == TGPU_SUCCESS) {
            first_error = TGPU_ERROR_INVALID;
        }
        context->l2_table[l1] = 0;
    }
    if (context->vm_root &&
        vram_free_ctrl(context->device, context->vm_root,
                       GPGPU_VM_TABLE_ALIGN) != 0 &&
        first_error == TGPU_SUCCESS) {
        first_error = TGPU_ERROR_INVALID;
    }
    context->page_table_pages = 0;
    context->vm_root = 0;
    gpuva_init(&context->va_space);
    memset(context->reservations, 0, sizeof(context->reservations));
    memset(context->binds, 0, sizeof(context->binds));
    context->bind_head = 0;
    context->bind_count = 0;
    context->bind_submitted = 0;
    context->bind_completed = 0;
    context->bind_acknowledged = 0;
    for (u32 index = 0; index < TGPU_ASYNC_COPY_SLOTS; index++) {
        TgpuAsyncCopy *copy = &context->async_copies[index];

        if (copy->active && copy->pool_pages) {
            async_dma_free(copy->pool_page, copy->pool_pages);
        }
        if (copy->active) {
            host_completion_finish(copy->host_completion,
                                   first_error == TGPU_SUCCESS
                                     ? TGPU_ERROR_STALE : first_error);
            host_region_put_locked(context, copy->host_region_index);
        }
        memset(copy, 0, sizeof(*copy));
    }
    for (u32 index = 0; index < TGPU_MAX_HOST_REGIONS; index++) {
        TgpuKmdHostMemory *host = &context->host_memory[index];
        if (!host->active) {
            continue;
        }
        host_backing_detach(host->backing_index);
        host_noncontig_detach(host->noncontig_index);
        memset(host, 0, sizeof(*host));
    }
    dma_free_pages(&context->event_timestamps);
    memset(&context->event_timestamps, 0,
           sizeof(context->event_timestamps));
    dma_free_pages(&context->graph_ib_pool);
    memset(&context->graph_ib_pool, 0, sizeof(context->graph_ib_pool));
    dma_free_pages(&context->graph_exec_ib_pool);
    memset(&context->graph_exec_ib_pool, 0,
           sizeof(context->graph_exec_ib_pool));
    memset(context->graph_ib_slots, 0, sizeof(context->graph_ib_slots));
    memset(&context->default_queue, 0, sizeof(context->default_queue));
    memset(context->streams, 0, sizeof(context->streams));
    memset(context->events, 0, sizeof(context->events));
    memset(context->graph_execs, 0, sizeof(context->graph_execs));
    memset(context->mem_pools, 0, sizeof(context->mem_pools));
    context->default_mem_pool = 0;
    context->current_mem_pool = 0;
    context->stream_enqueue_order = 0;
    context->stream_schedule_cursor = 0;
    context->next_graph_batch_id = 0;
    context->enqueue_batch_id = 0;
    context->defer_stream_schedule = false;
    memset(context->kernel_mapped, 0, sizeof(context->kernel_mapped));
    if (destroy_identity) {
        for (u32 index = 0; index < owner->gpu_context_stack_depth;) {
            if (owner->gpu_context_stack[index] == handle) {
                for (u32 move = index + 1;
                     move < owner->gpu_context_stack_depth; move++) {
                    owner->gpu_context_stack[move - 1] =
                        owner->gpu_context_stack[move];
                }
                owner->gpu_context_stack_depth--;
                continue;
            }
            index++;
        }
        context->active = false;
        context->owner = NULL;
    } else {
        context->resource_epoch = next_generation(context->resource_epoch);
    }
    context->closing = false;
    printk("GPUVM DESTROY PASS context=%d pt_pages=%d bos=0 vmas=%d\n",
           context->context_id, context->page_table_pages,
           context->va_space.node_count);
    spin_unlock_irqrestore(&context->vm_lock, context_flags);
    return first_error;
}

static int context_destroy(TgpuContextRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);

    if (!context || context->kind == TGPU_CONTEXT_KIND_PRIMARY) {
        return TGPU_ERROR_INVALID;
    }
    return context_cleanup(context, request->context, task_current(), true);
}

void gpu_umd_task_exit(TaskControlBlock *owner)
{
    if (!owner || owner != task_current()) {
        return;
    }
    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        TgpuKmdContext *context = &contexts[index];
        TgpuContext handle;
        bool resources_active;
        reg_t flags = spin_lock_irqsave(&contexts_lock);

        if (!context->active || context->owner != owner ||
            context->closing) {
            spin_unlock_irqrestore(&contexts_lock, flags);
            continue;
        }
        handle = make_handle(index, context->generation);
        resources_active = context->resources_active;
        if (!resources_active) {
            context->active = false;
            context->owner = NULL;
            spin_unlock_irqrestore(&contexts_lock, flags);
            continue;
        }
        spin_unlock_irqrestore(&contexts_lock, flags);
        (void)context_cleanup(context, handle, owner, true);
    }
    owner->gpu_context_stack_depth = 0;
}

static int context_get_current(TgpuContextRequest *request)
{
    TaskControlBlock *task = task_current();

    if (!task || request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    request->context = task->gpu_context_stack_depth
        ? task->gpu_context_stack[task->gpu_context_stack_depth - 1U] : 0;
    request->device = 0;
    return TGPU_SUCCESS;
}

static int context_push_current(TgpuContextRequest *request)
{
    TaskControlBlock *task = task_current();

    if (!task || request->reserved || !request->context ||
        !get_context_identity(request->context)) {
        return TGPU_ERROR_INVALID;
    }
    if (task->gpu_context_stack_depth >= TGPU_CONTEXT_STACK_DEPTH) {
        return TGPU_ERROR_BUSY;
    }
    task->gpu_context_stack[task->gpu_context_stack_depth++] =
        request->context;
    return TGPU_SUCCESS;
}

static int context_set_current(TgpuContextRequest *request)
{
    TaskControlBlock *task = task_current();

    if (!task || request->reserved ||
        (request->context && !get_context_identity(request->context))) {
        return TGPU_ERROR_INVALID;
    }
    if (!request->context) {
        if (task->gpu_context_stack_depth) {
            task->gpu_context_stack_depth--;
        }
        return TGPU_SUCCESS;
    }
    if (task->gpu_context_stack_depth) {
        task->gpu_context_stack[task->gpu_context_stack_depth - 1U] =
            request->context;
    } else {
        task->gpu_context_stack[task->gpu_context_stack_depth++] =
            request->context;
    }
    return TGPU_SUCCESS;
}

static int context_pop_current(TgpuContextRequest *request)
{
    TaskControlBlock *task = task_current();

    if (!task || request->reserved || !task->gpu_context_stack_depth) {
        return TGPU_ERROR_INVALID;
    }
    request->context = task->gpu_context_stack[
        --task->gpu_context_stack_depth];
    request->device = 0;
    return TGPU_SUCCESS;
}

static int context_get_info(TgpuContextInfoRequest *request)
{
    TgpuKmdContext *context = get_context_identity(request->context);

    if (!context || request->flags || request->retain_count) {
        return TGPU_ERROR_INVALID;
    }
    request->device = context->device_ordinal;
    request->kind = context->kind;
    request->resources_active = context->resources_active;
    request->resource_epoch = context->resource_epoch;
    request->flags = 0;
    request->retain_count = context->primary_retain_count;
    return TGPU_SUCCESS;
}

static TgpuKmdContext *primary_context_find(TaskControlBlock *owner,
                                            u32 device)
{
    u32 first = device * TGPU_CONTEXTS_PER_DEVICE;
    u32 limit = first + TGPU_CONTEXTS_PER_DEVICE;

    for (u32 index = first; index < limit; index++) {
        if (contexts[index].active && !contexts[index].closing &&
            contexts[index].owner == owner &&
            contexts[index].kind == TGPU_CONTEXT_KIND_PRIMARY) {
            return &contexts[index];
        }
    }
    return NULL;
}

static int primary_context_retain(TgpuPrimaryContextRequest *request)
{
    TaskControlBlock *owner = task_current();
    TgpuKmdContext *context;
    reg_t flags;

    if (!owner || request->device >= gpu_device_count() || request->flags ||
        request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&contexts_lock);
    context = primary_context_find(owner, request->device);
    if (context) {
        if (!context->resources_active) {
            context->closing = true;
            int status = context_resources_init(context);

            context->closing = false;
            if (status != TGPU_SUCCESS) {
                spin_unlock_irqrestore(&contexts_lock, flags);
                return status;
            }
        }
        context->primary_retain_count++;
        request->context = make_handle(context - contexts,
                                       context->generation);
        request->active = context->resources_active;
        request->resource_epoch = context->resource_epoch;
        request->retain_count = context->primary_retain_count;
        spin_unlock_irqrestore(&contexts_lock, flags);
        return TGPU_SUCCESS;
    }
    spin_unlock_irqrestore(&contexts_lock, flags);
    TgpuContextRequest create = {
        .version = TGPU_UAPI_VERSION,
        .device = request->device,
    };
    int status = context_create_kind(&create, TGPU_CONTEXT_KIND_PRIMARY,
                                     false);
    if (status == TGPU_SUCCESS) {
        request->context = create.context;
        request->active = 1;
        request->resource_epoch = 1;
        request->retain_count = 1;
    }
    return status;
}

static int primary_context_get_state(TgpuPrimaryContextRequest *request)
{
    TaskControlBlock *owner = task_current();
    reg_t flags;

    if (!owner || request->device >= gpu_device_count() || request->flags ||
        request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&contexts_lock);
    TgpuKmdContext *context = primary_context_find(owner, request->device);
    if (context) {
        request->context = make_handle(context - contexts,
                                       context->generation);
        request->active = context->resources_active;
        request->resource_epoch = context->resource_epoch;
        request->retain_count = context->primary_retain_count;
    } else {
        request->context = 0;
        request->active = 0;
        request->resource_epoch = 0;
        request->retain_count = 0;
    }
    spin_unlock_irqrestore(&contexts_lock, flags);
    return TGPU_SUCCESS;
}

static int primary_context_release(TgpuPrimaryContextRequest *request)
{
    TaskControlBlock *owner = task_current();
    TgpuKmdContext *context;
    TgpuContext handle;
    bool last;
    reg_t flags;

    if (!owner || request->device >= gpu_device_count() || request->flags ||
        request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&contexts_lock);
    context = primary_context_find(owner, request->device);
    if (!context || !context->primary_retain_count) {
        spin_unlock_irqrestore(&contexts_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    context->primary_retain_count--;
    handle = make_handle(context - contexts, context->generation);
    last = context->primary_retain_count == 0;
    request->context = handle;
    request->active = context->resources_active;
    request->resource_epoch = context->resource_epoch;
    request->retain_count = context->primary_retain_count;
    spin_unlock_irqrestore(&contexts_lock, flags);
    if (last && context->resources_active) {
        int status = context_cleanup(context, handle, owner, false);

        request->active = context->resources_active;
        request->resource_epoch = context->resource_epoch;
        if (status != TGPU_SUCCESS) {
            return status;
        }
    }
    return TGPU_SUCCESS;
}

static int primary_context_reset(TgpuPrimaryContextRequest *request)
{
    TaskControlBlock *owner = task_current();
    TgpuKmdContext *context;
    TgpuContext handle;
    reg_t flags;
    int status;

    if (!owner || request->device >= gpu_device_count() || request->flags ||
        request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&contexts_lock);
    context = primary_context_find(owner, request->device);
    if (!context) {
        spin_unlock_irqrestore(&contexts_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    handle = make_handle(context - contexts, context->generation);
    if (!context->resources_active) {
        context->resource_epoch = next_generation(context->resource_epoch);
        request->context = handle;
        request->resource_epoch = context->resource_epoch;
        request->retain_count = context->primary_retain_count;
        request->active = 0;
        spin_unlock_irqrestore(&contexts_lock, flags);
        return TGPU_SUCCESS;
    }
    spin_unlock_irqrestore(&contexts_lock, flags);
    status = context_cleanup(context, handle, owner, false);
    flags = spin_lock_irqsave(&contexts_lock);
    if (context->active && context->owner == owner &&
        !context->resources_active && !context->closing) {
        context->closing = true;
        int init_status = context_resources_init(context);

        context->closing = false;
        if (status == TGPU_SUCCESS) {
            status = init_status;
        }
    }
    request->context = handle;
    request->resource_epoch = context->resource_epoch;
    request->retain_count = context->primary_retain_count;
    request->active = context->resources_active;
    spin_unlock_irqrestore(&contexts_lock, flags);
    return status;
}
static int host_allocation_order(u64 size, u32 *order, u64 *mapped_size)
{
    u64 pages;
    u64 allocated = 1;
    u32 current = 0;
    if (!size || size > GPGPU_DMA_MAX_BYTES || !order || !mapped_size ||
        size > ~(u64)0 - (PAGE_SIZE - 1)) {
        return TGPU_ERROR_INVALID;
    }
    *mapped_size = PGROUNDUP(size);
    pages = *mapped_size / PAGE_SIZE;
    while (allocated < pages && current < 12U) {
        allocated <<= 1;
        current++;
    }
    if (allocated < pages) {
        return TGPU_ERROR_NO_MEMORY;
    }
    *order = current;
    return TGPU_SUCCESS;
}
static int host_range_unmapped(PageTable *page_table, u64 address, u64 size)
{
    for (u64 current = address; current < address + size;
         current += PAGE_SIZE) {
        PageTableEntry *pte = find_pte(
            page_table, floor_virts(virt_addr_from_size_t(current)));
        if (pte && PageTableEntry_is_valid(pte)) {
            return TGPU_ERROR_BUSY;
        }
    }
    return TGPU_SUCCESS;
}

static int managed_ensure_l2(TgpuKmdContext *context, u64 va)
{
    u32 l1 = (va >> 24) & 0xff;

    if (!context->l2_table[l1]) {
        u64 table = vram_alloc_ctrl_aligned(context->device, GPGPU_VM_TABLE_ALIGN,
                                            GPGPU_VM_TABLE_ALIGN);
        u64 root_entry;

        if (table == VRAM_ALLOC_FAIL) {
            return TGPU_ERROR_NO_MEMORY;
        }
        gpu_upload(context->device, table, zero_vm_table, sizeof(zero_vm_table));
        context->l2_table[l1] = table;
        context->page_table_pages++;
        root_entry = table | GPGPU_VM_PTE_VALID;
        gpu_upload(context->device, context->vm_root + (u64)l1 * sizeof(root_entry),
                   &root_entry, sizeof(root_entry));
    }
    return TGPU_SUCCESS;
}

static void managed_write_pte(TgpuKmdContext *context, u64 va, u64 entry)
{
    u32 l1 = (va >> 24) & 0xff;
    u32 l2 = (va >> 16) & 0xff;

    gpu_write_pte(context->device, context->l2_table[l1] + (u64)l2 * sizeof(entry), entry);
}

static void managed_unmap_cpu_block(TgpuKmdContext *context, u64 va)
{
    for (u32 page = 0; page < TGPU_MANAGED_BLOCK_SIZE / PAGE_SIZE; page++) {
        PageTableEntry *pte = find_pte(
            &context->owner->pagetable,
            floor_virts(virt_addr_from_size_t(va + (u64)page * PAGE_SIZE)));

        if (pte) {
            pte->bits = 0;
        }
    }
}

static int managed_map_cpu_block(TgpuKmdContext *context, u64 va,
                                 const DmaBuffer *ram)
{
    if (host_range_unmapped(&context->owner->pagetable, va,
                            TGPU_MANAGED_BLOCK_SIZE) != TGPU_SUCCESS) {
        return TGPU_ERROR_BUSY;
    }
    PageTable_map(&context->owner->pagetable, virt_addr_from_size_t(va),
                  phys_addr_from_size_t(ram->phys_addr),
                  TGPU_MANAGED_BLOCK_SIZE, PTE_R | PTE_W | PTE_U);
    sfence_vma();
    return TGPU_SUCCESS;
}

static TgpuManagedBlock *managed_block_for_va(TgpuKmdContext *context,
                                              TgpuKmdMemory *memory,
                                              u64 va, u32 *block_index)
{
    u64 offset;
    u32 relative;

    if (!memory || !memory->managed || va < memory->gpu_va ||
        va >= memory->gpu_va + memory->mapped_size) {
        return NULL;
    }
    offset = va - memory->gpu_va;
    relative = offset / TGPU_MANAGED_BLOCK_SIZE;
    if (relative >= memory->managed_block_count) {
        return NULL;
    }
    if (block_index) {
        *block_index = relative;
    }
    return &context->managed_blocks[memory->managed_first_block + relative];
}

static int managed_begin_lease_locked(TgpuKmdContext *context)
{
    if (!context->managed_object_count || context->managed_lease) {
        return TGPU_SUCCESS;
    }
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        TgpuKmdMemory *memory = &context->memory[index];

        if (!memory->active || !memory->managed) {
            continue;
        }
        for (u32 block = 0; block < memory->managed_block_count; block++) {
            managed_unmap_cpu_block(
                context, memory->gpu_va +
                         (u64)block * TGPU_MANAGED_BLOCK_SIZE);
        }
    }
    sfence_vma();
    context->managed_lease = true;
    return TGPU_SUCCESS;
}

static void managed_alloc_rollback_locked(
    TgpuKmdContext *context, TgpuKmdMemory *memory, TgpuMemory handle,
    TgpuVaReservation reservation, u64 address, u64 mapped, u32 first,
    u32 blocks, bool mappings_published)
{
    for (u32 block = 0; block < blocks; block++) {
        TgpuManagedBlock *managed =
            &context->managed_blocks[first + block];

        if (mappings_published) {
            u64 va = address + (u64)block * TGPU_MANAGED_BLOCK_SIZE;

            managed_unmap_cpu_block(context, va);
            managed_write_pte(context, va, 0);
        }
        if (managed->ram.cpu_addr) {
            dma_free_pages(&managed->ram);
        }
        memset(managed, 0, sizeof(*managed));
    }
    if (mappings_published) {
        sfence_vma();
    }
    gpuva_unmap(&context->va_space, address, mapped);
    memory->managed = false;
    memory->managed_reservation = 0;
    memory->legacy_reservation = 0;
    memory->gpu_va = 0;
    owner_managed_release(context, address, mapped);
    reservation_destroy(context, reservation);
    memory_destroy_object(context, handle);
}

static int managed_alloc(TgpuManagedRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *memory;
    TgpuMemory handle = 0;
    TgpuVaReservation reservation = 0;
    u64 mapped;
    u64 address = 0;
    u32 blocks;
    u32 first = TGPU_MAX_MANAGED_BLOCKS;
    reg_t flags;
    int status = TGPU_ERROR_NO_MEMORY;

    if (!context || request->flags || request->memory || request->device_ptr ||
        !request->size || request->size >
            (u64)TGPU_MAX_MANAGED_BLOCKS * TGPU_MANAGED_BLOCK_SIZE) {
        return TGPU_ERROR_INVALID;
    }
    mapped = (request->size + TGPU_MANAGED_BLOCK_SIZE - 1) &
             ~(u64)(TGPU_MANAGED_BLOCK_SIZE - 1);
    blocks = mapped / TGPU_MANAGED_BLOCK_SIZE;
    flags = spin_lock_irqsave(&context->vm_lock);
    if (context->managed_object_count >= TGPU_MAX_MANAGED_OBJECTS ||
        blocks > TGPU_MAX_MANAGED_BLOCKS - context->managed_block_count ||
        context->bind_count) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_NO_MEMORY;
    }
    for (u32 candidate = 0;
         candidate + blocks <= TGPU_MAX_MANAGED_BLOCKS; candidate++) {
        bool free = true;

        for (u32 block = 0; block < blocks; block++) {
            free &= !context->managed_blocks[candidate + block].active;
        }
        if (free) {
            first = candidate;
            break;
        }
    }
    if (first == TGPU_MAX_MANAGED_BLOCKS) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_NO_MEMORY;
    }
    for (address = TGPU_MANAGED_VA_START;
         address + mapped <= TGPU_MANAGED_VA_END;
         address += TGPU_MANAGED_BLOCK_SIZE) {
        u64 candidate = address;

        if (host_range_unmapped(&context->owner->pagetable, address,
                                mapped) != TGPU_SUCCESS) {
            continue;
        }
        if (!owner_managed_reserve(context, address, mapped)) {
            continue;
        }
        status = reservation_create(context, &candidate, mapped,
                                    TGPU_MANAGED_BLOCK_SIZE,
                                    TGPU_VA_FIXED, &reservation);
        if (status == TGPU_SUCCESS) {
            address = candidate;
            break;
        }
        owner_managed_release(context, address, mapped);
    }
    if (!reservation) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    status = memory_create_object(context, request->size, false, &handle);
    if (status != TGPU_SUCCESS) {
        owner_managed_release(context, address, mapped);
        reservation_destroy(context, reservation);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    memory = get_memory(context, handle);
    memory->managed = true;
    memory->managed_first_block = first;
    memory->managed_block_count = blocks;
    memory->managed_reservation = reservation;
    memory->legacy_reservation = reservation;
    memory->gpu_va = address;
    status = gpuva_map(&context->va_space, address, mapped, handle,
                       memory->physical_offset,
                       TGPU_VM_READ | TGPU_VM_WRITE);
    if (status != TGPU_SUCCESS) {
        memory->legacy_reservation = 0;
        memory->managed_reservation = 0;
        memory->managed = false;
        owner_managed_release(context, address, mapped);
        memory_destroy_object(context, handle);
        reservation_destroy(context, reservation);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    for (u32 block = 0; block < blocks; block++) {
        status = managed_ensure_l2(
            context, address + (u64)block * TGPU_MANAGED_BLOCK_SIZE);
        if (status != TGPU_SUCCESS) {
            break;
        }
    }
    if (status == TGPU_SUCCESS) {
        for (u32 block = 0; block < blocks; block++) {
            TgpuManagedBlock *managed =
                &context->managed_blocks[first + block];

            if (dma_alloc_pages(4, &managed->ram) != 0) {
                status = TGPU_ERROR_NO_MEMORY;
                break;
            }
            managed->active = true;
            managed->memory_index = memory - context->memory;
            managed->residency = TGPU_MANAGED_CPU_RESIDENT;
            memset(managed->ram.cpu_addr, 0, TGPU_MANAGED_BLOCK_SIZE);
        }
    }
    if (status != TGPU_SUCCESS) {
        managed_alloc_rollback_locked(context, memory, handle, reservation,
                                      address, mapped, first, blocks, false);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    for (u32 block = 0; block < blocks; block++) {
        u64 va = address + (u64)block * TGPU_MANAGED_BLOCK_SIZE;
        u64 vram = memory->physical_offset +
                   (u64)block * TGPU_MANAGED_BLOCK_SIZE;

        managed_write_pte(context, va, vram | GPGPU_VM_PTE_MANAGED);
        status = managed_map_cpu_block(
            context, va, &context->managed_blocks[first + block].ram);
        if (status != TGPU_SUCCESS) {
            break;
        }
    }
    if (status != TGPU_SUCCESS) {
        managed_alloc_rollback_locked(context, memory, handle, reservation,
                                      address, mapped, first, blocks, true);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    memory->map_refs = 1;
    context->managed_object_count++;
    context->managed_block_count += blocks;
    context->residency_generation =
        next_generation(context->residency_generation);
    context->vm_generation = next_generation(context->vm_generation);
    request->memory = handle;
    request->device_ptr = address;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}

static int managed_query(TgpuManagedRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *memory;
    reg_t flags;

    if (!context || request->flags) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, request->memory);
    if (!memory || !memory->managed) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    request->size = memory->size;
    request->device_ptr = memory->gpu_va;
    request->gpu_faults = memory->managed_gpu_faults;
    request->cpu_faults = memory->managed_cpu_faults;
    request->h2d_migrations = memory->managed_h2d;
    request->d2h_migrations = memory->managed_d2h;
    request->migration_failures = memory->managed_failures;
    request->resumes = memory->managed_resumes;
    request->cpu_resident_blocks = 0;
    request->gpu_resident_blocks = 0;
    request->poisoned_blocks = 0;
    for (u32 block = 0; block < memory->managed_block_count; block++) {
        u8 state = context->managed_blocks[
            memory->managed_first_block + block].residency;
        request->cpu_resident_blocks +=
            state == TGPU_MANAGED_CPU_RESIDENT;
        request->gpu_resident_blocks +=
            state == TGPU_MANAGED_GPU_RESIDENT;
        request->poisoned_blocks += state == TGPU_MANAGED_POISONED;
    }
    request->residency_generation = context->residency_generation;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}

int gpu_umd_managed_fault_service(GpuDevice *device, u32 context_id,
                                  u32 va, u32 access,
                                  u32 reset_generation, u64 dispatch_id)
{
    TgpuKmdContext *context;
    TgpuKmdMemory *memory;
    TgpuManagedBlock *block;
    const TgpuVma *vma;
    u32 block_index;
    TgpuMemory memory_handle;
    u64 block_va;
    u64 vram;
    u64 ram;
    reg_t flags;
    int status;
    GpuTraceIdentity trace_identity = { 0 };

    if (!device || !context_id ||
        context_id > TGPU_CONTEXTS_PER_DEVICE ||
        reset_generation != gpu_reset_generation(device) ||
        (access != GPGPU_VM_ACCESS_READ &&
         access != GPGPU_VM_ACCESS_WRITE)) {
        return TGPU_ERROR_INVALID;
    }
    context = NULL;
    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        if (contexts[index].active && contexts[index].device == device &&
            contexts[index].context_id == context_id) {
            context = &contexts[index];
            break;
        }
    }
    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    if (!gpu_trace_resolve_dispatch(device, dispatch_id,
                                    &trace_identity)) {
        trace_identity.dispatch_id = dispatch_id;
        trace_identity.task_id = task_slot_id(context->owner);
        trace_identity.context_id = context_id;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    if (!context->active || context->context_id != context_id ||
        !context->managed_lease) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    vma = gpuva_lookup(&context->va_space, va);
    memory = vma ? get_memory(context, vma->memory) : NULL;
    block = managed_block_for_va(context, memory, va, &block_index);
    if (!block ||
        !(vma->permissions & (access == GPGPU_VM_ACCESS_WRITE
                            ? TGPU_VM_WRITE : TGPU_VM_READ))) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    memory->managed_gpu_faults++;
    if (block->residency == TGPU_MANAGED_GPU_RESIDENT) {
        block->dirty |= access == GPGPU_VM_ACCESS_WRITE;
        memory->managed_resumes++;
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_SUCCESS;
    }
    if (block->residency != TGPU_MANAGED_CPU_RESIDENT) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    memory_handle = vma->memory;
    block->residency = TGPU_MANAGED_MIGRATING_TO_GPU;
    block_va = memory->gpu_va +
               (u64)block_index * TGPU_MANAGED_BLOCK_SIZE;
    vram = memory->physical_offset +
           (u64)block_index * TGPU_MANAGED_BLOCK_SIZE;
    ram = block->ram.phys_addr;
    spin_unlock_irqrestore(&context->vm_lock, flags);

    /* Linux HMM-style ownership transfer: the CPU mapping was revoked when
     * the GPU lease began; copy into reserved device-private storage before
     * publishing the valid GPU leaf. */
    gpu_trace_migration(context->device, true, true, &trace_identity,
                        TGPU_MANAGED_BLOCK_SIZE, 0);
    status = gpu_dma_copy(context->device, ram, vram, TGPU_MANAGED_BLOCK_SIZE, true,
                          TGPU_TIMEOUT_DEFAULT);
    gpu_trace_migration(context->device, false, true, &trace_identity,
                        TGPU_MANAGED_BLOCK_SIZE, status);
    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, memory_handle);
    block = managed_block_for_va(context, memory, va, &block_index);
    if (status != TGPU_SUCCESS ||
        reset_generation != gpu_reset_generation(context->device) ||
        !context->active || context->context_id != context_id ||
        !context->managed_lease || !block ||
        block->residency != TGPU_MANAGED_MIGRATING_TO_GPU) {
        if (memory) {
            memory->managed_failures++;
        }
        if (block) {
            block->residency = TGPU_MANAGED_POISONED;
        }
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_EXECUTION;
    }
    managed_write_pte(context, block_va,
                      vram | GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF |
                      GPGPU_VM_PTE_READ | GPGPU_VM_PTE_WRITE);
    if (gpu_vm_range_invalidate(context->device, context_id, block_va, 1) != 0) {
        managed_write_pte(context, block_va,
                          vram | GPGPU_VM_PTE_MANAGED);
        block->residency = TGPU_MANAGED_POISONED;
        memory->managed_failures++;
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_EXECUTION;
    }
    block->residency = TGPU_MANAGED_GPU_RESIDENT;
    block->dirty = access == GPGPU_VM_ACCESS_WRITE;
    memory->managed_h2d++;
    memory->managed_resumes++;
    context->residency_generation =
        next_generation(context->residency_generation);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}

int gpu_umd_managed_cpu_fault(u64 va, bool write)
{
    finish_deferred_recoveries();
    TaskControlBlock *owner = task_current();
    TgpuKmdContext *context = NULL;
    TgpuKmdMemory *memory = NULL;
    TgpuManagedBlock *block = NULL;
    u32 block_index = 0;
    TgpuMemory memory_handle = 0;
    u64 block_va = 0;
    u64 vram = 0;
    u64 ram = 0;
    reg_t flags = 0;
    int status;
    GpuTraceIdentity trace_identity;

    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        const TgpuVma *vma;

        if (!contexts[index].active || contexts[index].owner != owner) {
            continue;
        }
        flags = spin_lock_irqsave(&contexts[index].vm_lock);
        vma = gpuva_lookup(&contexts[index].va_space, va);
        memory = vma ? get_memory(&contexts[index], vma->memory) : NULL;
        block = managed_block_for_va(&contexts[index], memory, va,
                                     &block_index);
        if (block) {
            context = &contexts[index];
            memory_handle = vma->memory;
            break;
        }
        spin_unlock_irqrestore(&contexts[index].vm_lock, flags);
    }
    if (!context || !memory || !block) {
        return TGPU_ERROR_INVALID;
    }
    memory->managed_cpu_faults++;
    if (context->managed_lease) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        status = synchronize_context(context);
        if (status != TGPU_SUCCESS) {
            return status;
        }
        flags = spin_lock_irqsave(&context->vm_lock);
        memory = get_memory(context, memory_handle);
        block = managed_block_for_va(context, memory, va, &block_index);
        if (!memory || !block) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_STALE;
        }
        context->managed_lease = false;
    }
    block_va = memory->gpu_va +
               (u64)block_index * TGPU_MANAGED_BLOCK_SIZE;
    if (block->residency == TGPU_MANAGED_CPU_RESIDENT) {
        status = managed_map_cpu_block(context, block_va, &block->ram);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    if (block->residency != TGPU_MANAGED_GPU_RESIDENT) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_EXECUTION;
    }
    vram = memory->physical_offset +
           (u64)block_index * TGPU_MANAGED_BLOCK_SIZE;
    ram = block->ram.phys_addr;
    managed_write_pte(context, block_va, vram | GPGPU_VM_PTE_MANAGED);
    if (gpu_vm_range_invalidate(context->device, context->context_id, block_va, 1) != 0) {
        block->residency = TGPU_MANAGED_POISONED;
        memory->managed_failures++;
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_EXECUTION;
    }
    block->residency = TGPU_MANAGED_MIGRATING_TO_CPU;
    spin_unlock_irqrestore(&context->vm_lock, flags);

    gpu_trace_work_identity(context->device, context->context_id, 0,
                            block_va, 0, &trace_identity);
    gpu_trace_migration(context->device, true, false, &trace_identity,
                        TGPU_MANAGED_BLOCK_SIZE, 0);
    status = gpu_dma_copy(context->device, ram, vram, TGPU_MANAGED_BLOCK_SIZE, false,
                          TGPU_TIMEOUT_DEFAULT);
    gpu_trace_migration(context->device, false, false, &trace_identity,
                        TGPU_MANAGED_BLOCK_SIZE, status);
    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, memory_handle);
    block = managed_block_for_va(context, memory, va, &block_index);
    if (status != TGPU_SUCCESS || !block ||
        block->residency != TGPU_MANAGED_MIGRATING_TO_CPU) {
        if (memory) {
            memory->managed_failures++;
        }
        if (block) {
            block->residency = TGPU_MANAGED_POISONED;
        }
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_EXECUTION;
    }
    block->residency = TGPU_MANAGED_CPU_RESIDENT;
    block->dirty = write;
    memory->managed_d2h++;
    context->residency_generation =
        next_generation(context->residency_generation);
    status = managed_map_cpu_block(context, block_va, &block->ram);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static int host_alloc(TgpuHostMemoryRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdHostMemory *host = NULL;
    DmaBuffer buffer = { 0 };
    u64 mapped_size;
    u64 user_ptr;
    u32 order;
    u32 slot = 0;
    u32 generation;
    reg_t flags;
    int status;
    if (!context || request->flags || request->host_memory ||
        request->user_ptr || !request->size) {
        return TGPU_ERROR_INVALID;
    }
    status = host_allocation_order(request->size, &order, &mapped_size);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    for (slot = 0; slot < TGPU_MAX_HOST_REGIONS; slot++) {
        if (!context->host_memory[slot].active) {
            host = &context->host_memory[slot];
            break;
        }
    }
    if (!host) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_NO_MEMORY;
    }
    generation = allocate_object_generation();
    memset(host, 0, sizeof(*host));
    host->generation = generation;
    host->active = true;
    host->allocated = true;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    user_ptr = TGPU_HOST_VA_BASE +
        (u64)(context - contexts) * TGPU_HOST_CONTEXT_STRIDE +
        (u64)slot * TGPU_HOST_SLOT_STRIDE;
    if (dma_alloc_pages(order, &buffer) != 0) {
        status = TGPU_ERROR_NO_MEMORY;
        goto abort_slot;
    }
    if (host_range_unmapped(&context->owner->pagetable,
                            user_ptr, mapped_size) != TGPU_SUCCESS) {
        status = TGPU_ERROR_BUSY;
        goto abort_buffer;
    }
    PageTable_map(&context->owner->pagetable,
                  virt_addr_from_size_t(user_ptr),
                  phys_addr_from_size_t(buffer.phys_addr), mapped_size,
                  PTE_R | PTE_W | PTE_U);
    sfence_vma();
    flags = spin_lock_irqsave(&context->vm_lock);
    host = &context->host_memory[slot];
    if (!host->active || host->generation != generation ||
        !host->allocated) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        PageTable_unmap_range(&context->owner->pagetable,
                              user_ptr, mapped_size);
        status = TGPU_ERROR_STALE;
        goto abort_buffer;
    }
    host->physically_contiguous = true;
    host->user_ptr = user_ptr;
    host->size = request->size;
    host->mapped_size = mapped_size;
    host->physical_address = buffer.phys_addr;
    host->buffer = buffer;
    status = host_backing_attach(context->owner, buffer.phys_addr,
                                 (u64)PAGE_SIZE << order, true, user_ptr,
                                 mapped_size, &buffer,
                                 &host->backing_index);
    if (status != TGPU_SUCCESS) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        PageTable_unmap_range(&context->owner->pagetable,
                              user_ptr, mapped_size);
        goto abort_buffer;
    }
    request->host_memory = make_handle(slot, generation);
    request->user_ptr = user_ptr;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
abort_buffer:
    dma_free_pages(&buffer);
abort_slot:
    flags = spin_lock_irqsave(&context->vm_lock);
    host = &context->host_memory[slot];
    if (host->active && host->generation == generation) {
        memset(host, 0, sizeof(*host));
        host->generation = generation;
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static int host_register(TgpuHostMemoryRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdHostMemory *host = NULL;
    u64 physical = 0;
    bool contiguous = false;
    u16 backing_index = 0;
    u16 noncontig_index = 0;
    u32 slot;
    u32 generation;
    reg_t flags;
    if (!context || request->flags || request->host_memory ||
        !request->user_ptr || !request->size ||
        request->size > GPGPU_DMA_MAX_BYTES) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    if (managed_range_intersects_locked(context, request->user_ptr,
                                        request->size)) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_NOT_SUPPORTED;
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    if (
        PageTable_user_range(&context->owner->pagetable,
                             request->user_ptr, request->size,
                             PTE_R | PTE_W, &physical,
                             &contiguous) != 0) {
        return TGPU_ERROR_INVALID;
    }
    /* Fresh noncontiguous registrations retain their pageable staging path,
     * but no page may alias an already published canonical backing. */
    if (!contiguous) {
        int alias_status = host_noncontig_attach(
            context->owner, request->user_ptr, request->size,
            &noncontig_index);
        if (alias_status != TGPU_SUCCESS) return alias_status;
    } else {
        int attach_status = host_backing_attach(
            context->owner, physical, request->size, false,
            request->user_ptr, 0, NULL, &backing_index);
        if (attach_status != TGPU_SUCCESS) return attach_status;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    for (slot = 0; slot < TGPU_MAX_HOST_REGIONS; slot++) {
        TgpuKmdHostMemory *current = &context->host_memory[slot];
        u64 start = request->user_ptr;
        u64 end = start + request->size;
        if (current->active && start < current->user_ptr + current->size &&
            current->user_ptr < end) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            host_backing_detach(backing_index);
            host_noncontig_detach(noncontig_index);
            return TGPU_ERROR_BUSY;
        }
        if (!host && !current->active) {
            host = current;
        }
    }
    if (!host) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        host_backing_detach(backing_index);
        host_noncontig_detach(noncontig_index);
        return TGPU_ERROR_NO_MEMORY;
    }
    slot = host - context->host_memory;
    generation = allocate_object_generation();
    memset(host, 0, sizeof(*host));
    host->active = true;
    host->generation = generation;
    host->physically_contiguous = contiguous;
    host->user_ptr = request->user_ptr;
    host->size = request->size;
    host->mapped_size = PGROUNDUP(
        (request->user_ptr & (PAGE_SIZE - 1)) + request->size);
    host->physical_address = physical;
    host->backing_index = backing_index;
    host->noncontig_index = noncontig_index;
    request->host_memory = make_handle(slot, generation);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
static int host_release(TgpuHostMemoryRequest *request, bool allocated)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdHostMemory *host;
    DmaBuffer buffer = { 0 };
    u16 backing_index;
    u16 noncontig_index;
    u64 user_ptr;
    u64 mapped_size;
    u32 generation;
    reg_t flags;
    if (!context || request->flags || request->size || !request->user_ptr) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    host = get_host_memory(context, request->host_memory, NULL);
    if (!host || host->allocated != allocated ||
        host->user_ptr != request->user_ptr) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    if (host->inflight || host->graph_refs) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    backing_index = host->backing_index;
    noncontig_index = host->noncontig_index;
    if (allocated && backing_index) {
        reg_t backing_flags = spin_lock_irqsave(&host_backing_lock);
        bool imported = host_backings[backing_index].attachments > 1;
        spin_unlock_irqrestore(&host_backing_lock, backing_flags);
        if (imported) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_BUSY;
        }
    }
    generation = host->generation;
    user_ptr = host->user_ptr;
    mapped_size = host->mapped_size;
    buffer = host->buffer;
    memset(host, 0, sizeof(*host));
    host->generation = generation;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    host_backing_detach(backing_index);
    host_noncontig_detach(noncontig_index);
    if (allocated && !backing_index) {
        PageTable_unmap_range(&context->owner->pagetable,
                              user_ptr, mapped_size);
        dma_free_pages(&buffer);
    }
    return TGPU_SUCCESS;
}

static int memory_map_legacy(TgpuKmdContext *context, u64 physical,
                             u64 size, u32 permissions, bool imported,
                             TgpuMemory *handle, u64 *device_ptr)
{
    TgpuVmBindOp operation;
    TgpuVmFence fence;
    TgpuMemory memory_handle;
    TgpuVaReservation reservation;
    u64 address = 0;
    int status;
    reg_t flags;

    flags = spin_lock_irqsave(&context->vm_lock);
    /* reservation_create mutates the published VA tree.  A pending bind owns
     * a snapshot that will replace that tree at commit, so legacy malloc must
     * not insert a reservation behind the snapshot. */
    if (context->bind_count) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    status = reservation_create(context, &address, size,
                                GPGPU_VM_PAGE_SIZE, 0, &reservation);
    if (status != TGPU_SUCCESS) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    status = memory_publish_object(context, physical, size, false,
                                   imported, &memory_handle);
    if (status != TGPU_SUCCESS) {
        reservation_destroy(context, reservation);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    operation = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_MAP,
        .memory = memory_handle,
        .permissions = permissions,
        .va = address,
        .size = align_up_vm(size),
    };
    status = vm_enqueue_bind_locked(context, &operation, 1, 0, &fence);
    if (status != TGPU_SUCCESS) {
        memory_destroy_object(context, memory_handle);
        reservation_destroy(context, reservation);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    status = vm_fence_wait(context, fence);
    if (status != TGPU_SUCCESS) {
        /* A timed-out asynchronous bind still owns its BO and VA shadow.
         * Context teardown is the only safe reclamation point. */
        return status;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    TgpuKmdMemory *memory = get_memory(context, memory_handle);
    if (!memory) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    memory->gpu_va = address;
    memory->legacy_reservation = reservation;
    *device_ptr = address;
    *handle = memory_handle;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}

static int memory_alloc(TgpuMemoryRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);

    if (!context || !request->size) {
        return TGPU_ERROR_INVALID;
    }
    return memory_map_legacy(context, 0, request->size,
                             TGPU_VM_READ | TGPU_VM_WRITE, false,
                             &request->memory, &request->device_ptr);
}

static int preload_import(TgpuPreloadImportRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    u64 physical;
    u64 size;
    if (!context || request->flags || request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    if (request->kind == TGPU_PRELOAD_WEIGHTS) {
        physical = weights_base(context->device);
        size = weights_size(context->device);
    } else if (request->kind == TGPU_PRELOAD_SINCOS) {
        physical = sincos_base(context->device);
        size = SINCOS_EXPECTED_SIZE;
    } else {
        return TGPU_ERROR_INVALID;
    }
    u64 vram_size = gpu_pci_devices[context->device_ordinal]->bar[2].size;
    if (!physical || !size || physical > vram_size ||
        size > vram_size - physical) {
        return TGPU_ERROR_NOT_SUPPORTED;
    }
    request->size = size;
    return memory_map_legacy(context, physical, size, TGPU_VM_READ, true,
                             &request->memory, &request->device_ptr);
}
static int memory_free(TgpuMemoryRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *memory;
    TgpuVaReservation reservation;
    TgpuMemory handle = request->memory;
    u64 gpu_va;
    u64 mapped_size;
    reg_t flags;
    int status;
    flags = context ? spin_lock_irqsave(&context->vm_lock) : 0;
    memory = get_memory(context, request->memory);
    if (!memory) {
        if (context) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
        }
        return TGPU_ERROR_INVALID;
    }
    if (memory->pool_owned) {
        u32 memory_index = (u32)(memory - context->memory);
        u32 lease_generation = memory->pool_lease_generation;

        if (memory->graph_refs) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_BUSY;
        }
        spin_unlock_irqrestore(&context->vm_lock, flags);
        status = synchronize_context(context);
        if (status != TGPU_SUCCESS) {
            return status;
        }
        flags = spin_lock_irqsave(&context->vm_lock);
        memory = get_memory(context, handle);
        if (!memory || memory->pool_lease_generation != lease_generation ||
            memory->graph_refs) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return memory ? TGPU_ERROR_BUSY : TGPU_ERROR_STALE;
        }
        status = mem_pool_release_block_locked(context, memory_index);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    if (memory->managed) {
        u32 first = memory->managed_first_block;
        u32 blocks = memory->managed_block_count;
        u64 managed_va = memory->gpu_va;
        u64 managed_size = memory->mapped_size;
        TgpuVaReservation managed_reservation =
            memory->managed_reservation;

        if (memory->graph_refs) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_BUSY;
        }
        spin_unlock_irqrestore(&context->vm_lock, flags);
        status = synchronize_context(context);
        if (status != TGPU_SUCCESS) {
            return status;
        }
        flags = spin_lock_irqsave(&context->vm_lock);
        memory = get_memory(context, handle);
        if (!memory || !memory->managed ||
            memory->managed_first_block != first ||
            memory->managed_block_count != blocks ||
            memory->gpu_va != managed_va) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_STALE;
        }
        if (memory->graph_refs) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_BUSY;
        }
        for (u32 block = 0; block < blocks; block++) {
            u64 va = managed_va +
                     (u64)block * TGPU_MANAGED_BLOCK_SIZE;
            TgpuManagedBlock *managed =
                &context->managed_blocks[first + block];

            managed_unmap_cpu_block(context, va);
            managed_write_pte(context, va, 0);
            gpu_vm_range_invalidate(context->device, context->context_id, va, 1);
            dma_free_pages(&managed->ram);
            memset(managed, 0, sizeof(*managed));
        }
        sfence_vma();
        context->managed_lease = false;
        context->managed_object_count--;
        context->managed_block_count -= blocks;
        context->residency_generation =
            next_generation(context->residency_generation);
        gpuva_unmap(&context->va_space, managed_va, managed_size);
        memory->map_refs = 0;
        memory->legacy_reservation = 0;
        memory->managed_reservation = 0;
        memory->gpu_va = 0;
        owner_managed_release(context, managed_va, managed_size);
        status = reservation_destroy(context, managed_reservation);
        status = status == TGPU_SUCCESS
            ? memory_destroy_object(context, handle) : status;
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    if (!memory->legacy_reservation || !memory->gpu_va) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    if (memory->graph_refs) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    reservation = memory->legacy_reservation;
    gpu_va = memory->gpu_va;
    mapped_size = memory->mapped_size;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    /* cudaFree-like compatibility path: turn the implicit mapping into one
     * explicit unbind fence before releasing VA and BO handles. */
    status = synchronize_context(context);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    TgpuVmBindOp operation = {
        .opcode = TGPU_VM_BIND_UNMAP,
        .va = gpu_va,
        .size = mapped_size,
    };
    TgpuVmFence fence;
    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, handle);
    if (!memory || memory->legacy_reservation != reservation ||
        memory->gpu_va != gpu_va || memory->mapped_size != mapped_size) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    status = vm_enqueue_bind_locked(context, &operation, 1, 0, &fence);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    if (status == TGPU_SUCCESS) {
        status = vm_fence_wait(context, fence);
    }
    if (status != TGPU_SUCCESS) {
        return status;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, handle);
    if (!memory) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    memory->legacy_reservation = 0;
    memory->gpu_va = 0;
    status = reservation_destroy(context, reservation);
    status = status == TGPU_SUCCESS
        ? memory_destroy_object(context, handle) : status;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static TgpuKmdMemPool *memory_mem_pool_locked(TgpuKmdContext *context,
                                               TgpuKmdMemory *memory)
{
    TgpuKmdMemPool *pool;

    if (!context || !memory || !memory->pool_owned ||
        memory->pool_index >= TGPU_MAX_MEM_POOLS) {
        return NULL;
    }
    pool = &context->mem_pools[memory->pool_index];
    return pool->generation == memory->pool_generation ? pool : NULL;
}
static int mem_pool_vm_update_locked(TgpuKmdContext *context,
                                     TgpuKmdMemory *memory, bool map)
{
    TgpuPendingBind *bind;
    TgpuVmBindOp operation;
    int status;

    /* TgpuPendingBind contains a complete GPUVA shadow and is much larger
     * than the kernel stack.  A pool update is only admitted with no queued
     * VM_BIND, so borrow that context-owned queue slot as synchronous
     * scratch instead of putting the transaction on the stack. */
    if (context->bind_count) {
        return TGPU_ERROR_BUSY;
    }
    bind = &context->binds[context->bind_head];
    memset(bind, 0, sizeof(*bind));
    bind->shadow = context->va_space;
    bind->start = ~(u64)0;
    operation = (TgpuVmBindOp) {
        .opcode = map ? TGPU_VM_BIND_MAP : TGPU_VM_BIND_UNMAP,
        .memory = map ? make_handle(
            (u32)(memory - context->memory), memory->generation) : 0,
        .permissions = map ? TGPU_VM_READ | TGPU_VM_WRITE : 0,
        .va = memory->gpu_va,
        .size = memory->mapped_size,
    };
    status = vm_apply_operation(context, &bind->shadow, &operation,
                                &bind->start, &bind->end);
    if (status != TGPU_SUCCESS) {
        memset(bind, 0, sizeof(*bind));
        return status;
    }
    status = vm_prepare_tables(context, bind);
    if (status != TGPU_SUCCESS) {
        memset(bind, 0, sizeof(*bind));
        return status;
    }
    status = vm_publish(context, bind);
    if (status != TGPU_SUCCESS) {
        vm_free_prepared_tables(context, bind);
    }
    memset(bind, 0, sizeof(*bind));
    return status;
}
static int mem_pool_release_block_locked(TgpuKmdContext *context,
                                         u32 memory_index)
{
    TgpuKmdMemory *memory;
    TgpuKmdMemPool *pool;
    TgpuVaReservation reservation;
    u64 mapped_size;
    u64 physical;
    u32 generation;
    int status;

    if (!context || memory_index >= TGPU_MAX_MEMORY_OBJECTS) {
        return TGPU_ERROR_INVALID;
    }
    memory = &context->memory[memory_index];
    if (!memory->active || memory->graph_refs || context->bind_count ||
        !memory->legacy_reservation || !memory->gpu_va) {
        return memory->active ? TGPU_ERROR_BUSY : TGPU_ERROR_INVALID;
    }
    pool = memory_mem_pool_locked(context, memory);
    if (pending_references_memory(context, make_handle(
            memory_index, memory->generation))) {
        return TGPU_ERROR_BUSY;
    }
    reservation = memory->legacy_reservation;
    mapped_size = memory->mapped_size;
    physical = memory->physical_offset;
    generation = memory->generation;
    status = mem_pool_vm_update_locked(context, memory, false);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    memory->map_refs = 0;
    memory->legacy_reservation = 0;
    memory->gpu_va = 0;
    status = reservation_destroy(context, reservation);
    if (status != TGPU_SUCCESS || vram_free(context->device, physical, mapped_size) != 0) {
        return TGPU_ERROR_INVALID;
    }
    if (pool) {
        pool->reserved_current -= mapped_size;
        if (memory->pool_lease) {
            pool->used_current -= mapped_size;
        }
        if (pool->block_count) {
            pool->block_count--;
        }
    }
    memset(memory, 0, sizeof(*memory));
    memory->generation = generation;
    if (pool && pool->retiring && !pool->block_count) {
        u32 pool_generation = pool->generation;
        memset(pool, 0, sizeof(*pool));
        pool->generation = pool_generation;
    }
    return TGPU_SUCCESS;
}
static bool timeline_dependencies_cover(const TgpuStreamQueue *queue,
                                        const TgpuTimelinePoint *point)
{
    if (!queue || !point || !point->ticket) {
        return false;
    }
    for (u32 index = 0; index < queue->pending_dependency_count; index++) {
        const TgpuTimelinePoint *dependency =
            &queue->pending_dependencies[index];
        if (dependency->stream == point->stream &&
            dependency->stream_generation == point->stream_generation &&
            dependency->reset_generation == point->reset_generation &&
            dependency->ticket >= point->ticket) {
            return true;
        }
    }
    return false;
}
static void mem_pool_update_high(TgpuKmdMemPool *pool)
{
    if (pool->reserved_current > pool->reserved_high) {
        pool->reserved_high = pool->reserved_current;
    }
    if (pool->used_current > pool->used_high) {
        pool->used_high = pool->used_current;
    }
}
static TgpuKmdMemory *mem_pool_find_reuse_locked(
    TgpuKmdContext *context, TgpuKmdMemPool *pool, u64 mapped_size,
    TgpuStream stream, TgpuStreamQueue *queue,
    TgpuTimelinePoint *internal_dependency)
{
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        TgpuKmdMemory *memory = &context->memory[index];
        bool same_stream;
        bool follows_event;
        int point_status;

        if (!memory->active || !memory->pool_owned || memory->pool_lease ||
            memory->pool_index != (u32)(pool - context->mem_pools) ||
            memory->pool_generation != pool->generation ||
            memory->mapped_size < mapped_size || memory->graph_refs ||
            memory->pool_terminal_status != TGPU_SUCCESS) {
            continue;
        }
        point_status = memory->pool_free_completed ? TGPU_SUCCESS :
            timeline_point_status_locked(context,
                                         &memory->pool_free_point);
        if (point_status < TGPU_SUCCESS) {
            memory->pool_terminal_status = point_status;
            continue;
        }
        same_stream = memory->pool_free_point.stream == stream &&
            memory->pool_free_point.stream_generation ==
                stream_handle_generation(stream);
        follows_event = pool->reuse_follow_event &&
            timeline_dependencies_cover(queue, &memory->pool_free_point);
        if (same_stream || memory->pool_host_observed || follows_event ||
            (pool->reuse_opportunistic &&
             point_status == TGPU_SUCCESS)) {
            memset(internal_dependency, 0, sizeof(*internal_dependency));
            return memory;
        }
        if (pool->reuse_internal &&
            queue->pending_dependency_count <
                TGPU_DEVICE_SYNC_MAX_FENCES) {
            *internal_dependency = memory->pool_free_point;
            return memory;
        }
    }
    return NULL;
}
static int memory_alloc_async(TgpuMemoryAllocAsyncRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemPool *pool;
    TgpuKmdMemory *memory;
    TgpuStreamQueue *queue;
    TgpuTimelinePoint dependency = { 0 };
    TgpuVaReservation reservation = 0;
    TgpuMemory handle = 0;
    u64 address = 0;
    u64 mapped_size = align_up_vm(request->size);
    u32 memory_index;
    reg_t flags;
    int status;

    if (!context || request->flags || request->memory ||
        request->device_ptr || mapped_size == VRAM_ALLOC_FAIL) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    pool = request->pool ? get_mem_pool(context, request->pool)
                         : get_mem_pool(context,
                                        context->current_mem_pool);
    queue = get_stream_queue(context, request->stream);
    if (!pool || !queue) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    if (!request->size) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_SUCCESS;
    }
    stream_schedule_context_locked(context);
    if (context->bind_count ||
        context->bind_acknowledged != context->bind_submitted ||
        queue->count >= TGPU_STREAM_QUEUE_DEPTH) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    memory = mem_pool_find_reuse_locked(context, pool, mapped_size,
                                        request->stream, queue,
                                        &dependency);
    if (memory) {
        TgpuKmdMemory saved_memory = *memory;

        memory_index = (u32)(memory - context->memory);
        memory->generation = allocate_object_generation();
        memory->pool_lease_generation = allocate_object_generation();
        memory->size = request->size;
        memory->pool_lease = true;
        memory->pool_free_completed = false;
        memory->pool_host_observed = false;
        memset(&memory->pool_free_point, 0,
               sizeof(memory->pool_free_point));
        pool->used_current += memory->mapped_size;
        mem_pool_update_high(pool);
        status = stream_enqueue_mem_pool_marker_locked(
            context, request->stream, memory_index,
            memory->pool_lease_generation, TGPU_MEMPOOL_MARK_ALLOC,
            dependency.ticket ? &dependency : NULL, NULL);
        if (status != TGPU_SUCCESS) {
            pool->used_current -= memory->mapped_size;
            *memory = saved_memory;
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return status;
        }
        request->memory = make_handle(memory_index, memory->generation);
        request->device_ptr = memory->gpu_va;
        stream_schedule_context_locked(context);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_SUCCESS;
    }
    status = reservation_create(context, &address, mapped_size,
                                GPGPU_VM_PAGE_SIZE, 0, &reservation);
    if (status == TGPU_SUCCESS) {
        status = memory_publish_object(context, 0, mapped_size, true,
                                       false, &handle);
    }
    if (status != TGPU_SUCCESS) {
        if (reservation) {
            (void)reservation_destroy(context, reservation);
        }
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    memory = get_memory(context, handle);
    memory_index = (u32)(memory - context->memory);
    memory->size = request->size;
    memory->gpu_va = address;
    memory->legacy_reservation = reservation;
    status = mem_pool_vm_update_locked(context, memory, true);
    if (status != TGPU_SUCCESS) {
        memory->gpu_va = 0;
        memory->legacy_reservation = 0;
        (void)memory_destroy_object(context, handle);
        (void)reservation_destroy(context, reservation);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    memory->pool_owned = true;
    memory->pool_lease = true;
    memory->pool_index = (u8)(pool - context->mem_pools);
    memory->pool_generation = pool->generation;
    memory->pool_lease_generation = 1;
    memory->pool_terminal_status = TGPU_SUCCESS;
    pool->block_count++;
    pool->reserved_current += memory->mapped_size;
    pool->used_current += memory->mapped_size;
    mem_pool_update_high(pool);
    status = stream_enqueue_mem_pool_marker_locked(
        context, request->stream, memory_index,
        memory->pool_lease_generation, TGPU_MEMPOOL_MARK_ALLOC,
        NULL, NULL);
    if (status != TGPU_SUCCESS) {
        (void)mem_pool_release_block_locked(context, memory_index);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    request->memory = handle;
    request->device_ptr = address;
    stream_schedule_context_locked(context);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
static int memory_free_async(TgpuMemoryFreeAsyncRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *memory;
    TgpuKmdMemPool *pool;
    TgpuStreamQueue *queue;
    TgpuTimelinePoint free_point;
    u32 memory_index;
    bool converted_legacy = false;
    reg_t flags;
    int status;

    if (!context || request->flags || request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    queue = get_stream_queue(context, request->stream);
    if (!queue) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    if (!request->memory && !request->device_ptr) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_SUCCESS;
    }
    if (!request->memory || !request->device_ptr) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    memory = get_memory(context, request->memory);
    if (!memory || memory->gpu_va != request->device_ptr) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    if (memory->managed || memory->imported) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_NOT_SUPPORTED;
    }
    if (memory->graph_refs || queue->count >= TGPU_STREAM_QUEUE_DEPTH) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    memory_index = (u32)(memory - context->memory);
    if (!memory->pool_owned) {
        converted_legacy = true;
        memory->pool_owned = true;
        memory->pool_lease = true;
        memory->pool_index = 0xffU;
        memory->pool_lease_generation = 1;
        memory->pool_async_destroy = true;
        memory->pool_terminal_status = TGPU_SUCCESS;
    }
    pool = memory_mem_pool_locked(context, memory);
    status = stream_enqueue_mem_pool_marker_locked(
        context, request->stream, memory_index,
        memory->pool_lease_generation, TGPU_MEMPOOL_MARK_FREE,
        NULL, &free_point);
    if (status != TGPU_SUCCESS) {
        if (converted_legacy) {
            memory->pool_owned = false;
            memory->pool_lease = false;
            memory->pool_index = 0;
            memory->pool_lease_generation = 0;
            memory->pool_async_destroy = false;
        }
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    memory->pool_lease = false;
    memory->pool_free_completed = false;
    memory->pool_host_observed = false;
    memory->pool_free_point = free_point;
    if (pool) {
        pool->used_current -= memory->mapped_size;
    }
    stream_schedule_context_locked(context);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
static int mem_pool_create(TgpuMemPoolRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t flags;

    if (!context || request->pool ||
        request->device != context->device_ordinal ||
        request->attribute || request->flags || request->reserved ||
        request->value ||
        request->allocation_type != TGPU_MEM_ALLOCATION_TYPE_PINNED ||
        request->handle_types != TGPU_MEM_HANDLE_TYPE_NONE ||
        request->location_type != TGPU_MEM_LOCATION_TYPE_DEVICE ||
        request->location_id != (int)context->device_ordinal) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    for (u32 index = 1; index < TGPU_MAX_MEM_POOLS; index++) {
        TgpuKmdMemPool *pool = &context->mem_pools[index];
        if (!pool->active && !pool->retiring) {
            u32 generation = allocate_object_generation();
            memset(pool, 0, sizeof(*pool));
            pool->generation = generation;
            pool->active = true;
            pool->reuse_follow_event = true;
            pool->reuse_opportunistic = true;
            pool->reuse_internal = true;
            request->pool = make_handle(index, generation);
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_ERROR_NO_MEMORY;
}
static int mem_pool_destroy(TgpuMemPoolRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemPool *pool;
    u32 index;
    reg_t flags;

    if (!context || request->device || request->attribute ||
        request->flags || request->allocation_type ||
        request->handle_types || request->location_type ||
        request->location_id || request->value || request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    pool = get_mem_pool(context, request->pool);
    if (!pool || pool->is_default) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    index = (u32)(pool - context->mem_pools);
    pool->active = false;
    pool->retiring = true;
    if (context->current_mem_pool == request->pool) {
        context->current_mem_pool = context->default_mem_pool;
    }
    for (u32 memory_index = 0;
         memory_index < TGPU_MAX_MEMORY_OBJECTS; memory_index++) {
        TgpuKmdMemory *memory = &context->memory[memory_index];
        if (memory->active && memory->pool_owned && !memory->pool_lease &&
            memory->pool_index == index &&
            memory->pool_generation == pool->generation &&
            memory->pool_free_completed && !memory->graph_refs) {
            (void)mem_pool_release_block_locked(context, memory_index);
        }
    }
    if (pool->retiring && !pool->block_count) {
        u32 generation = pool->generation;
        memset(pool, 0, sizeof(*pool));
        pool->generation = generation;
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
static int mem_pool_attribute(TgpuMemPoolRequest *request, bool set)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemPool *pool;
    reg_t flags;

    if (!context || request->device || request->flags ||
        request->allocation_type || request->handle_types ||
        request->location_type || request->location_id ||
        request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    pool = get_mem_pool(context, request->pool);
    if (!pool) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    switch (request->attribute) {
    case TGPU_MEM_POOL_REUSE_FOLLOW_EVENT_DEPENDENCIES:
    case TGPU_MEM_POOL_REUSE_ALLOW_OPPORTUNISTIC:
    case TGPU_MEM_POOL_REUSE_ALLOW_INTERNAL_DEPENDENCIES:
        if (set && request->value > 1) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_INVALID;
        }
        if (request->attribute ==
                TGPU_MEM_POOL_REUSE_FOLLOW_EVENT_DEPENDENCIES) {
            if (set) pool->reuse_follow_event = request->value;
            request->value = pool->reuse_follow_event;
        } else if (request->attribute ==
                       TGPU_MEM_POOL_REUSE_ALLOW_OPPORTUNISTIC) {
            if (set) pool->reuse_opportunistic = request->value;
            request->value = pool->reuse_opportunistic;
        } else {
            if (set) pool->reuse_internal = request->value;
            request->value = pool->reuse_internal;
        }
        break;
    case TGPU_MEM_POOL_RELEASE_THRESHOLD:
        if (set) pool->release_threshold = request->value;
        request->value = pool->release_threshold;
        break;
    case TGPU_MEM_POOL_RESERVED_MEM_CURRENT:
    case TGPU_MEM_POOL_USED_MEM_CURRENT:
        if (set) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_INVALID;
        }
        request->value = request->attribute ==
            TGPU_MEM_POOL_RESERVED_MEM_CURRENT
            ? pool->reserved_current : pool->used_current;
        break;
    case TGPU_MEM_POOL_RESERVED_MEM_HIGH:
    case TGPU_MEM_POOL_USED_MEM_HIGH:
        if (set && request->value) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_INVALID;
        }
        if (request->attribute == TGPU_MEM_POOL_RESERVED_MEM_HIGH) {
            if (set) pool->reserved_high = pool->reserved_current;
            request->value = pool->reserved_high;
        } else {
            if (set) pool->used_high = pool->used_current;
            request->value = pool->used_high;
        }
        break;
    default:
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
static int device_mem_pool(TgpuMemPoolRequest *request, u32 operation)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemPool *pool;
    reg_t flags;

    if (!context || request->device != context->device_ordinal ||
        request->attribute ||
        request->flags || request->allocation_type ||
        request->handle_types || request->location_type ||
        request->location_id || request->value || request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    if (operation == TGPU_OP_DEVICE_SET_MEM_POOL) {
        pool = get_mem_pool(context, request->pool);
        if (!pool) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_INVALID;
        }
        context->current_mem_pool = request->pool;
    } else {
        if (request->pool) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_INVALID;
        }
        request->pool = operation == TGPU_OP_DEVICE_GET_DEFAULT_MEM_POOL
                      ? context->default_mem_pool
                      : context->current_mem_pool;
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
static bool timeline_point_covered_by(const TgpuTimelinePoint *completed,
                                      const TgpuTimelinePoint *target)
{
    return completed && target && target->ticket &&
        completed->stream == target->stream &&
        completed->stream_generation == target->stream_generation &&
        completed->reset_generation == target->reset_generation &&
        completed->ticket >= target->ticket;
}
static void mem_pool_host_synchronize(TgpuKmdContext *context,
                                      const TgpuTimelinePoint *points,
                                      u32 point_count)
{
    reg_t flags;

    if (!context) {
        return;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    stream_schedule_context_locked(context);
    for (u32 memory_index = 0;
         memory_index < TGPU_MAX_MEMORY_OBJECTS; memory_index++) {
        TgpuKmdMemory *memory = &context->memory[memory_index];

        if (!memory->active || !memory->pool_owned || memory->pool_lease ||
            memory->pool_async_destroy ||
            memory->pool_terminal_status != TGPU_SUCCESS) {
            continue;
        }
        for (u32 point = 0; point < point_count; point++) {
            if (timeline_point_covered_by(&points[point],
                                          &memory->pool_free_point)) {
                memory->pool_host_observed = true;
                break;
            }
        }
    }
    for (u32 pool_index = 0; pool_index < TGPU_MAX_MEM_POOLS;
         pool_index++) {
        TgpuKmdMemPool *pool = &context->mem_pools[pool_index];

        if (!pool->active && !pool->retiring) {
            continue;
        }
        for (u32 memory_index = 0;
             memory_index < TGPU_MAX_MEMORY_OBJECTS &&
             pool->reserved_current > pool->release_threshold;
             memory_index++) {
            TgpuKmdMemory *memory = &context->memory[memory_index];

            if (!memory->active || !memory->pool_owned ||
                memory->pool_lease || memory->pool_async_destroy ||
                memory->pool_index != pool_index ||
                memory->pool_generation != pool->generation ||
                !memory->pool_free_completed ||
                !memory->pool_host_observed || memory->graph_refs ||
                memory->pool_terminal_status != TGPU_SUCCESS) {
                continue;
            }
            if (mem_pool_release_block_locked(
                    context, memory_index) != TGPU_SUCCESS) {
                break;
            }
        }
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
}
static int va_reserve_request(TgpuVaRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t flags;
    int status;
    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    if (context->bind_count) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    status = reservation_create(context, &request->address,
                                request->size, request->alignment,
                                request->flags, &request->reservation);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static int va_free_request(TgpuVaRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t flags;
    int status;
    if (!context || request->flags || request->size || request->alignment ||
        request->address) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        if (context->memory[index].active &&
            context->memory[index].pool_owned &&
            context->memory[index].legacy_reservation ==
                request->reservation) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_NOT_SUPPORTED;
        }
    }
    status = reservation_destroy(context, request->reservation);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static int memory_create_request(TgpuMemoryCreateRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t flags;
    int status;
    if (!context || request->flags) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    status = memory_create_object(context, request->size, true,
                                  &request->memory);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static int memory_destroy_request(TgpuMemoryCreateRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t flags;
    int status;
    if (!context || request->flags || request->size) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    TgpuKmdMemory *memory = get_memory(context, request->memory);
    if (memory && memory->pool_owned) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_NOT_SUPPORTED;
    }
    status = memory_destroy_object(context, request->memory);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static int vm_bind_request(TgpuVmBindRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuVmBindOp operations[TGPU_VM_BIND_MAX_OPS];
    int status;
    if (!context || !request->operation_count ||
        request->operation_count > TGPU_VM_BIND_MAX_OPS ||
        (request->flags & ~TGPU_VM_BIND_ASYNC) || !request->operations ||
        copy_from_user(operations, request->operations,
                       request->operation_count * sizeof(operations[0])) !=
            0) {
        return TGPU_ERROR_INVALID;
    }
    {
        reg_t flags = spin_lock_irqsave(&context->vm_lock);
        for (u32 index = 0; index < TGPU_ASYNC_COPY_SLOTS; index++) {
            if (context->async_copies[index].active &&
                context->async_copies[index].kind ==
                    TGPU_MEMCPY_DEVICE_TO_DEVICE) {
                spin_unlock_irqrestore(&context->vm_lock, flags);
                return TGPU_ERROR_BUSY;
            }
        }
        for (u32 operation = 0; operation < request->operation_count;
             operation++) {
            TgpuVmBindOp *op = &operations[operation];
            if (op->opcode == TGPU_VM_BIND_MAP) {
                TgpuKmdMemory *memory = get_memory(context, op->memory);
                if (memory && memory->pool_owned) {
                    spin_unlock_irqrestore(&context->vm_lock, flags);
                    return TGPU_ERROR_NOT_SUPPORTED;
                }
            }
            for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
                TgpuKmdMemory *memory = &context->memory[index];
                if (memory->active && memory->pool_owned &&
                    op->size && op->va < memory->gpu_va +
                        memory->mapped_size &&
                    memory->gpu_va < op->va + op->size) {
                    spin_unlock_irqrestore(&context->vm_lock, flags);
                    return TGPU_ERROR_NOT_SUPPORTED;
                }
            }
        }
        spin_unlock_irqrestore(&context->vm_lock, flags);
    }
    status = vm_enqueue_bind(context, operations, request->operation_count,
                             request->input_fence,
                             &request->output_fence);
    if (status == TGPU_SUCCESS && !(request->flags & TGPU_VM_BIND_ASYNC)) {
        status = vm_fence_wait(context, request->output_fence);
    }
    return status;
}
static int vm_stats_request(TgpuVmStats *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t flags;
    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    request->vma_count = context->va_space.node_count;
    request->bo_count = 0;
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        if (context->memory[index].active) {
            request->bo_count++;
        }
    }
    request->page_table_pages = context->page_table_pages;
    request->pending_binds = context->bind_count;
    request->bind_submitted = context->bind_submitted;
    request->bind_completed = context->bind_completed;
    request->page_table_publishes = context->page_table_publishes;
    request->range_invalidates = context->range_invalidates;
    request->reserved = 0;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
static int memory_copy(TgpuMemcpyRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *memory = get_memory(context, request->memory);
    u8 *bounce;
    reg_t bounce_flags;
    u64 copied = 0;
    int host_index = -1;
    u16 completion = 0;
    reg_t flags;
    int status;
    if (!memory || !request->size ||
        (request->memory_offset & 3) ||
        request->memory_offset > memory->size ||
        request->size > memory->size - request->memory_offset ||
        (request->kind != TGPU_MEMCPY_HOST_TO_DEVICE &&
         request->kind != TGPU_MEMCPY_DEVICE_TO_HOST)) {
        return TGPU_ERROR_INVALID;
    }
    if (memory->managed) {
        return TGPU_ERROR_NOT_SUPPORTED;
    }
    if (memory->read_only &&
        request->kind == TGPU_MEMCPY_HOST_TO_DEVICE) {
        return TGPU_ERROR_INVALID;
    }
    status = synchronize_context(context);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    u32 found_index = 0;
    TgpuKmdHostMemory *host = find_host_range(
        context, request->user_ptr, request->size, &found_index);
    if (host) {
        host_index = (int)found_index;
        host->inflight++;
        if (host->backing_index) {
            reg_t admission_flags = spin_lock_irqsave(
                &host_admission_lock);
            status = host_access_reserve_locked(
                context, host->backing_index,
                request->kind == TGPU_MEMCPY_DEVICE_TO_HOST,
                (TgpuTimelinePoint){ 0 }, &completion);
            spin_unlock_irqrestore(&host_admission_lock,
                                   admission_flags);
            if (status != TGPU_SUCCESS) {
                host_region_put_locked(context, host_index);
                spin_unlock_irqrestore(&context->vm_lock, flags);
                return status;
            }
        }
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    if (!host) {
        status = host_check_unregistered_alias(
            context->owner, request->user_ptr, request->size,
            request->kind == TGPU_MEMCPY_HOST_TO_DEVICE
                ? PTE_R : PTE_W);
        if (status != TGPU_SUCCESS) return status;
    }
    while (completion &&
           (status = host_completion_ready(completion)) ==
               TGPU_ERROR_NOT_READY) {
        gpu_umd_progress();
        if (task_scheduler_started()) schedule();
    }
    if (completion && status != TGPU_SUCCESS) goto finish_host;
    bounce = dma_bounce[context->device_ordinal];
    bounce_flags = spin_lock_irqsave(
        &dma_bounce_locks[context->device_ordinal]);
    while (copied < request->size) {
        u32 chunk = request->size - copied > TGPU_DMA_BOUNCE_SIZE
                  ? TGPU_DMA_BOUNCE_SIZE
                  : (u32)(request->size - copied);
        u32 dma_size = (chunk + 3) & ~3U;
        u64 device_offset = memory->physical_offset +
                            request->memory_offset + copied;
        if (request->kind == TGPU_MEMCPY_HOST_TO_DEVICE) {
            memset(bounce, 0, dma_size);
            if (copy_from_user(bounce, request->user_ptr + copied,
                               chunk) != 0) {
                status = TGPU_ERROR_INVALID;
                break;
            }
        }
        status = gpu_dma_copy(context->device, (u64)bounce,
                              device_offset, dma_size,
                              request->kind ==
                                  TGPU_MEMCPY_HOST_TO_DEVICE,
                              TGPU_TIMEOUT_DEFAULT);
        if (status != TGPU_SUCCESS) {
            break;
        }
        if (request->kind == TGPU_MEMCPY_DEVICE_TO_HOST &&
            copy_to_user(request->user_ptr + copied, bounce,
                         chunk) != 0) {
            status = TGPU_ERROR_INVALID;
            break;
        }
        copied += chunk;
    }
    spin_unlock_irqrestore(
        &dma_bounce_locks[context->device_ordinal], bounce_flags);
finish_host:
    host_completion_finish(completion, status);
    flags = spin_lock_irqsave(&context->vm_lock);
    host_region_put_locked(context, host_index);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static int async_copy_finalize_through(TgpuKmdContext *context,
                                       u64 seqno, bool copy_to_host)
{
    int first_error = TGPU_SUCCESS;
    bool saw_not_ready = false;
    if (!context) {
        return TGPU_SUCCESS;
    }
    (void)seqno;
    for (u32 index = 0; index < TGPU_ASYNC_COPY_SLOTS; index++) {
        TgpuAsyncCopy completed;
        int status;
        reg_t flags = spin_lock_irqsave(&context->vm_lock);
        TgpuAsyncCopy *copy = &context->async_copies[index];
        if (!copy->active || !copy->submitted ||
            !copy->work_terminal) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            continue;
        }
        /* Even an upstream error cannot release pin/staging before this
         * copy's own fence has completed or a reset has quiesced its DMA. */
        status = copy->fence.seqno
               ? query_optional_fence(&copy->fence)
               : copy->fence.status;
        if (status == TGPU_ERROR_NOT_READY) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            saw_not_ready = true;
            continue;
        }
        if (copy->terminal_status != TGPU_SUCCESS) {
            status = copy->terminal_status;
        }
        completed = *copy;
        memset(copy, 0, sizeof(*copy));
        spin_unlock_irqrestore(&context->vm_lock, flags);
        if (status == TGPU_SUCCESS && copy_to_host &&
            completed.kind == TGPU_MEMCPY_DEVICE_TO_HOST &&
            !completed.direct) {
            const void *source = (u8 *)async_dma_pool.cpu_addr +
                (u64)completed.pool_page * PAGE_SIZE;
            if (completed.height > 1) {
                for (u32 row = 0; row < completed.height; row++) {
                    if (copy_to_user(
                            completed.user_ptr +
                                (u64)row * completed.host_pitch,
                            (const u8 *)source +
                                (u64)row * completed.width,
                            completed.width) != 0) {
                        status = TGPU_ERROR_INVALID;
                        break;
                    }
                }
            } else if (copy_to_user(completed.user_ptr, source,
                                    completed.size) != 0) {
                status = TGPU_ERROR_INVALID;
            }
        }
        if (completed.pool_pages) {
            async_dma_free(completed.pool_page, completed.pool_pages);
        }
        flags = spin_lock_irqsave(&context->vm_lock);
        host_region_put_locked(context, completed.host_region_index);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        if (first_error == TGPU_SUCCESS && status < TGPU_SUCCESS) {
            first_error = status;
        }
    }
    (void)saw_not_ready;
    return first_error;
}
static TgpuAsyncCopy *async_copy_reserve_locked(
    TgpuKmdContext *context, u32 kind, TgpuMemory memory,
    TgpuStream stream, u64 user_ptr, u64 size, u32 width, u32 height,
    u64 host_pitch, u64 host_span, u64 *phys_addr)
{
    TgpuAsyncCopy *copy = NULL;
    TgpuKmdHostMemory *host;
    u32 host_index = 0;

    for (u32 index = 0; index < TGPU_ASYNC_COPY_SLOTS; index++) {
        if (!context->async_copies[index].active) {
            copy = &context->async_copies[index];
            break;
        }
    }
    if (!copy) {
        return NULL;
    }

    memset(copy, 0, sizeof(*copy));
    copy->active = true;
    copy->kind = kind;
    copy->memory = memory;
    copy->stream = stream;
    copy->user_ptr = user_ptr;
    copy->size = size;
    copy->dma_size = (u32)size;
    copy->width = width;
    copy->height = height;
    copy->host_pitch = host_pitch;
    copy->host_region_index = -1;

    host = find_host_range(context, user_ptr, host_span, &host_index);
    if (host) {
        host->inflight++;
        copy->host_region_index = host_index;
        if (host->physically_contiguous) {
            copy->direct = true;
            *phys_addr = host->physical_address + (user_ptr - host->user_ptr);
        }
    }
    return copy;
}
static void async_copy_drop_unsubmitted_locked(TgpuKmdContext *context,
                                               TgpuAsyncCopy *copy)
{
    if (copy && copy->active && !copy->submitted) {
        host_region_put_locked(context, copy->host_region_index);
        memset(copy, 0, sizeof(*copy));
    }
}
static void async_copy_fill_command(GPGPUCommand *command,
                                    const TgpuAsyncCopy *copy,
                                    u64 phys_addr, u64 device_offset,
                                    u32 memory_pitch, u32 context_id)
{
    memset(command, 0, sizeof(*command));
    command->version = GPGPU_CMD_VERSION;
    command->opcode = copy->height > 1 ? GPGPU_CMD_DMA_2D : GPGPU_CMD_DMA;
    command->kernel_addr = phys_addr;
    command->kernel_args = device_offset;
    command->grid_dim[0] = copy->width;
    command->flags = GPGPU_CMD_FLAG_VM | context_id;
    if (copy->height > 1) {
        command->grid_dim[1] = copy->height;
        command->grid_dim[2] = copy->direct
                             ? (u32)copy->host_pitch : copy->width;
        command->block_dim[0] = memory_pitch;
    }
    if (copy->kind == TGPU_MEMCPY_DEVICE_TO_HOST) {
        command->flags |= GPGPU_CMD_FLAG_DMA_FROM_VRAM;
    }
}

typedef struct {
    TgpuKmdContext *context;
    TgpuMemory memory;
    TgpuStream stream;
    u32 kind;
    u64 user_ptr;
    u64 memory_offset;
    u64 staging_size;
    u64 host_span;
    u64 memory_span;
    u64 host_pitch;
    u32 memory_pitch;
    u32 width;
    u32 height;
} TgpuAsyncCopyRequest;

static int memory_copy_enqueue(TgpuAsyncCopyRequest *request,
                               u64 *fence_seqno)
{
    TgpuKmdContext *context = request->context;
    TgpuKmdMemory *memory;
    TgpuStreamQueue *stream_queue;
    TgpuAsyncCopy *copy = NULL;
    GPGPUCommand command;
    void *cpu_addr = NULL;
    u64 phys_addr = 0;
    u32 first_page = 0;
    u32 page_count = 0;
    u64 device_offset;
    u64 ticket = 0;
    reg_t flags;
    reg_t admission_flags;
    int status;
    status = async_copy_finalize_through(context, ~(u64)0, true);
    if (status < TGPU_SUCCESS) {
        return status;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, request->memory);
    stream_queue = get_stream_queue(context, request->stream);
    if (memory && memory->managed) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_NOT_SUPPORTED;
    }
    if (!memory || !stream_queue ||
        (memory->read_only &&
         request->kind == TGPU_MEMCPY_HOST_TO_DEVICE) ||
        request->memory_offset > memory->size ||
        request->memory_span > memory->size - request->memory_offset ||
        memory->physical_offset > ~(u64)0 - request->memory_offset ||
        memory->physical_offset + request->memory_offset >
            ~(u64)0 - request->memory_span) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    copy = async_copy_reserve_locked(
        context, request->kind, request->memory, request->stream,
        request->user_ptr, request->staging_size, request->width,
        request->height, request->host_pitch, request->host_span,
        &phys_addr);
    if (!copy) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    device_offset = memory->physical_offset + request->memory_offset;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    if (copy->host_region_index < 0) {
        status = host_check_unregistered_alias(
            context->owner, request->user_ptr, request->host_span,
            request->kind == TGPU_MEMCPY_HOST_TO_DEVICE
                ? PTE_R : PTE_W);
        if (status != TGPU_SUCCESS) goto abort_slot;
    }
    /* Page allocation and user copies can touch megabytes.  They must not
     * run with vm_lock held and local interrupts masked.  The reserved,
     * non-submitted slot pins the BO lifetime while this syscall prepares
     * its KMD-owned staging range. */
    if (!copy->direct) {
        status = async_dma_alloc((u32)request->staging_size,
                                 &first_page, &page_count,
                                 &phys_addr, &cpu_addr);
        if (status != TGPU_SUCCESS) {
            goto abort_slot;
        }
        memset(cpu_addr, 0, request->staging_size);
        if (request->kind == TGPU_MEMCPY_HOST_TO_DEVICE) {
            for (u32 row = 0; row < request->height; row++) {
                if (copy_from_user(
                        (u8 *)cpu_addr + (u64)row * request->width,
                        request->user_ptr +
                            (u64)row * request->host_pitch,
                        request->width) != 0) {
                    status = TGPU_ERROR_INVALID;
                    goto abort_staging;
                }
            }
        }
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, request->memory);
    stream_queue = get_stream_queue(context, request->stream);
    if (!copy->active || copy->submitted || !memory || !stream_queue ||
        memory->physical_offset + request->memory_offset != device_offset) {
        async_copy_drop_unsubmitted_locked(context, copy);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        status = TGPU_ERROR_STALE;
        goto abort_staging_only;
    }
    copy->pool_page = first_page;
    copy->pool_pages = page_count;
    async_copy_fill_command(&command, copy, phys_addr, device_offset,
                            request->memory_pitch, context->context_id);
    if (stream_queue->count >= TGPU_STREAM_QUEUE_DEPTH) {
        async_copy_drop_unsubmitted_locked(context, copy);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        status = TGPU_ERROR_BUSY;
        goto abort_staging_only;
    }
    admission_flags = spin_lock_irqsave(&host_admission_lock);
    if (copy->host_region_index >= 0) {
        TgpuKmdHostMemory *host =
            &context->host_memory[copy->host_region_index];
        if (host->backing_index) {
            TgpuTimelinePoint point = {
                .stream = request->stream,
                .stream_generation = stream_handle_generation(
                    request->stream),
                .reset_generation = gpu_reset_generation(context->device),
                .ticket = stream_queue->next_ticket + 1U,
            };
            status = host_access_reserve_locked(
                context, host->backing_index,
                request->kind == TGPU_MEMCPY_DEVICE_TO_HOST,
                point, &copy->host_completion);
            if (status != TGPU_SUCCESS) {
                spin_unlock_irqrestore(&host_admission_lock,
                                       admission_flags);
                async_copy_drop_unsubmitted_locked(context, copy);
                spin_unlock_irqrestore(&context->vm_lock, flags);
                goto abort_staging_only;
            }
        }
    }
    context->defer_stream_schedule = true;
    status = stream_enqueue_command_locked(
        context, request->stream, &command,
        (int)(copy - context->async_copies), &ticket, 0);
    context->defer_stream_schedule = false;
    if (status != TGPU_SUCCESS) {
        host_access_cancel(copy->host_completion);
        spin_unlock_irqrestore(&host_admission_lock, admission_flags);
        async_copy_drop_unsubmitted_locked(context, copy);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        goto abort_staging_only;
    }
    TgpuStreamWork *work = &stream_queue->work[
        (stream_queue->head + stream_queue->count - 1U) %
        TGPU_STREAM_QUEUE_DEPTH];
    work->host_wait_completion = copy->host_completion;
    work->host_finish_completion = copy->host_completion;
    copy->ticket = ticket;
    copy->host_completion = 0; /* accepted work now owns the producer ref */
    spin_unlock_irqrestore(&host_admission_lock, admission_flags);
    stream_schedule_context_locked(context);
    /* A software-queued copy may not own a hardware seqno yet.  Never
     * report the previous work item's fence as if it belonged to this copy.
     * The public completion contract is the stream timeline; this field is
     * diagnostics-only and remains zero until this ticket is published. */
    *fence_seqno = stream_queue->submitted_ticket >= ticket
                 ? stream_queue->last_fence.seqno : 0;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
abort_staging:
    async_dma_free(first_page, page_count);
abort_slot:
    flags = spin_lock_irqsave(&context->vm_lock);
    async_copy_drop_unsubmitted_locked(context, copy);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
abort_staging_only:
    async_dma_free(first_page, page_count);
    return status;
}

static bool graph_gpuva_range_locked(const TgpuKmdContext *context,
                                     TgpuMemory memory, u64 address,
                                     u64 size, u32 permissions);

static bool d2d_physical_overlap_locked(const TgpuKmdContext *context,
                                        u64 source, u64 target, u64 size)
{
    u64 source_end = source + size;
    u64 target_end = target + size;

    while (source < source_end) {
        const TgpuVma *src = gpuva_lookup(&context->va_space, source);
        u64 src_bytes = src->end - source < source_end - source
                      ? src->end - source : source_end - source;
        u64 src_phys = src->physical + source - src->start;
        u64 dst_va = target;

        while (dst_va < target_end) {
            const TgpuVma *dst = gpuva_lookup(&context->va_space, dst_va);
            u64 dst_bytes = dst->end - dst_va < target_end - dst_va
                          ? dst->end - dst_va : target_end - dst_va;
            u64 dst_phys = dst->physical + dst_va - dst->start;

            if (src_phys < dst_phys + dst_bytes &&
                dst_phys < src_phys + src_bytes) {
                return true;
            }
            dst_va += dst_bytes;
        }
        source += src_bytes;
    }
    return false;
}

static int memory_copy_d2d_async(TgpuMemcpyD2DAsyncRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *source;
    TgpuKmdMemory *target;
    TgpuAsyncCopy *copy = NULL;
    TgpuStreamQueue *queue;
    GPGPUCommand command = { 0 };
    reg_t flags;
    u64 ticket;
    int status;

    if (!context || request->reserved || !request->size ||
        request->size > GPGPU_DMA_MAX_BYTES ||
        request->source_va > 0xffffffffULL ||
        request->target_va > 0xffffffffULL ||
        request->source_va + request->size > (1ULL << 32) ||
        request->target_va + request->size > (1ULL << 32)) {
        return TGPU_ERROR_INVALID;
    }
    status = async_copy_finalize_through(context, ~(u64)0, true);
    if (status < TGPU_SUCCESS) {
        return status;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    source = get_memory(context, request->source_memory);
    target = get_memory(context, request->target_memory);
    queue = get_stream_queue(context, request->stream);
    if (!source || !target || !queue || source->managed || target->managed ||
        target->read_only ||
        !graph_gpuva_range_locked(context, request->source_memory,
                                  request->source_va, request->size,
                                  TGPU_VM_READ) ||
        !graph_gpuva_range_locked(context, request->target_memory,
                                  request->target_va, request->size,
                                  TGPU_VM_WRITE) ||
        d2d_physical_overlap_locked(context, request->source_va,
                                    request->target_va, request->size)) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    if (context->bind_count) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    for (u32 index = 0; index < TGPU_ASYNC_COPY_SLOTS; index++) {
        if (!context->async_copies[index].active) {
            copy = &context->async_copies[index];
            break;
        }
    }
    if (!copy) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    *copy = (TgpuAsyncCopy) {
        .active = true,
        .direct = true,
        .kind = TGPU_MEMCPY_DEVICE_TO_DEVICE,
        .memory = request->source_memory,
        .target_memory = request->target_memory,
        .stream = request->stream,
        .source_va = request->source_va,
        .target_va = request->target_va,
        .host_region_index = -1,
    };
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_D2D;
    command.kernel_addr = request->source_va;
    command.kernel_args = request->target_va;
    command.grid_dim[0] = request->size;
    command.flags = GPGPU_CMD_FLAG_VM | context->context_id;
    copy->ticket = queue->next_ticket + 1U;
    status = stream_enqueue_command_locked(
        context, request->stream, &command,
        (int)(copy - context->async_copies), &ticket, 0);
    if (status == TGPU_SUCCESS) {
        copy->ticket = ticket;
        request->fence_seqno = queue->submitted_ticket >= ticket
                             ? queue->last_fence.seqno : 0;
    } else {
        memset(copy, 0, sizeof(*copy));
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}

static int memory_copy_async(TgpuMemcpyAsyncRequest *request)
{
    TgpuAsyncCopyRequest copy = {
        .context = get_context(request->context),
        .memory = request->memory,
        .stream = request->stream,
        .kind = request->kind,
        .user_ptr = request->user_ptr,
        .memory_offset = request->memory_offset,
        .staging_size = request->size,
        .host_span = request->size,
        .memory_span = request->size,
        .host_pitch = request->size,
        .width = request->size,
        .height = 1,
    };

    if (!copy.context || request->reserved || !request->user_ptr ||
        !request->size || request->size > GPGPU_DMA_MAX_BYTES ||
        (request->kind != TGPU_MEMCPY_HOST_TO_DEVICE &&
         request->kind != TGPU_MEMCPY_DEVICE_TO_HOST)) {
        return TGPU_ERROR_INVALID;
    }
    return memory_copy_enqueue(&copy, &request->fence_seqno);
}
static int rectangle_span(u64 pitch, u64 width, u64 height, u64 *span)
{
    u64 rows;
    if (!span || !width || !height || width > pitch) {
        return TGPU_ERROR_INVALID;
    }
    rows = height - 1;
    if (rows && pitch > (~(u64)0 - width) / rows) {
        return TGPU_ERROR_INVALID;
    }
    *span = rows * pitch + width;
    return TGPU_SUCCESS;
}
static int memory_copy_2d_async(TgpuMemcpy2DAsyncRequest *request)
{
    TgpuAsyncCopyRequest copy = {
        .context = get_context(request->context),
        .memory = request->memory,
        .stream = request->stream,
        .kind = request->kind,
        .user_ptr = request->user_ptr,
        .memory_offset = request->memory_offset,
        .host_pitch = request->host_pitch,
        .memory_pitch = request->memory_pitch,
        .width = request->width,
        .height = request->height,
    };
    u64 host_span;
    u64 memory_span;

    if (!copy.context || request->reserved || !request->user_ptr ||
        request->width > ~(u32)0 || request->height > ~(u32)0 ||
        request->memory_pitch > ~(u32)0 ||
        request->host_pitch > ~(u32)0 ||
        (request->kind != TGPU_MEMCPY_HOST_TO_DEVICE &&
         request->kind != TGPU_MEMCPY_DEVICE_TO_HOST) ||
        rectangle_span(request->host_pitch, request->width,
                       request->height, &host_span) != TGPU_SUCCESS ||
        rectangle_span(request->memory_pitch, request->width,
                       request->height, &memory_span) != TGPU_SUCCESS ||
        request->width > GPGPU_DMA_MAX_BYTES / request->height) {
        return TGPU_ERROR_INVALID;
    }
    copy.staging_size = request->width * request->height;
    copy.host_span = host_span;
    copy.memory_span = memory_span;
    return memory_copy_enqueue(&copy, &request->fence_seqno);
}
static int stream_create_common(TgpuKmdContext *context, u32 flags,
                                int priority, TgpuStream *handle)
{
    if (!context || !handle || (flags & ~TGPU_STREAM_FLAG_MASK)) {
        return TGPU_ERROR_INVALID;
    }
    if (priority < TGPU_STREAM_PRIORITY_GREATEST) {
        priority = TGPU_STREAM_PRIORITY_GREATEST;
    } else if (priority > TGPU_STREAM_PRIORITY_LEAST) {
        priority = TGPU_STREAM_PRIORITY_LEAST;
    }
    stream_reap_retired(context);
    reg_t lock_flags = spin_lock_irqsave(&context->vm_lock);
    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        TgpuKmdStream *stream = &context->streams[index];
        if (!stream->active && !stream->retiring) {
            stream->generation = allocate_object_generation();
            memset(&stream->queue, 0, sizeof(stream->queue));
            stream->flags = flags;
            stream->priority = priority;
            stream->active = true;
            *handle = make_handle(index, stream->generation);
            spin_unlock_irqrestore(&context->vm_lock, lock_flags);
            return TGPU_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&context->vm_lock, lock_flags);
    return TGPU_ERROR_NO_MEMORY;
}
static int stream_create(TgpuStreamRequest *request)
{
    return stream_create_common(get_context(request->context), 0,
                                TGPU_STREAM_PRIORITY_LEAST,
                                &request->stream);
}
static int stream_create_config(TgpuStreamConfigRequest *request)
{
    if (request->reserved || request->stream || request->least_priority ||
        request->greatest_priority) {
        return TGPU_ERROR_INVALID;
    }
    return stream_create_common(get_context(request->context),
                                request->flags, request->priority,
                                &request->stream);
}
static int stream_query_or_wait(TgpuStreamRequest *request, bool wait)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuTimelinePoint point;
    TgpuTimelinePoint observed[TGPU_DEVICE_SYNC_MAX_FENCES + 1U];
    u32 observed_count = 0;
    TgpuStreamQueue *queue;
    GpuFence fence = { 0 };
    reg_t flags;
    int status;
    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    queue = get_stream_queue(context, request->stream);
    if (!queue) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    point = stream_queue_point(context, request->stream, queue);
    observed[observed_count++] = point;
    for (u32 index = 0; index < queue->pending_dependency_count; index++) {
        observed[observed_count++] = queue->pending_dependencies[index];
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    status = wait ? timeline_point_wait(context, &point, &fence)
                  : timeline_point_query(context, &point, &fence);
    if (status == TGPU_SUCCESS) {
        status = async_copy_finalize_through(context, fence.seqno, true);
    } else if (status < TGPU_SUCCESS) {
        async_copy_finalize_through(context, fence.seqno, false);
    }
    if (wait && status == TGPU_SUCCESS) {
        mem_pool_host_synchronize(context, observed, observed_count);
    }
    return status;
}
static int stream_query(TgpuStreamRequest *request)
{
    return stream_query_or_wait(request, false);
}
static int stream_synchronize(TgpuStreamRequest *request)
{
    return stream_query_or_wait(request, true);
}
static int stream_destroy(TgpuStreamRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    u32 index;
    u32 generation;
    reg_t flags;
    if (!context || request->stream == TGPU_STREAM_DEFAULT ||
        decode_handle(request->stream, TGPU_MAX_STREAMS,
                      &index, &generation) != 0) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    if (!context->streams[index].active ||
        context->streams[index].retiring ||
        context->streams[index].generation != generation) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    /* Invalidate the public handle now; retain the slot and its entire FIFO
     * until stream_reap_retired() observes a terminal timeline state. */
    context->streams[index].active = false;
    context->streams[index].retiring = true;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    stream_reap_retired(context);
    return TGPU_SUCCESS;
}
static int stream_get_flags(TgpuStreamConfigRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t lock_flags;
    if (!context || request->reserved || request->flags || request->priority ||
        request->least_priority || request->greatest_priority) {
        return TGPU_ERROR_INVALID;
    }
    lock_flags = spin_lock_irqsave(&context->vm_lock);
    if (request->stream == TGPU_STREAM_DEFAULT) {
        request->flags = 0;
    } else {
        TgpuKmdStream *stream = get_stream(context, request->stream);
        if (!stream) {
            spin_unlock_irqrestore(&context->vm_lock, lock_flags);
            return TGPU_ERROR_INVALID;
        }
        request->flags = stream->flags;
    }
    spin_unlock_irqrestore(&context->vm_lock, lock_flags);
    return TGPU_SUCCESS;
}
static int stream_get_priority(TgpuStreamConfigRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t lock_flags;
    if (!context || request->reserved || request->flags ||
        request->priority ||
        request->least_priority || request->greatest_priority) {
        return TGPU_ERROR_INVALID;
    }
    lock_flags = spin_lock_irqsave(&context->vm_lock);
    if (request->stream == TGPU_STREAM_DEFAULT) {
        request->priority = TGPU_STREAM_PRIORITY_LEAST;
    } else {
        TgpuKmdStream *stream = get_stream(context, request->stream);
        if (!stream) {
            spin_unlock_irqrestore(&context->vm_lock, lock_flags);
            return TGPU_ERROR_INVALID;
        }
        request->priority = stream->priority;
    }
    spin_unlock_irqrestore(&context->vm_lock, lock_flags);
    return TGPU_SUCCESS;
}
static int stream_priority_range(TgpuStreamConfigRequest *request)
{
    if (!get_context(request->context) || request->stream ||
        request->flags || request->priority || request->least_priority ||
        request->greatest_priority || request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    request->least_priority = TGPU_STREAM_PRIORITY_LEAST;
    request->greatest_priority = TGPU_STREAM_PRIORITY_GREATEST;
    return TGPU_SUCCESS;
}
static int timeline_dependency_merge(TgpuTimelinePoint *points, u32 *count,
                                     const TgpuTimelinePoint *point)
{
    if (!point || !point->ticket) {
        return TGPU_SUCCESS;
    }
    for (u32 index = 0; index < *count; index++) {
        if (points[index].stream == point->stream &&
            points[index].stream_generation == point->stream_generation) {
            if (point->ticket > points[index].ticket) {
                points[index] = *point;
            }
            return TGPU_SUCCESS;
        }
    }
    if (*count >= TGPU_DEVICE_SYNC_MAX_FENCES) {
        return TGPU_ERROR_BUSY;
    }
    points[(*count)++] = *point;
    return TGPU_SUCCESS;
}
static int stream_wait_event(TgpuStreamWaitEventRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *event;
    TgpuStreamQueue *queue;
    reg_t lock_flags;
    if (!context || request->flags || request->reserved) {
        return TGPU_ERROR_INVALID;
    }
    lock_flags = spin_lock_irqsave(&context->vm_lock);
    event = get_event(context, request->event);
    queue = get_stream_queue(context, request->stream);
    if (!event || !queue) {
        spin_unlock_irqrestore(&context->vm_lock, lock_flags);
        return TGPU_ERROR_INVALID;
    }
    if (event->status != TGPU_SUCCESS) {
        spin_unlock_irqrestore(&context->vm_lock, lock_flags);
        return event->status;
    }
    if (event->point.ticket &&
        event->point.reset_generation != gpu_reset_generation(context->device)) {
        spin_unlock_irqrestore(&context->vm_lock, lock_flags);
        return TGPU_ERROR_STALE;
    }
    if (timeline_dependency_merge(queue->pending_dependencies,
                                  &queue->pending_dependency_count,
                                  &event->point) != TGPU_SUCCESS) {
        spin_unlock_irqrestore(&context->vm_lock, lock_flags);
        return TGPU_ERROR_BUSY;
    }
    for (u32 index = 0; index < event->dependency_count; index++) {
        if (timeline_dependency_merge(queue->pending_dependencies,
                &queue->pending_dependency_count,
                &event->dependencies[index]) != TGPU_SUCCESS) {
            spin_unlock_irqrestore(&context->vm_lock, lock_flags);
            return TGPU_ERROR_BUSY;
        }
    }
    stream_schedule_context_locked(context);
    spin_unlock_irqrestore(&context->vm_lock, lock_flags);
    return TGPU_SUCCESS;
}
static int kernel_offset(GpuDevice *device, u32 kernel_id, u64 *offset)
{
    const GpuKernelBlob *blob;
    size_t size;
    u32 ordinal = gpu_device_ordinal(device);
    if (kernel_id >= GPU_KERNEL_COUNT || !offset) {
        return TGPU_ERROR_INVALID;
    }
    if (!kernel_uploaded[ordinal][kernel_id]) {
        blob = gpu_kernel_blob((GpuKernelId)kernel_id);
        if (!blob || blob->end <= blob->start) {
            return TGPU_ERROR_INVALID;
        }
        size = (size_t)blob->end - (size_t)blob->start;
        kernel_offsets[ordinal][kernel_id] = vram_alloc_ctrl(device, size);
        if (kernel_offsets[ordinal][kernel_id] == VRAM_ALLOC_FAIL) {
            return TGPU_ERROR_NO_MEMORY;
        }
        gpu_upload(device, kernel_offsets[ordinal][kernel_id],
                   blob->start, size);
        kernel_uploaded[ordinal][kernel_id] = true;
    }
    *offset = kernel_offsets[ordinal][kernel_id];
    return TGPU_SUCCESS;
}
static int kernel_launch(TgpuLaunchRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *args = get_memory(context, request->args_memory);
    TgpuStreamQueue *stream_queue =
        get_stream_queue(context, request->stream);
    GPGPUCommand command;
    u64 offset;
    int status;
    reg_t flags;
    if (!args || !stream_queue || (request->args_offset & 3) ||
        request->args_offset >= args->size ||
        sizeof(u32) > args->size - request->args_offset) {
        return TGPU_ERROR_INVALID;
    }
    status = kernel_offset(context->device, request->kernel_id, &offset);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    args = get_memory(context, request->args_memory);
    stream_queue = get_stream_queue(context, request->stream);
    if (!args || !stream_queue) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_STALE;
    }
    /* EXEC must explicitly depend on the VM_BIND output fence.  The compact
     * RVOS UAPI enforces this by rejecting submit while a bind is pending. */
    if (context->bind_count ||
        context->bind_acknowledged != context->bind_submitted) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_NOT_READY;
    }
    if (context->managed_object_count &&
        (request->shared_memory & GPGPU_FAST_KERNEL_MASK) ==
            GPGPU_FAST_KERNEL_MAGIC) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_NOT_SUPPORTED;
    }
    status = managed_begin_lease_locked(context);
    if (status != TGPU_SUCCESS) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    if (!context->kernel_mapped[request->kernel_id]) {
        status = vm_map_identity_page(context, offset,
                                      GPGPU_VM_PTE_READ |
                                      GPGPU_VM_PTE_EXEC);
        if (status != TGPU_SUCCESS) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return status;
        }
        context->kernel_mapped[request->kernel_id] = true;
    }
    memset(&command, 0, sizeof(command));
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.kernel_addr = offset;
    command.kernel_args = args->gpu_va + request->args_offset;
    command.flags = GPGPU_CMD_FLAG_VM | context->context_id;
    command.shared_mem_size = request->shared_memory;
    for (u32 index = 0; index < 3; index++) {
        command.grid_dim[index] = request->grid[index];
        command.block_dim[index] = request->block[index];
    }
    status = stream_enqueue_command_locked(
        context, request->stream, &command, -1, NULL, 0);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
int gpu_umd_vm_restore(GpuDevice *device)
{
    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        if (contexts[index].active && contexts[index].resources_active &&
            contexts[index].device == device) {
            TgpuKmdContext *context = &contexts[index];
            u32 reset_generation = gpu_reset_generation(context->device);
            int cpu_map_status = TGPU_SUCCESS;
            reg_t flags = spin_lock_irqsave(&context->vm_lock);

            if (context->managed_reset_generation != reset_generation) {
                for (u32 memory_index = 0;
                     memory_index < TGPU_MAX_MEMORY_OBJECTS;
                     memory_index++) {
                    TgpuKmdMemory *memory =
                        &context->memory[memory_index];

                    if (!memory->active || !memory->managed) {
                        continue;
                    }
                    for (u32 block_index = 0;
                         block_index < memory->managed_block_count;
                         block_index++) {
                        TgpuManagedBlock *block =
                            &context->managed_blocks[
                                memory->managed_first_block + block_index];
                        u64 va = memory->gpu_va +
                            (u64)block_index * TGPU_MANAGED_BLOCK_SIZE;
                        u64 vram = memory->physical_offset +
                            (u64)block_index * TGPU_MANAGED_BLOCK_SIZE;

                        managed_write_pte(
                            context, va, vram | GPGPU_VM_PTE_MANAGED);
                        if (block->residency ==
                                TGPU_MANAGED_CPU_RESIDENT) {
                            if (host_range_unmapped(
                                    &context->owner->pagetable, va,
                                    TGPU_MANAGED_BLOCK_SIZE) ==
                                TGPU_SUCCESS) {
                                if (managed_map_cpu_block(
                                        context, va, &block->ram) !=
                                    TGPU_SUCCESS)
                                    cpu_map_status = TGPU_ERROR_EXECUTION;
                            }
                        } else {
                            block->residency = TGPU_MANAGED_POISONED;
                            memory->managed_failures++;
                        }
                    }
                }
                context->managed_lease = false;
                context->managed_reset_generation = reset_generation;
                context->residency_generation =
                    next_generation(context->residency_generation);
            }
            spin_unlock_irqrestore(&context->vm_lock, flags);
            if (cpu_map_status != TGPU_SUCCESS)
                return -1;
            if (gpu_vm_context_program(context->device,
                                       contexts[index].context_id,
                                       contexts[index].vm_root,
                                       contexts[index].vm_generation,
                                       true) != 0)
                return -1;
        }
    }
    return 0;
}
static int event_create_with_flags(TgpuEventCreateRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t flags;
    if (!context || request->event ||
        (request->flags & ~TGPU_EVENT_FLAG_MASK)) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    for (u32 index = 0; index < TGPU_MAX_EVENTS; index++) {
        TgpuKmdEvent *event = &context->events[index];
        if (!event->active) {
            event->generation = allocate_object_generation();
            event->flags = request->flags;
            event->record_generation = 0;
            event->recorded = false;
            event->timestamp_valid = false;
            event->timestamp_ns = 0;
            memset(&event->point, 0, sizeof(event->point));
            event->status = TGPU_SUCCESS;
            event->dependency_count = 0;
            event->active = true;
            request->event = make_handle(index, event->generation);
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_ERROR_NO_MEMORY;
}
static int event_create(TgpuEventRequest *request)
{
    TgpuEventCreateRequest create = {
        .version = request->version,
        .context = request->context,
        .flags = TGPU_EVENT_DEFAULT,
    };
    int status;
    if (request->event || request->stream) {
        return TGPU_ERROR_INVALID;
    }
    status = event_create_with_flags(&create);
    if (status == TGPU_SUCCESS) {
        request->event = create.event;
    }
    return status;
}
static int event_destroy(TgpuEventRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *event;
    reg_t flags;
    if (!context || request->stream) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    event = get_event(context, request->event);
    if (!event) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    if (event->graph_refs) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    event->active = false;
    event->recorded = false;
    event->timestamp_valid = false;
    event->timestamp_ns = 0;
    memset(&event->point, 0, sizeof(event->point));
    event->dependency_count = 0;
    event->status = TGPU_SUCCESS;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
static int event_record(TgpuEventRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *event;
    TgpuStreamQueue *queue;
    reg_t flags;
    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    event = get_event(context, request->event);
    queue = get_stream_queue(context, request->stream);
    if (!event || !queue) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    (void)queue;
    int status = stream_enqueue_event_locked(
        context, request->stream, request->event, event, 0);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}
static int event_query_or_wait(TgpuEventRequest *request, bool wait)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *event;
    TgpuTimelinePoint point;
    TgpuTimelinePoint dependencies[TGPU_DEVICE_SYNC_MAX_FENCES];
    u32 dependency_count = 0;
    GpuFence fence = { 0 };
    reg_t flags;
    int status;
    if (!context || request->stream) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    event = get_event(context, request->event);
    if (!event) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    point = event->point;
    dependency_count = event->dependency_count;
    for (u32 index = 0; index < dependency_count; index++) {
        dependencies[index] = event->dependencies[index];
    }
    status = event->status;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    if (status == TGPU_SUCCESS && point.ticket) {
        status = wait ? timeline_point_wait(context, &point, &fence)
                      : timeline_point_query(context, &point, &fence);
    }
    if (status == TGPU_SUCCESS) {
        status = async_copy_finalize_through(context, fence.seqno, true);
    } else if (status < TGPU_SUCCESS) {
        async_copy_finalize_through(context, fence.seqno, false);
    }
    if (wait && status == TGPU_SUCCESS) {
        TgpuTimelinePoint observed[TGPU_DEVICE_SYNC_MAX_FENCES];
        u32 observed_count = 0;

        (void)timeline_dependency_merge(observed, &observed_count, &point);
        for (u32 index = 0; index < dependency_count; index++) {
            (void)timeline_dependency_merge(observed, &observed_count,
                                            &dependencies[index]);
        }
        mem_pool_host_synchronize(context, observed, observed_count);
    }
    return status;
}
static int event_query(TgpuEventRequest *request)
{
    return event_query_or_wait(request, false);
}
static int event_synchronize(TgpuEventRequest *request)
{
    return event_query_or_wait(request, true);
}
static int event_elapsed_time(TgpuEventElapsedTimeRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *start;
    TgpuKmdEvent *stop;
    TgpuTimelinePoint start_point;
    TgpuTimelinePoint stop_point;
    u32 start_record_generation;
    u32 stop_record_generation;
    reg_t flags;
    int status;
    if (!context || request->elapsed_ns) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    start = get_event(context, request->start);
    stop = get_event(context, request->stop);
    if (!start || !stop || !start->recorded || !stop->recorded ||
        (start->flags & TGPU_EVENT_DISABLE_TIMING) ||
        (stop->flags & TGPU_EVENT_DISABLE_TIMING)) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    start_point = start->point;
    stop_point = stop->point;
    start_record_generation = start->record_generation;
    stop_record_generation = stop->record_generation;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    status = timeline_point_query(context, &stop_point, NULL);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    status = timeline_point_query(context, &start_point, NULL);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    start = get_event(context, request->start);
    stop = get_event(context, request->stop);
    if (!start || !stop ||
        start->record_generation != start_record_generation ||
        stop->record_generation != stop_record_generation ||
        !start->timestamp_valid || !stop->timestamp_valid ||
        stop->timestamp_ns < start->timestamp_ns) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    request->elapsed_ns = stop->timestamp_ns - start->timestamp_ns;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
static bool graph_dimensions_valid(const u32 dimensions[3], u64 limit)
{
    u64 product = 1;
    for (u32 index = 0; index < 3; index++) {
        if (!dimensions[index] || product > limit / dimensions[index]) {
            return false;
        }
        product *= dimensions[index];
    }
    return true;
}
static int transport_endpoint_snapshot(TgpuTransportEndpointRequest *request)
{
    TgpuKmdContext *context = get_context_identity(request->context);

    if (!context || request->device || request->reset_generation ||
        request->resource_epoch || request->resources_active) {
        return TGPU_ERROR_INVALID;
    }
    request->device = context->device_ordinal;
    request->reset_generation = gpu_reset_generation(context->device);
    request->resource_epoch = context->resource_epoch;
    request->resources_active = context->resources_active;
    return TGPU_SUCCESS;
}
static int transport_window_validate(TgpuTransportWindowRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *memory;
    const TgpuVma *vma;
    reg_t flags;
    bool valid;
    u64 physical;
    u64 offset;
    u64 cursor;

    if (!context || !request->size || request->memory_offset ||
        (request->permissions != TGPU_VM_READ &&
         request->permissions != TGPU_VM_WRITE)) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, request->memory);
    valid = memory && !memory->managed &&
            (request->permissions != TGPU_VM_WRITE ||
             !memory->read_only) &&
            graph_gpuva_range_locked(context, request->memory,
                                     request->gpu_va, request->size,
                                     request->permissions);
    if (valid) {
        vma = gpuva_lookup(&context->va_space, request->gpu_va);
        physical = vma->physical + request->gpu_va - vma->start;
        valid = physical >= memory->physical_offset;
        offset = valid ? physical - memory->physical_offset : 0;
        valid = valid && offset <= memory->size &&
                request->size <= memory->size - offset;
        for (cursor = request->gpu_va;
             valid && cursor < request->gpu_va + request->size;) {
            vma = gpuva_lookup(&context->va_space, cursor);
            valid = vma->physical + cursor - vma->start ==
                    physical + cursor - request->gpu_va;
            cursor = vma->end < request->gpu_va + request->size
                   ? vma->end : request->gpu_va + request->size;
        }
        if (valid) {
            request->memory_offset = offset;
        }
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return valid ? TGPU_SUCCESS : TGPU_ERROR_INVALID;
}
static bool graph_gpuva_range_locked(const TgpuKmdContext *context,
                                     TgpuMemory memory, u64 address,
                                     u64 size, u32 permissions)
{
    u64 end;
    if (!context || !memory || !size || address > ~(u64)0 - size) {
        return false;
    }
    end = address + size;
    while (address < end) {
        const TgpuVma *vma = gpuva_lookup(&context->va_space, address);
        if (!vma || vma->memory != memory ||
            (vma->permissions & permissions) != permissions ||
            vma->end <= address) {
            return false;
        }
        address = vma->end < end ? vma->end : end;
    }
    return true;
}
static void graph_node_reference_locked(TgpuKmdContext *context,
                                        const TgpuGraphNode *node,
                                        bool acquire)
{
    if (node->type == TGPU_GRAPH_NODE_KERNEL) {
        TgpuKmdMemory *memory = get_memory(
            context, node->payload.kernel.args_memory);
        if (acquire) {
            memory->graph_refs++;
        } else {
            memory->graph_refs--;
        }
        /* Kernel arguments may contain managed VAs that the compact ABI
         * cannot introspect.  Conservatively pin every managed object for
         * the executable lifetime; residency changes do not stale it. */
        for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
            TgpuKmdMemory *managed = &context->memory[index];

            if (!managed->active || !managed->managed ||
                managed == memory) {
                continue;
            }
            if (acquire) {
                managed->graph_refs++;
            } else {
                managed->graph_refs--;
            }
        }
        return;
    }
    if (node->type == TGPU_GRAPH_NODE_MEMCPY) {
        TgpuKmdMemory *memory = get_memory(
            context, node->payload.memcpy.memory);
        TgpuKmdHostMemory *host = find_host_range(
            context, node->payload.memcpy.user_ptr,
            node->payload.memcpy.size, NULL);
        if (acquire) {
            memory->graph_refs++;
            host->graph_refs++;
        } else {
            memory->graph_refs--;
            host->graph_refs--;
        }
        return;
    }
    TgpuKmdEvent *event = get_event(
        context, node->payload.event.event);
    if (acquire) {
        event->graph_refs++;
    } else {
        event->graph_refs--;
    }
}
/* Compile one immutable graph node while the context VM lock is held.
 * Instantiate resolves opaque BO/host/event handles, validates ranges and
 * permissions, uploads/maps kernel code, and produces the exact 64-byte
 * descriptor later copied into a DMA-visible IB.  Launch therefore does not
 * repeat address/range/kernel validation; it only acquires per-launch stream
 * tickets and async-copy lifetime records. */
static int graph_compile_node_locked(TgpuKmdContext *context,
                                     const TgpuGraphNode *node,
                                     GPGPUCommand *command)
{
    TgpuKmdMemory *memory;
    if (!context || !node || !command) {
        return TGPU_ERROR_INVALID;
    }
    if (node->flags ||
        (node->type != TGPU_GRAPH_NODE_KERNEL &&
         node->type != TGPU_GRAPH_NODE_MEMCPY &&
         node->type != TGPU_GRAPH_NODE_EVENT_RECORD)) {
        return TGPU_ERROR_INVALID;
    }
    memset(command, 0, sizeof(*command));
    command->version = GPGPU_CMD_VERSION;
    command->flags = GPGPU_CMD_FLAG_VM | context->context_id;
    if (node->type == TGPU_GRAPH_NODE_KERNEL) {
        u64 kernel_address;
        int status;
        memory = get_memory(context, node->payload.kernel.args_memory);
        if (context->managed_object_count &&
            (node->payload.kernel.shared_memory & GPGPU_FAST_KERNEL_MASK) ==
                GPGPU_FAST_KERNEL_MAGIC) {
            return TGPU_ERROR_NOT_SUPPORTED;
        }
        if (node->payload.kernel.reserved ||
            (((node->payload.kernel.shared_memory &
               GPGPU_FAST_KERNEL_MASK) != GPGPU_FAST_KERNEL_MAGIC) &&
             node->payload.kernel.shared_memory > GPGPU_MAX_SHARED_MEM) ||
            !memory || (node->payload.kernel.args_offset & 3) ||
            node->payload.kernel.args_offset >= memory->size ||
            sizeof(u32) > memory->size -
                          node->payload.kernel.args_offset ||
            !graph_dimensions_valid(node->payload.kernel.grid,
                                    GPGPU_MAX_GRID_BLOCKS) ||
            !graph_dimensions_valid(node->payload.kernel.block,
                                    GPGPU_MAX_THREADS_PER_BLOCK) ||
            context->bind_count ||
            context->bind_acknowledged != context->bind_submitted) {
            return TGPU_ERROR_INVALID;
        }
        if (!graph_gpuva_range_locked(
                context, node->payload.kernel.args_memory,
                memory->gpu_va + node->payload.kernel.args_offset,
                sizeof(u32), TGPU_VM_READ)) {
            return TGPU_ERROR_INVALID;
        }
        status = kernel_offset(context->device,
                               node->payload.kernel.kernel_id,
                               &kernel_address);
        if (status != TGPU_SUCCESS) {
            return status;
        }
        if (!context->kernel_mapped[node->payload.kernel.kernel_id]) {
            status = vm_map_identity_page(context, kernel_address,
                                          GPGPU_VM_PTE_READ |
                                          GPGPU_VM_PTE_EXEC);
            if (status != TGPU_SUCCESS) {
                return status;
            }
            context->kernel_mapped[node->payload.kernel.kernel_id] = true;
        }
        command->opcode = GPGPU_CMD_DISPATCH;
        command->kernel_addr = kernel_address;
        command->kernel_args = memory->gpu_va +
                               node->payload.kernel.args_offset;
        memcpy(command->grid_dim, node->payload.kernel.grid,
               sizeof(command->grid_dim));
        memcpy(command->block_dim, node->payload.kernel.block,
               sizeof(command->block_dim));
        command->shared_mem_size = node->payload.kernel.shared_memory;
        return TGPU_SUCCESS;
    }
    if (node->type == TGPU_GRAPH_NODE_MEMCPY) {
        TgpuKmdHostMemory *host;
        u64 host_offset;
        if (node->payload.memcpy.reserved[0] ||
            node->payload.memcpy.reserved[1] ||
            !node->payload.memcpy.size ||
            !node->payload.memcpy.user_ptr ||
            (node->payload.memcpy.kind != TGPU_MEMCPY_HOST_TO_DEVICE &&
             node->payload.memcpy.kind != TGPU_MEMCPY_DEVICE_TO_HOST)) {
            return TGPU_ERROR_INVALID;
        }
        memory = get_memory(context, node->payload.memcpy.memory);
        if (memory && memory->managed) {
            return TGPU_ERROR_NOT_SUPPORTED;
        }
        host = find_host_range(context, node->payload.memcpy.user_ptr,
                               node->payload.memcpy.size, NULL);
        if (!memory || !host || !host->physically_contiguous ||
            (memory->read_only && node->payload.memcpy.kind ==
                                  TGPU_MEMCPY_HOST_TO_DEVICE) ||
            node->payload.memcpy.memory_offset > memory->size ||
            node->payload.memcpy.size >
                memory->size - node->payload.memcpy.memory_offset ||
            node->payload.memcpy.size > GPGPU_DMA_MAX_BYTES) {
            return host && !host->physically_contiguous
                 ? TGPU_ERROR_NOT_SUPPORTED : TGPU_ERROR_INVALID;
        }
        if (!graph_gpuva_range_locked(
                context, node->payload.memcpy.memory,
                memory->gpu_va + node->payload.memcpy.memory_offset,
                node->payload.memcpy.size,
                node->payload.memcpy.kind == TGPU_MEMCPY_HOST_TO_DEVICE
                    ? TGPU_VM_WRITE : TGPU_VM_READ)) {
            return TGPU_ERROR_INVALID;
        }
        host_offset = node->payload.memcpy.user_ptr - host->user_ptr;
        command->opcode = GPGPU_CMD_DMA;
        command->kernel_addr = host->physical_address + host_offset;
        command->kernel_args = memory->physical_offset +
                               node->payload.memcpy.memory_offset;
        command->grid_dim[0] = (u32)node->payload.memcpy.size;
        if (node->payload.memcpy.kind == TGPU_MEMCPY_DEVICE_TO_HOST) {
            command->flags |= GPGPU_CMD_FLAG_DMA_FROM_VRAM;
        }
        return TGPU_SUCCESS;
    }
    if (node->payload.event.reserved0 ||
        node->payload.event.reserved[0] ||
        node->payload.event.reserved[1] ||
        node->payload.event.reserved[2] ||
        node->payload.event.reserved[3] ||
        node->payload.event.reserved[4] ||
        !get_event(context, node->payload.event.event)) {
        return TGPU_ERROR_INVALID;
    }
    /* Timestamp addresses depend on the launch stream's queue slot, so event
     * records are the one descriptor class finalized at Launch. */
    return TGPU_SUCCESS;
}
static int graph_instantiate(TgpuGraphInstantiateRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t scratch_flags;
    reg_t flags;
    if (!context || request->flags || request->reserved ||
        request->graph_exec || !request->nodes || !request->node_count ||
        request->node_count > TGPU_GRAPH_MAX_NODES) {
        return TGPU_ERROR_INVALID;
    }
    scratch_flags = spin_lock_irqsave(&graph_scratch_lock);
    if (copy_from_user(graph_instantiate_nodes, request->nodes,
                       request->node_count *
                       sizeof(graph_instantiate_nodes[0])) != 0) {
        spin_unlock_irqrestore(&graph_scratch_lock, scratch_flags);
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    for (u32 index = 0; index < TGPU_MAX_GRAPH_EXECS; index++) {
        TgpuKmdGraphExec *executable = &context->graph_execs[index];
        if (!executable->active) {
            bool resident = true;
            u32 generation = allocate_object_generation();
            memset(executable, 0, sizeof(*executable));
            executable->generation = generation;
            executable->node_count = request->node_count;
            memcpy(executable->nodes, graph_instantiate_nodes,
                   request->node_count * sizeof(executable->nodes[0]));
            for (u32 node = 0; node < request->node_count; node++) {
                int status = graph_compile_node_locked(
                    context, &executable->nodes[node],
                    &executable->commands[node]);
                if (status != TGPU_SUCCESS) {
                    memset(executable, 0, sizeof(*executable));
                    executable->generation = generation;
                    spin_unlock_irqrestore(&context->vm_lock, flags);
                    spin_unlock_irqrestore(&graph_scratch_lock,
                                           scratch_flags);
                    return status;
                }
                /* Only a pure compute graph is one resident Compute IB.
                 * Copy/Event graphs are queued as engine-homogeneous
                 * segments so a DMA descriptor never runs on Compute. */
                resident &= executable->nodes[node].type ==
                            TGPU_GRAPH_NODE_KERNEL;
            }
            for (u32 node = 0; node < request->node_count; node++) {
                graph_node_reference_locked(
                    context, &executable->nodes[node], true);
            }
            if (resident) {
                executable->chunk_count =
                    (request->node_count + GPGPU_IB_MAX_COMMANDS - 1U) /
                    GPGPU_IB_MAX_COMMANDS;
                for (u32 chunk = 0; chunk < executable->chunk_count;
                     chunk++) {
                    u32 first = chunk * GPGPU_IB_MAX_COMMANDS;
                    u32 count = request->node_count - first;
                    u32 pool_page = index * TGPU_GRAPH_IB_CHUNKS + chunk;
                    GPGPUCommand *destination = (GPGPUCommand *)(
                        (u8 *)context->graph_exec_ib_pool.cpu_addr +
                        (u64)pool_page * PAGE_SIZE);
                    if (count > GPGPU_IB_MAX_COMMANDS) {
                        count = GPGPU_IB_MAX_COMMANDS;
                    }
                    memcpy(destination, &executable->commands[first],
                           count * sizeof(*destination));
                    for (u32 command = 0; command < count; command++) {
                        destination[command].seqno = 0;
                    }
                    executable->ib_phys[chunk] =
                        context->graph_exec_ib_pool.phys_addr +
                        (u64)pool_page * PAGE_SIZE;
                    executable->ib_count[chunk] = count;
                }
                __atomic_thread_fence(__ATOMIC_RELEASE);
                executable->resident = true;
            }
            executable->reset_generation = gpu_reset_generation(context->device);
            executable->vm_generation = context->vm_generation;
            executable->active = true;
            request->graph_exec = make_handle(index, generation);
            spin_unlock_irqrestore(&context->vm_lock, flags);
            spin_unlock_irqrestore(&graph_scratch_lock, scratch_flags);
            return TGPU_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    spin_unlock_irqrestore(&graph_scratch_lock, scratch_flags);
    return TGPU_ERROR_NO_MEMORY;
}
static int graph_exec_destroy(TgpuGraphExecRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdGraphExec *executable;
    u32 generation;
    reg_t flags;
    if (!context || request->flags || !request->graph_exec) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    executable = get_graph_exec(context, request->graph_exec);
    if (!executable) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_STALE;
    }
    if (executable->inflight) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    for (u32 node = 0; node < executable->node_count; node++) {
        graph_node_reference_locked(context, &executable->nodes[node], false);
    }
    generation = executable->generation;
    memset(executable, 0, sizeof(*executable));
    executable->generation = generation;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
/* Launch preflight proves that every opaque object captured by the
 * executable still names the same backing object.  It runs while vm_lock is
 * held, so the following enqueue pass cannot observe a destroy/rebind in the
 * middle of the graph. */
static int graph_node_live_locked(TgpuKmdContext *context,
                                  const TgpuGraphNode *node,
                                  const GPGPUCommand *command)
{
    if (node->type == TGPU_GRAPH_NODE_EVENT_RECORD) {
        return get_event(context, node->payload.event.event)
             ? TGPU_SUCCESS : TGPU_ERROR_STALE;
    }
    if (node->type == TGPU_GRAPH_NODE_KERNEL) {
        TgpuKmdMemory *args = get_memory(
            context, node->payload.kernel.args_memory);
        return args && args->gpu_va + node->payload.kernel.args_offset ==
                       command->kernel_args
             ? TGPU_SUCCESS : TGPU_ERROR_STALE;
    }
    TgpuKmdMemory *memory = get_memory(
        context, node->payload.memcpy.memory);
    TgpuKmdHostMemory *host;
    u64 host_offset;
    host = find_host_range(context, node->payload.memcpy.user_ptr,
                           node->payload.memcpy.size, NULL);
    if (!memory || !host || !host->physically_contiguous) {
        return TGPU_ERROR_STALE;
    }
    host_offset = node->payload.memcpy.user_ptr - host->user_ptr;
    if (host->physical_address + host_offset != command->kernel_addr ||
        memory->physical_offset + node->payload.memcpy.memory_offset !=
            command->kernel_args) {
        return TGPU_ERROR_STALE;
    }
    return TGPU_SUCCESS;
}
static void graph_enqueue_node_locked(TgpuKmdContext *context,
                                      TgpuStream stream, u32 node_index,
                                      const TgpuGraphNode *node,
                                      const GPGPUCommand *command)
{
    if (node->type == TGPU_GRAPH_NODE_EVENT_RECORD) {
        TgpuKmdEvent *event = get_event(
            context, node->payload.event.event);
        if (stream_enqueue_event_locked(context, stream,
                node->payload.event.event, event, node_index) !=
            TGPU_SUCCESS) {
            panic("validated graph event enqueue failed");
        }
        return;
    }
    if (node->type == TGPU_GRAPH_NODE_KERNEL) {
        if (stream_enqueue_command_locked(context, stream, command,
                                          -1, NULL, node_index) !=
            TGPU_SUCCESS) {
            panic("validated graph kernel enqueue failed");
        }
        return;
    }
    TgpuKmdHostMemory *host;
    TgpuAsyncCopy *copy = NULL;
    u32 host_index = 0;
    host = find_host_range(context, node->payload.memcpy.user_ptr,
                           node->payload.memcpy.size, &host_index);
    for (u32 index = 0; index < TGPU_ASYNC_COPY_SLOTS; index++) {
        if (!context->async_copies[index].active) {
            copy = &context->async_copies[index];
            break;
        }
    }
    if (!copy) {
        panic("validated graph copy slot disappeared");
    }
    memset(copy, 0, sizeof(*copy));
    copy->active = true;
    copy->direct = true;
    copy->kind = node->payload.memcpy.kind;
    copy->memory = node->payload.memcpy.memory;
    copy->stream = stream;
    copy->user_ptr = node->payload.memcpy.user_ptr;
    copy->size = node->payload.memcpy.size;
    copy->dma_size = (u32)node->payload.memcpy.size;
    copy->width = copy->dma_size;
    copy->height = 1;
    copy->host_pitch = copy->dma_size;
    copy->host_region_index = host_index;
    host->inflight++;
    if (stream_enqueue_command_locked(
            context, stream, command,
            (int)(copy - context->async_copies), NULL, node_index) !=
        TGPU_SUCCESS) {
        panic("validated graph copy enqueue failed");
    }
    copy->ticket = get_stream_queue(context, stream)->next_ticket;
}
static int graph_launch(TgpuGraphLaunchRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdGraphExec *executable;
    TgpuStreamQueue *queue;
    u32 copy_count = 0;
    u32 free_copy_slots = 0;
    u16 backing_indices[TGPU_MAX_HOST_REGIONS] = { 0 };
    u16 completions[TGPU_MAX_HOST_REGIONS] = { 0 };
    bool writes[TGPU_MAX_HOST_REGIONS] = { 0 };
    u32 backing_count = 0;
    u32 first_work_slot;
    u32 last_work_slot;
    reg_t admission_flags;
    bool has_kernel = false;
    reg_t flags;
    if (!context || !request->graph_exec) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    executable = get_graph_exec(context, request->graph_exec);
    if (!executable) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_STALE;
    }
    queue = get_stream_queue(context, request->stream);
    /* Reap an already completed predecessor before applying the capacity
     * check.  This permits back-to-back asynchronous graph launches on one
     * stream without forcing user mode to synchronize after every graph. */
    if (queue) {
        stream_schedule_context_locked(context);
    }
    if (!queue) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    if ((executable->resident ? 1U : executable->node_count) >
            TGPU_STREAM_QUEUE_DEPTH - queue->count ||
        context->defer_stream_schedule || context->bind_count ||
        context->bind_acknowledged != context->bind_submitted) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    if (executable->reset_generation != gpu_reset_generation(context->device)) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_STALE;
    }
    for (u32 index = 0; index < executable->node_count; index++) {
        has_kernel |= executable->nodes[index].type ==
                      TGPU_GRAPH_NODE_KERNEL;
    }
    if (executable->resident) {
        int status;
        if (executable->vm_generation != context->vm_generation) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_STALE;
        }
        if (has_kernel) {
            status = managed_begin_lease_locked(context);
            if (status != TGPU_SUCCESS) {
                spin_unlock_irqrestore(&context->vm_lock, flags);
                return status;
            }
        }
        status = stream_enqueue_resident_graph_locked(
            context, request->stream, request->graph_exec, executable);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    for (u32 index = 0; index < TGPU_ASYNC_COPY_SLOTS; index++) {
        free_copy_slots += !context->async_copies[index].active;
    }
    for (u32 index = 0; index < executable->node_count; index++) {
        int status = graph_node_live_locked(
            context, &executable->nodes[index],
            &executable->commands[index]);
        if (status != TGPU_SUCCESS) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return status;
        }
        copy_count += executable->nodes[index].type ==
                      TGPU_GRAPH_NODE_MEMCPY;
    }
    if (copy_count > free_copy_slots) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    for (u32 node = 0; node < executable->node_count; node++) {
        TgpuGraphNode *entry = &executable->nodes[node];
        TgpuKmdHostMemory *host;
        u16 backing_index;
        u32 position = 0;
        if (entry->type != TGPU_GRAPH_NODE_MEMCPY) continue;
        host = find_host_range(context, entry->payload.memcpy.user_ptr,
                               entry->payload.memcpy.size, NULL);
        backing_index = host->backing_index;
        if (!backing_index) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_NOT_SUPPORTED;
        }
        while (position < backing_count &&
               backing_indices[position] < backing_index) position++;
        if (position < backing_count &&
            backing_indices[position] == backing_index) {
            writes[position] |= entry->payload.memcpy.kind ==
                                TGPU_MEMCPY_DEVICE_TO_HOST;
            continue;
        }
        if (backing_count >= TGPU_MAX_HOST_REGIONS) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_BUSY;
        }
        for (u32 move = backing_count; move > position; move--) {
            backing_indices[move] = backing_indices[move - 1U];
            writes[move] = writes[move - 1U];
        }
        backing_indices[position] = backing_index;
        writes[position] = entry->payload.memcpy.kind ==
                           TGPU_MEMCPY_DEVICE_TO_HOST;
        backing_count++;
    }
    admission_flags = spin_lock_irqsave(&host_admission_lock);
    for (u32 i = 0; i < backing_count; i++) {
        TgpuTimelinePoint point = {
            .stream = request->stream,
            .stream_generation = stream_handle_generation(request->stream),
            .reset_generation = gpu_reset_generation(context->device),
            .ticket = queue->next_ticket + executable->node_count,
        };
        int status = host_access_reserve_locked(
            context, backing_indices[i], writes[i], point,
            &completions[i]);
        if (status != TGPU_SUCCESS) {
            while (i) host_access_cancel(completions[--i]);
            spin_unlock_irqrestore(&host_admission_lock,
                                   admission_flags);
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return status;
        }
    }
    if (has_kernel) {
        int status = managed_begin_lease_locked(context);
        if (status != TGPU_SUCCESS) {
            for (u32 i = backing_count; i;)
                host_access_cancel(completions[--i]);
            spin_unlock_irqrestore(&host_admission_lock,
                                   admission_flags);
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return status;
        }
    }
    first_work_slot = (queue->head + queue->count) %
                      TGPU_STREAM_QUEUE_DEPTH;
    context->defer_stream_schedule = true;
    context->enqueue_batch_id = ++context->next_graph_batch_id;
    if (!context->enqueue_batch_id) {
        context->enqueue_batch_id = ++context->next_graph_batch_id;
    }
    for (u32 index = 0; index < executable->node_count; index++) {
        graph_enqueue_node_locked(context, request->stream, index,
                                  &executable->nodes[index],
                                  &executable->commands[index]);
    }
    last_work_slot = (queue->head + queue->count - 1U) %
                     TGPU_STREAM_QUEUE_DEPTH;
    TgpuStreamWork *first_work = &queue->work[first_work_slot];
    TgpuStreamWork *last_work = &queue->work[last_work_slot];
    first_work->host_graph_wait_count = backing_count;
    last_work->host_graph_finish_count = backing_count;
    for (u32 i = 0; i < backing_count; i++) {
        first_work->host_graph_wait[i] = completions[i];
        last_work->host_graph_finish[i] = completions[i];
    }
    context->enqueue_batch_id = 0;
    context->defer_stream_schedule = false;
    spin_unlock_irqrestore(&host_admission_lock, admission_flags);
    stream_schedule_context_locked(context);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}
typedef int (*TgpuOperationHandler)(TgpuRequest *request);
#define REQUEST_HANDLER(name, member, function) \
static int handle_##name(TgpuRequest *request) \
{ return function(&request->member); }
REQUEST_HANDLER(context_create, context, context_create)
REQUEST_HANDLER(context_destroy, context, context_destroy)
REQUEST_HANDLER(context_get_current, context, context_get_current)
REQUEST_HANDLER(context_set_current, context, context_set_current)
REQUEST_HANDLER(context_push_current, context, context_push_current)
REQUEST_HANDLER(context_pop_current, context, context_pop_current)
REQUEST_HANDLER(context_get_info, context_info, context_get_info)
REQUEST_HANDLER(primary_retain, primary_context, primary_context_retain)
REQUEST_HANDLER(primary_release, primary_context, primary_context_release)
REQUEST_HANDLER(primary_reset, primary_context, primary_context_reset)
REQUEST_HANDLER(primary_get_state, primary_context, primary_context_get_state)
REQUEST_HANDLER(memory_alloc, memory, memory_alloc)
REQUEST_HANDLER(memory_free, memory, memory_free)
REQUEST_HANDLER(memory_alloc_async, memory_alloc_async, memory_alloc_async)
REQUEST_HANDLER(memory_free_async, memory_free_async, memory_free_async)
REQUEST_HANDLER(mem_pool_create, mem_pool, mem_pool_create)
REQUEST_HANDLER(mem_pool_destroy, mem_pool, mem_pool_destroy)
REQUEST_HANDLER(managed_alloc, managed, managed_alloc)
REQUEST_HANDLER(managed_query, managed, managed_query)
REQUEST_HANDLER(memcpy, memcpy, memory_copy)
REQUEST_HANDLER(memcpy_async, memcpy_async, memory_copy_async)
REQUEST_HANDLER(memcpy_d2d_async, memcpy_d2d_async, memory_copy_d2d_async)
REQUEST_HANDLER(transport_endpoint, transport_endpoint, transport_endpoint_snapshot)
REQUEST_HANDLER(transport_window, transport_window, transport_window_validate)
REQUEST_HANDLER(memcpy_2d_async, memcpy_2d_async, memory_copy_2d_async)
REQUEST_HANDLER(host_alloc, host_memory, host_alloc)
REQUEST_HANDLER(host_register, host_memory, host_register)
REQUEST_HANDLER(stream_create, stream, stream_create)
REQUEST_HANDLER(stream_destroy, stream, stream_destroy)
REQUEST_HANDLER(stream_query, stream, stream_query)
REQUEST_HANDLER(stream_sync, stream, stream_synchronize)
REQUEST_HANDLER(stream_create_config, stream_config, stream_create_config)
REQUEST_HANDLER(stream_get_flags, stream_config, stream_get_flags)
REQUEST_HANDLER(stream_get_priority, stream_config, stream_get_priority)
REQUEST_HANDLER(stream_priority_range, stream_config, stream_priority_range)
REQUEST_HANDLER(stream_wait_event, stream_wait_event, stream_wait_event)
REQUEST_HANDLER(kernel_launch, launch, kernel_launch)
REQUEST_HANDLER(event_create, event, event_create)
REQUEST_HANDLER(event_destroy, event, event_destroy)
REQUEST_HANDLER(event_record, event, event_record)
REQUEST_HANDLER(event_query, event, event_query)
REQUEST_HANDLER(event_sync, event, event_synchronize)
REQUEST_HANDLER(event_create_flags, event_create, event_create_with_flags)
REQUEST_HANDLER(event_elapsed, event_elapsed, event_elapsed_time)
REQUEST_HANDLER(graph_launch, graph_launch, graph_launch)
REQUEST_HANDLER(graph_instantiate, graph_instantiate, graph_instantiate)
REQUEST_HANDLER(graph_destroy, graph_exec, graph_exec_destroy)
REQUEST_HANDLER(preload_import, preload_import, preload_import)
REQUEST_HANDLER(va_reserve, va, va_reserve_request)
REQUEST_HANDLER(va_free, va, va_free_request)
REQUEST_HANDLER(mem_create, memory_create, memory_create_request)
REQUEST_HANDLER(mem_destroy, memory_create, memory_destroy_request)
REQUEST_HANDLER(vm_bind, vm_bind, vm_bind_request)
REQUEST_HANDLER(vm_stats, vm_stats, vm_stats_request)
#undef REQUEST_HANDLER
static int handle_device_get(TgpuRequest *request)
{
    u32 ordinal = request->properties.device;
    PciDevice *pci;

    if (ordinal >= gpu_pci_device_count) {
        return TGPU_ERROR_INVALID;
    }
    pci = gpu_pci_devices[ordinal];
    request->properties.abi_version = GPGPU_ABI_VERSION;
    request->properties.device_count = gpu_pci_device_count;
    request->properties.vram_size = pci->bar[2].size;
    request->properties.max_threads_per_block = GPGPU_MAX_THREADS_PER_BLOCK;
    request->properties.max_grid_blocks = GPGPU_MAX_GRID_BLOCKS;
    request->properties.max_shared_memory = GPGPU_MAX_SHARED_MEM;
    request->properties.ring_entries = 64;
    request->properties.async_engine = 1;
    request->properties.vm_bind_max_ops = TGPU_VM_BIND_MAX_OPS;
    request->properties.gpu_page_size = GPGPU_VM_PAGE_SIZE;
    request->properties.gpu_va_bits = 32;
    request->properties.capabilities = TGPU_CAP_GPUVA |
        TGPU_CAP_ASYNC_VM_BIND | TGPU_CAP_RANGE_TLB_INV |
        TGPU_CAP_VM_PROTECT | TGPU_CAP_DEVICE_SYNC |
        TGPU_CAP_ASYNC_MEMCPY | TGPU_CAP_STREAM_CONFIG |
        TGPU_CAP_STREAM_WAIT_EVENT | TGPU_CAP_STREAM_DEFERRED_DESTROY |
        TGPU_CAP_MEMCPY_2D_ASYNC | TGPU_CAP_HOST_PINNED |
        TGPU_CAP_EVENT_MARKER | TGPU_CAP_EVENT_TIMING |
        TGPU_CAP_GRAPH | TGPU_CAP_PRELOAD_IMPORT |
        TGPU_CAP_MANAGED_MEMORY | TGPU_CAP_MEMORY_POOLS |
        TGPU_CAP_CONTEXT_CURRENT | TGPU_CAP_PRIMARY_CONTEXT |
        TGPU_CAP_D2D_COPY | TGPU_CAP_HOST_STAGED;
    if (gpu_trace_enabled(gpu_device_get(ordinal))) {
        request->properties.capabilities |= TGPU_CAP_TRACE_MARKER;
    }
    request->properties.pci_bdf = (u32)pci->bus << 16 |
                                  (u32)pci->dev << 8 | pci->func;
    request->properties.plic_irq = pci->plic_irq;
    request->properties.bar0 = pci->bar[0].addr;
    request->properties.bar2 = pci->bar[2].addr;
    request->properties.bar4 = pci->bar[4].addr;
    request->properties.reserved = 0;
    return TGPU_SUCCESS;
}
static int handle_host_free(TgpuRequest *request)
{ return host_release(&request->host_memory, true); }
static int handle_host_unregister(TgpuRequest *request)
{ return host_release(&request->host_memory, false); }
static int handle_vm_query(TgpuRequest *request)
{ return vm_fence_query(get_context(request->vm_fence.context),
                        request->vm_fence.fence); }
static int handle_vm_wait(TgpuRequest *request)
{ return vm_fence_wait(get_context(request->vm_fence.context),
                       request->vm_fence.fence); }
static int handle_device_sync(TgpuRequest *request)
{ return synchronize_context_info(get_context(request->device_sync.context),
                                  &request->device_sync); }
static int handle_mem_pool_set_attribute(TgpuRequest *request)
{ return mem_pool_attribute(&request->mem_pool, true); }
static int handle_mem_pool_get_attribute(TgpuRequest *request)
{ return mem_pool_attribute(&request->mem_pool, false); }
static int handle_device_set_mem_pool(TgpuRequest *request)
{ return device_mem_pool(&request->mem_pool, TGPU_OP_DEVICE_SET_MEM_POOL); }
static int handle_device_get_mem_pool(TgpuRequest *request)
{ return device_mem_pool(&request->mem_pool, TGPU_OP_DEVICE_GET_MEM_POOL); }
static int handle_device_get_default_mem_pool(TgpuRequest *request)
{ return device_mem_pool(&request->mem_pool,
                         TGPU_OP_DEVICE_GET_DEFAULT_MEM_POOL); }
typedef struct {
    u16 size;
    TgpuOperationHandler handler;
} TgpuOperationMetadata;
static int handle_trace_begin(TgpuRequest *request);
#define OPERATION(op, type, handler) \
    [op] = { sizeof(type), handler }
static const TgpuOperationMetadata operations[TGPU_OP_COUNT] = {
    OPERATION(TGPU_OP_DEVICE_GET, TgpuDeviceProperties, handle_device_get),
    OPERATION(TGPU_OP_CONTEXT_CREATE, TgpuContextRequest, handle_context_create),
    OPERATION(TGPU_OP_CONTEXT_DESTROY, TgpuContextRequest, handle_context_destroy),
    OPERATION(TGPU_OP_MEMORY_ALLOC, TgpuMemoryRequest, handle_memory_alloc),
    OPERATION(TGPU_OP_MEMORY_FREE, TgpuMemoryRequest, handle_memory_free),
    OPERATION(TGPU_OP_MEMCPY, TgpuMemcpyRequest, handle_memcpy),
    OPERATION(TGPU_OP_MEMCPY_ASYNC, TgpuMemcpyAsyncRequest, handle_memcpy_async),
    OPERATION(TGPU_OP_MEMCPY_D2D_ASYNC, TgpuMemcpyD2DAsyncRequest, handle_memcpy_d2d_async),
    OPERATION(TGPU_OP_TRANSPORT_ENDPOINT, TgpuTransportEndpointRequest, handle_transport_endpoint),
    OPERATION(TGPU_OP_TRANSPORT_WINDOW, TgpuTransportWindowRequest, handle_transport_window),
    OPERATION(TGPU_OP_MEMCPY_2D_ASYNC, TgpuMemcpy2DAsyncRequest, handle_memcpy_2d_async),
    OPERATION(TGPU_OP_HOST_ALLOC, TgpuHostMemoryRequest, handle_host_alloc),
    OPERATION(TGPU_OP_HOST_FREE, TgpuHostMemoryRequest, handle_host_free),
    OPERATION(TGPU_OP_HOST_REGISTER, TgpuHostMemoryRequest, handle_host_register),
    OPERATION(TGPU_OP_HOST_UNREGISTER, TgpuHostMemoryRequest, handle_host_unregister),
    OPERATION(TGPU_OP_STREAM_CREATE, TgpuStreamRequest, handle_stream_create),
    OPERATION(TGPU_OP_STREAM_DESTROY, TgpuStreamRequest, handle_stream_destroy),
    OPERATION(TGPU_OP_STREAM_QUERY, TgpuStreamRequest, handle_stream_query),
    OPERATION(TGPU_OP_STREAM_SYNCHRONIZE, TgpuStreamRequest, handle_stream_sync),
    OPERATION(TGPU_OP_STREAM_CREATE_CONFIG, TgpuStreamConfigRequest, handle_stream_create_config),
    OPERATION(TGPU_OP_STREAM_GET_FLAGS, TgpuStreamConfigRequest, handle_stream_get_flags),
    OPERATION(TGPU_OP_STREAM_GET_PRIORITY, TgpuStreamConfigRequest, handle_stream_get_priority),
    OPERATION(TGPU_OP_STREAM_PRIORITY_RANGE, TgpuStreamConfigRequest, handle_stream_priority_range),
    OPERATION(TGPU_OP_STREAM_WAIT_EVENT, TgpuStreamWaitEventRequest, handle_stream_wait_event),
    OPERATION(TGPU_OP_KERNEL_LAUNCH, TgpuLaunchRequest, handle_kernel_launch),
    OPERATION(TGPU_OP_EVENT_CREATE, TgpuEventRequest, handle_event_create),
    OPERATION(TGPU_OP_EVENT_DESTROY, TgpuEventRequest, handle_event_destroy),
    OPERATION(TGPU_OP_EVENT_RECORD, TgpuEventRequest, handle_event_record),
    OPERATION(TGPU_OP_EVENT_QUERY, TgpuEventRequest, handle_event_query),
    OPERATION(TGPU_OP_EVENT_SYNCHRONIZE, TgpuEventRequest, handle_event_sync),
    OPERATION(TGPU_OP_EVENT_CREATE_FLAGS, TgpuEventCreateRequest, handle_event_create_flags),
    OPERATION(TGPU_OP_EVENT_ELAPSED_TIME, TgpuEventElapsedTimeRequest, handle_event_elapsed),
    OPERATION(TGPU_OP_VA_RESERVE, TgpuVaRequest, handle_va_reserve),
    OPERATION(TGPU_OP_VA_FREE, TgpuVaRequest, handle_va_free),
    OPERATION(TGPU_OP_MEM_CREATE, TgpuMemoryCreateRequest, handle_mem_create),
    OPERATION(TGPU_OP_MEM_DESTROY, TgpuMemoryCreateRequest, handle_mem_destroy),
    OPERATION(TGPU_OP_VM_BIND, TgpuVmBindRequest, handle_vm_bind),
    OPERATION(TGPU_OP_VM_BIND_QUERY, TgpuVmFenceRequest, handle_vm_query),
    OPERATION(TGPU_OP_VM_BIND_WAIT, TgpuVmFenceRequest, handle_vm_wait),
    OPERATION(TGPU_OP_VM_STATS, TgpuVmStats, handle_vm_stats),
    OPERATION(TGPU_OP_DEVICE_SYNCHRONIZE, TgpuDeviceSynchronizeRequest, handle_device_sync),
    OPERATION(TGPU_OP_GRAPH_LAUNCH, TgpuGraphLaunchRequest, handle_graph_launch),
    OPERATION(TGPU_OP_PRELOAD_IMPORT, TgpuPreloadImportRequest, handle_preload_import),
    OPERATION(TGPU_OP_GRAPH_INSTANTIATE, TgpuGraphInstantiateRequest, handle_graph_instantiate),
    OPERATION(TGPU_OP_GRAPH_EXEC_DESTROY, TgpuGraphExecRequest, handle_graph_destroy),
    OPERATION(TGPU_OP_MANAGED_ALLOC, TgpuManagedRequest, handle_managed_alloc),
    OPERATION(TGPU_OP_MANAGED_QUERY, TgpuManagedRequest, handle_managed_query),
    OPERATION(TGPU_OP_MEMORY_ALLOC_ASYNC, TgpuMemoryAllocAsyncRequest, handle_memory_alloc_async),
    OPERATION(TGPU_OP_MEMORY_FREE_ASYNC, TgpuMemoryFreeAsyncRequest, handle_memory_free_async),
    OPERATION(TGPU_OP_MEM_POOL_CREATE, TgpuMemPoolRequest, handle_mem_pool_create),
    OPERATION(TGPU_OP_MEM_POOL_DESTROY, TgpuMemPoolRequest, handle_mem_pool_destroy),
    OPERATION(TGPU_OP_MEM_POOL_SET_ATTRIBUTE, TgpuMemPoolRequest, handle_mem_pool_set_attribute),
    OPERATION(TGPU_OP_MEM_POOL_GET_ATTRIBUTE, TgpuMemPoolRequest, handle_mem_pool_get_attribute),
    OPERATION(TGPU_OP_DEVICE_SET_MEM_POOL, TgpuMemPoolRequest, handle_device_set_mem_pool),
    OPERATION(TGPU_OP_DEVICE_GET_MEM_POOL, TgpuMemPoolRequest, handle_device_get_mem_pool),
    OPERATION(TGPU_OP_DEVICE_GET_DEFAULT_MEM_POOL, TgpuMemPoolRequest, handle_device_get_default_mem_pool),
    OPERATION(TGPU_OP_CONTEXT_GET_CURRENT, TgpuContextRequest, handle_context_get_current),
    OPERATION(TGPU_OP_CONTEXT_SET_CURRENT, TgpuContextRequest, handle_context_set_current),
    OPERATION(TGPU_OP_CONTEXT_PUSH_CURRENT, TgpuContextRequest, handle_context_push_current),
    OPERATION(TGPU_OP_CONTEXT_POP_CURRENT, TgpuContextRequest, handle_context_pop_current),
    OPERATION(TGPU_OP_CONTEXT_GET_INFO, TgpuContextInfoRequest, handle_context_get_info),
    OPERATION(TGPU_OP_PRIMARY_CONTEXT_RETAIN, TgpuPrimaryContextRequest, handle_primary_retain),
    OPERATION(TGPU_OP_PRIMARY_CONTEXT_RELEASE, TgpuPrimaryContextRequest, handle_primary_release),
    OPERATION(TGPU_OP_PRIMARY_CONTEXT_RESET, TgpuPrimaryContextRequest, handle_primary_reset),
    OPERATION(TGPU_OP_PRIMARY_CONTEXT_GET_STATE, TgpuPrimaryContextRequest, handle_primary_get_state),
    OPERATION(TGPU_OP_TRACE_BEGIN, TgpuTraceBeginRequest,
              handle_trace_begin),
};
#undef OPERATION

static TgpuKmdContext *trace_work_target(u32 operation,
                                         TgpuRequest *request,
                                         TgpuStream *stream)
{
    TgpuContext handle;

    switch (operation) {
    case TGPU_OP_MEMCPY_ASYNC:
        handle = request->memcpy_async.context;
        *stream = request->memcpy_async.stream;
        break;
    case TGPU_OP_MEMCPY_D2D_ASYNC:
        handle = request->memcpy_d2d_async.context;
        *stream = request->memcpy_d2d_async.stream;
        break;
    case TGPU_OP_MEMCPY_2D_ASYNC:
        handle = request->memcpy_2d_async.context;
        *stream = request->memcpy_2d_async.stream;
        break;
    case TGPU_OP_KERNEL_LAUNCH:
        handle = request->launch.context;
        *stream = request->launch.stream;
        break;
    case TGPU_OP_EVENT_RECORD:
        handle = request->event.context;
        *stream = request->event.stream;
        break;
    case TGPU_OP_GRAPH_LAUNCH:
        handle = request->graph_launch.context;
        *stream = request->graph_launch.stream;
        break;
    case TGPU_OP_MEMORY_ALLOC_ASYNC:
        handle = request->memory_alloc_async.context;
        *stream = request->memory_alloc_async.stream;
        break;
    case TGPU_OP_MEMORY_FREE_ASYNC:
        handle = request->memory_free_async.context;
        *stream = request->memory_free_async.stream;
        break;
    default:
        return NULL;
    }
    TgpuKmdContext *context = get_context(handle);

    return context && get_stream_queue(context, *stream) ? context : NULL;
}

static int handle_trace_begin(TgpuRequest *request)
{
    TgpuTraceBeginRequest *marker = &request->trace_begin;
    TgpuRequest target;
    TgpuStream stream = 0;
    TgpuKmdContext *context;
    TaskControlBlock *task = task_current();
    size_t expected;

    if (task) {
        task->gpu_trace_pending = false;
    }
    if (!task || marker->operation >= TGPU_OP_COUNT ||
        marker->operation == TGPU_OP_TRACE_BEGIN ||
        !marker->request || !marker->request_size || !marker->user_tick) {
        return TGPU_ERROR_INVALID;
    }
    expected = operations[marker->operation].size;
    if (!expected || marker->request_size != expected ||
        copy_from_user(&target, marker->request, expected) != 0 ||
        target.properties.version != TGPU_UAPI_VERSION) {
        return TGPU_ERROR_INVALID;
    }
    context = trace_work_target(marker->operation, &target, &stream);
    if (!context || !gpu_trace_enabled(context->device) ||
        !gpu_trace_marker_begin(context->device, context->context_id,
                                stream, marker->operation,
                                marker->request, marker->request_size,
                                marker->user_tick)) {
        return TGPU_ERROR_INVALID;
    }
    return TGPU_SUCCESS;
}

int gpu_umd_syscall(u32 operation, u64 user_request, size_t request_size)
{
    TgpuRequest request;
    TgpuKmdContext *trace_context;
    TgpuStream trace_stream = 0;
    size_t expected = operation < TGPU_OP_COUNT
                    ? operations[operation].size : 0;
    int status;
    finish_deferred_recoveries();
    gpu_trace_syscall_end(TGPU_ERROR_INVALID);
    if (!expected || request_size != expected ||
        copy_from_user(&request, user_request, expected) != 0 ||
        request.properties.version != TGPU_UAPI_VERSION) {
        TaskControlBlock *task = task_current();

        if (task) {
            task->gpu_trace_pending = false;
        }
        return TGPU_ERROR_INVALID;
    }
    trace_context = trace_work_target(operation, &request, &trace_stream);
    if (trace_context) {
        gpu_trace_syscall_begin(trace_context->device,
                                trace_context->context_id,
                                trace_stream, operation,
                                user_request, request_size);
    } else if (operation != TGPU_OP_TRACE_BEGIN) {
        TaskControlBlock *task = task_current();

        if (task) {
            task->gpu_trace_pending = false;
        }
    }
    status = operations[operation].handler(&request);
    finish_deferred_recoveries();
    if (status >= TGPU_SUCCESS &&
        copy_to_user(user_request, &request, expected) != 0) {
        gpu_trace_syscall_end(TGPU_ERROR_INVALID);
        return TGPU_ERROR_INVALID;
    }
    gpu_trace_syscall_end(status);
    return status;
}
