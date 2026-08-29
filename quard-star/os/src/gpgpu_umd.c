#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/gpgpu_uapi.h>
#include <rvos/gpu_kernels.h>
#include <rvos/gpuva.h>
#include <rvos/pci.h>
#include <rvos/spinlock.h>
#include <rvos/vram.h>

#define TGPU_MAX_CONTEXTS 8U
#define TGPU_MAX_MEMORY_OBJECTS 64U
#define TGPU_MAX_RESERVATIONS 64U
#define TGPU_MAX_STREAMS 8U
#define TGPU_MAX_EVENTS 16U
#define TGPU_VM_BIND_QUEUE_DEPTH 4U
#define TGPU_DEVICE_SYNC_MAX_FENCES (TGPU_MAX_STREAMS + 1U)
#define TGPU_ASYNC_COPY_SLOTS 16U
#define TGPU_MAX_HOST_REGIONS 16U
#define TGPU_STREAM_QUEUE_DEPTH 16U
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
#define TGPU_EVENT_TIMESTAMP_SLOTS \
    ((TGPU_MAX_STREAMS + 1U) * TGPU_STREAM_QUEUE_DEPTH)

_Static_assert(TGPU_EVENT_TIMESTAMP_SLOTS * sizeof(u64) <= PAGE_SIZE,
               "event timestamp page is too small");

typedef struct {
    bool active;
    u32 generation;
    u64 physical_offset;
    u64 gpu_va;
    u64 size;
    u64 mapped_size;
    TgpuVaReservation legacy_reservation;
    u32 map_refs;
} TgpuKmdMemory;

typedef struct {
    bool active;
    u32 generation;
    u64 address;
    u64 size;
} TgpuKmdReservation;

typedef struct {
    TgpuStream stream;
    u32 stream_generation;
    u32 reset_generation;
    u64 ticket;
} TgpuTimelinePoint;

typedef struct {
    bool active;
    bool submitted;
    u32 kind;
    u64 ticket;
    u64 enqueue_order;
    GPGPUCommand command;
    GpuFence fence;
    int async_copy_index;
    TgpuEvent event;
    u32 event_record_generation;
    u32 timestamp_index;
    u32 dependency_count;
    TgpuTimelinePoint dependencies[TGPU_DEVICE_SYNC_MAX_FENCES];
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
} TgpuKmdEvent;

typedef struct {
    bool active;
    bool allocated;
    bool physically_contiguous;
    u32 generation;
    u32 inflight;
    u64 user_ptr;
    u64 size;
    u64 mapped_size;
    u64 physical_address;
    DmaBuffer buffer;
} TgpuKmdHostMemory;

typedef struct {
    bool active;
    bool submitted;
    bool direct;
    u32 kind;
    TgpuMemory memory;
    TgpuStream stream;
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
    u32 generation;
    TaskControlBlock *owner;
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
    TgpuKmdMemory memory[TGPU_MAX_MEMORY_OBJECTS];
    TgpuKmdStream streams[TGPU_MAX_STREAMS];
    TgpuKmdEvent events[TGPU_MAX_EVENTS];
    DmaBuffer event_timestamps;
    TgpuKmdHostMemory host_memory[TGPU_MAX_HOST_REGIONS];
    TgpuAsyncCopy async_copies[TGPU_ASYNC_COPY_SLOTS];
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
    TgpuDeviceSynchronizeRequest device_sync;
    TgpuMemoryRequest memory;
    TgpuMemcpyRequest memcpy;
    TgpuMemcpyAsyncRequest memcpy_async;
    TgpuMemcpy2DAsyncRequest memcpy_2d_async;
    TgpuHostMemoryRequest host_memory;
    TgpuStreamRequest stream;
    TgpuStreamConfigRequest stream_config;
    TgpuStreamWaitEventRequest stream_wait_event;
    TgpuLaunchRequest launch;
    TgpuEventRequest event;
    TgpuEventCreateRequest event_create;
    TgpuEventElapsedTimeRequest event_elapsed;
    TgpuVaRequest va;
    TgpuMemoryCreateRequest memory_create;
    TgpuVmBindRequest vm_bind;
    TgpuVmFenceRequest vm_fence;
    TgpuVmStats vm_stats;
} TgpuRequest;

static TgpuKmdContext contexts[TGPU_MAX_CONTEXTS];
static u64 kernel_offsets[GPU_KERNEL_COUNT];
static bool kernel_uploaded[GPU_KERNEL_COUNT];
static u8 dma_bounce[TGPU_DMA_BOUNCE_SIZE] __attribute__((aligned(4096)));
static DmaBuffer async_dma_pool;
static u32 async_dma_bitmap[TGPU_ASYNC_DMA_BITMAP_WORDS];
static RvosSpinLock async_dma_lock = RVOS_SPINLOCK_INITIALIZER;
static u64 zero_vm_table[GPGPU_VM_TABLE_ENTRIES]
    __attribute__((aligned(16)));
static RvosSpinLock contexts_lock = RVOS_SPINLOCK_INITIALIZER;

static u32 next_generation(u32 generation);
static int vm_fence_wait(TgpuKmdContext *context, TgpuVmFence fence);
static int async_copy_finalize_through(TgpuKmdContext *context,
                                       u64 seqno, bool copy_to_host);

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

static void vm_free_prepared_tables(TgpuPendingBind *bind)
{
    for (u32 l1 = 0; l1 < GPGPU_VM_TABLE_ENTRIES; l1++) {
        if (bind->new_l2[l1]) {
            vram_free_ctrl(bind->new_l2[l1], GPGPU_VM_TABLE_ALIGN);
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
            u64 table = vram_alloc_ctrl_aligned(GPGPU_VM_TABLE_ALIGN,
                                                GPGPU_VM_TABLE_ALIGN);
            if (table == VRAM_ALLOC_FAIL) {
                vm_free_prepared_tables(bind);
                return TGPU_ERROR_NO_MEMORY;
            }
            gpu_upload(table, zero_vm_table, sizeof(zero_vm_table));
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
            gpu_upload(context->vm_root + (u64)l1 * sizeof(entry),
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
            gpu_upload(context->l2_table[l1] +
                       (u64)l2 * sizeof(entry), &entry, sizeof(entry));
        }
    }
    if (gpu_vm_range_invalidate(context->context_id, bind->start,
            (u32)((bind->end - bind->start) / GPGPU_VM_PAGE_SIZE)) != 0) {
        return TGPU_ERROR_INVALID;
    }
    context->va_space = bind->shadow;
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
        u64 table = vram_alloc_ctrl_aligned(GPGPU_VM_TABLE_ALIGN,
                                            GPGPU_VM_TABLE_ALIGN);
        u64 root_entry;

        if (table == VRAM_ALLOC_FAIL) {
            return TGPU_ERROR_NO_MEMORY;
        }
        gpu_upload(table, zero_vm_table, sizeof(zero_vm_table));
        context->l2_table[l1] = table;
        context->page_table_pages++;
        root_entry = table | GPGPU_VM_PTE_VALID;
        gpu_upload(context->vm_root + (u64)l1 * sizeof(root_entry),
                   &root_entry, sizeof(root_entry));
    }
    entry = page | permissions | GPGPU_VM_PTE_VALID |
            GPGPU_VM_PTE_LEAF;
    gpu_upload(context->l2_table[l1] + (u64)l2 * sizeof(entry),
               &entry, sizeof(entry));
    if (gpu_vm_range_invalidate(context->context_id, page, 1) != 0) {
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

static TgpuKmdContext *get_context(TgpuContext handle)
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
    if (contexts[index].active &&
        contexts[index].generation == generation &&
        contexts[index].owner == owner) {
        context = &contexts[index];
    }
    spin_unlock_irqrestore(&contexts_lock, flags);
    return context;
}

static TgpuKmdMemory *get_memory(TgpuKmdContext *context, TgpuMemory handle)
{
    u32 index;
    u32 generation;

    if (!context ||
        decode_handle(handle, TGPU_MAX_MEMORY_OBJECTS,
                      &index, &generation) != 0 ||
        !context->memory[index].active ||
        context->memory[index].generation != generation) {
        return NULL;
    }
    return &context->memory[index];
}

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

static void host_region_put_locked(TgpuKmdContext *context, int index)
{
    if (context && index >= 0 && index < TGPU_MAX_HOST_REGIONS &&
        context->host_memory[index].active &&
        context->host_memory[index].inflight) {
        context->host_memory[index].inflight--;
    }
}

static TgpuKmdReservation *get_reservation(TgpuKmdContext *context,
                                           TgpuVaReservation handle)
{
    u32 index;
    u32 generation;

    if (!context ||
        decode_handle(handle, TGPU_MAX_RESERVATIONS,
                      &index, &generation) != 0 ||
        !context->reservations[index].active ||
        context->reservations[index].generation != generation) {
        return NULL;
    }
    return &context->reservations[index];
}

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

static TgpuTimelinePoint stream_queue_point(TgpuStream stream,
                                            TgpuStreamQueue *queue)
{
    TgpuTimelinePoint point = {
        .stream = stream,
        .stream_generation = stream_handle_generation(stream),
        .reset_generation = gpu_reset_generation(),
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

static TgpuKmdEvent *get_event(TgpuKmdContext *context, TgpuEvent handle)
{
    u32 index;
    u32 generation;

    if (!context ||
        decode_handle(handle, TGPU_MAX_EVENTS,
                      &index, &generation) != 0 ||
        !context->events[index].active ||
        context->events[index].generation != generation) {
        return NULL;
    }
    return &context->events[index];
}

static int wait_optional_fence(GpuFence *fence)
{
    int status;

    if (!fence || !fence->seqno) {
        return TGPU_SUCCESS;
    }
    status = gpu_wait_fence(fence, TGPU_TIMEOUT_DEFAULT);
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
    status = gpu_query_fence(fence);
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
    if (point->reset_generation != gpu_reset_generation()) {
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

static bool timeline_point_submitted_locked(TgpuKmdContext *context,
                                            const TgpuTimelinePoint *point)
{
    TgpuStreamQueue *queue;

    if (!point || !point->ticket) {
        return true;
    }
    if (point->reset_generation != gpu_reset_generation()) {
        return false;
    }
    queue = get_point_queue(context, point, true);
    return queue && point->ticket <= queue->submitted_ticket;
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
        event_marker_complete_locked(context, work, status);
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

static void stream_schedule_context_locked(TgpuKmdContext *context)
{
    const u32 slot_count = TGPU_MAX_STREAMS + 1U;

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
            int dependency_status = TGPU_SUCCESS;
            bool dependencies_submitted = true;

            if (work) {
                for (u32 dependency = 0;
                     dependency < work->dependency_count; dependency++) {
                    int current = timeline_point_status_locked(
                        context, &work->dependencies[dependency]);

                    if (current < TGPU_SUCCESS &&
                        current != TGPU_ERROR_NOT_READY) {
                        dependency_status = current;
                        break;
                    }
                    if (!timeline_point_submitted_locked(
                            context, &work->dependencies[dependency])) {
                        dependencies_submitted = false;
                    }
                }
            }

            if (work && dependency_status < TGPU_SUCCESS &&
                dependency_status != TGPU_ERROR_NOT_READY) {
                work->submitted = true;
                work->fence.status = dependency_status;
                queue->submitted_ticket = work->ticket;
                stream_queue_poll_locked(context, queue);
                continue;
            }
            if (!work ||
                (selected_work && priority >= selected_priority) ||
                !dependencies_submitted ||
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

        GpuFence fence;
        int status = gpu_submit_batch(&selected_work->command, 1, &fence);

        if (status == -3) {
            break;
        }
        selected_work->submitted = true;
        if (status == 0) {
            selected_work->fence = fence;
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
            selected_work->fence.status = status == -2
                ? TGPU_ERROR_BUSY : TGPU_ERROR_EXECUTION;
            selected_queue->submitted_ticket = selected_work->ticket;
            if (selected_work->async_copy_index >= 0) {
                TgpuAsyncCopy *copy = &context->async_copies[
                    selected_work->async_copy_index];

                if (copy->active) {
                    /* Finalization owns the host-region reference and the
                     * optional staging allocation even when no hardware
                     * seqno was produced.  Mark the copy submitted and copy
                     * the terminal software error into its pseudo-fence so
                     * stream/device synchronization can retire it exactly
                     * once. */
                    copy->submitted = true;
                    copy->fence.status = selected_work->fence.status;
                }
            }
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
                                         u64 *ticket)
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
    work->command = *command;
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
    stream_schedule_context_locked(context);
    return TGPU_SUCCESS;
}

static int stream_enqueue_event_locked(TgpuKmdContext *context,
                                       TgpuStream stream,
                                       TgpuEvent event_handle,
                                       TgpuKmdEvent *event)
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
    event->point = (TgpuTimelinePoint) {
        .stream = stream,
        .stream_generation = stream_handle_generation(stream),
        .reset_generation = gpu_reset_generation(),
        .ticket = work->ticket,
    };
    stream_schedule_context_locked(context);
    return TGPU_SUCCESS;
}

static void stream_snapshot_execution_points_locked(
    TgpuKmdContext *context, TgpuTimelinePoint *points, u32 *point_count)
{
    *point_count = 0;
    if (context->default_queue.next_ticket) {
        points[(*point_count)++] = stream_queue_point(
            TGPU_STREAM_DEFAULT, &context->default_queue);
    }
    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        TgpuKmdStream *stream = &context->streams[index];

        if ((stream->active || stream->retiring) &&
            stream->queue.next_ticket) {
            points[(*point_count)++] = stream_queue_point(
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
             fence.generation != waited.generation)) {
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
        point = stream_queue_point(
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
    snapshot->reset_generation = gpu_reset_generation();
    if (context->default_queue.next_ticket) {
        snapshot->points[snapshot->point_count++] = stream_queue_point(
            TGPU_STREAM_DEFAULT, &context->default_queue);
        snapshot->max_seqno = context->default_queue.last_fence.seqno;
    }
    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        if ((context->streams[index].active ||
             context->streams[index].retiring) &&
            context->streams[index].queue.next_ticket) {
            snapshot->points[snapshot->point_count++] =
                stream_queue_point(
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
        snapshot->reset_generation != gpu_reset_generation()) {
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
            u32 generation = next_generation(reservation->generation);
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

static int memory_create_object(TgpuKmdContext *context, u64 size,
                                bool require_granularity,
                                TgpuMemory *handle)
{
    u64 allocated = align_up_vm(size);

    if (!size || allocated == VRAM_ALLOC_FAIL ||
        (require_granularity && size != allocated)) {
        return TGPU_ERROR_INVALID;
    }
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        TgpuKmdMemory *memory = &context->memory[index];

        if (!memory->active) {
            u64 offset = vram_alloc(allocated);

            if (offset == VRAM_ALLOC_FAIL) {
                return TGPU_ERROR_NO_MEMORY;
            }
            memory->generation = next_generation(memory->generation);
            memory->physical_offset = offset;
            memory->size = size;
            memory->mapped_size = allocated;
            memory->gpu_va = 0;
            memory->legacy_reservation = 0;
            memory->map_refs = 0;
            memory->active = true;
            *handle = make_handle(index, memory->generation);
            return TGPU_SUCCESS;
        }
    }
    return TGPU_ERROR_NO_MEMORY;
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
            context->async_copies[index].memory == handle) {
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
    if (memory->map_refs || pending_references_memory(context, handle)) {
        return TGPU_ERROR_BUSY;
    }
    if (vram_free(memory->physical_offset, memory->mapped_size) != 0) {
        return TGPU_ERROR_INVALID;
    }
    memory->active = false;
    memory->physical_offset = 0;
    memory->gpu_va = 0;
    memory->size = 0;
    memory->mapped_size = 0;
    memory->legacy_reservation = 0;
    memory->map_refs = 0;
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
    switch (operation->opcode) {
    case TGPU_VM_BIND_MAP:
        memory = get_memory(context, operation->memory);
        if (!memory || !operation->permissions ||
            (operation->permissions & ~TGPU_VM_PERMISSION_MASK) ||
            (operation->memory_offset & GPGPU_VM_PAGE_MASK) ||
            operation->memory_offset > memory->mapped_size ||
            operation->size > memory->mapped_size -
                              operation->memory_offset) {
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
    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        TgpuKmdContext *context = &contexts[index];
        reg_t flags;
        TgpuPendingBind *bind;
        int dependency;

        if (!context->active) {
            continue;
        }
        flags = spin_lock_irqsave(&context->vm_lock);
        if (!context->active) {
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

static int context_create(TgpuContextRequest *request)
{
    TaskControlBlock *owner = task_current();
    reg_t flags = spin_lock_irqsave(&contexts_lock);

    if (!owner) {
        spin_unlock_irqrestore(&contexts_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        if (contexts[index].active && contexts[index].owner == owner) {
            spin_unlock_irqrestore(&contexts_lock, flags);
            return TGPU_ERROR_BUSY;
        }
    }
    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        if (!contexts[index].active) {
            u32 generation = next_generation(contexts[index].generation);
            u64 root = vram_alloc_ctrl_aligned(GPGPU_VM_TABLE_ALIGN,
                                               GPGPU_VM_TABLE_ALIGN);
            DmaBuffer event_timestamps = { 0 };

            if (root == VRAM_ALLOC_FAIL) {
                spin_unlock_irqrestore(&contexts_lock, flags);
                return TGPU_ERROR_NO_MEMORY;
            }
            if (dma_alloc_pages(0, &event_timestamps) != 0) {
                vram_free_ctrl(root, GPGPU_VM_TABLE_ALIGN);
                spin_unlock_irqrestore(&contexts_lock, flags);
                return TGPU_ERROR_NO_MEMORY;
            }

            memset(&contexts[index], 0, sizeof(contexts[index]));
            contexts[index].generation = generation;
            contexts[index].owner = owner;
            contexts[index].context_id = index + 1;
            contexts[index].vm_generation = generation;
            contexts[index].vm_root = root;
            contexts[index].event_timestamps = event_timestamps;
            contexts[index].page_table_pages = 1;
            contexts[index].active = true;
            gpuva_init(&contexts[index].va_space);
            gpu_upload(root, zero_vm_table, sizeof(zero_vm_table));
            if (gpu_vm_context_program(index + 1, root, generation,
                                       true) != 0) {
                contexts[index].active = false;
                dma_free_pages(&contexts[index].event_timestamps);
                vram_free_ctrl(root, GPGPU_VM_TABLE_ALIGN);
                spin_unlock_irqrestore(&contexts_lock, flags);
                return TGPU_ERROR_INVALID;
            }
            request->context = make_handle(index, generation);
            spin_unlock_irqrestore(&contexts_lock, flags);
            return TGPU_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&contexts_lock, flags);
    return TGPU_ERROR_NO_MEMORY;
}

static int context_destroy(TgpuContextRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t context_flags;
    reg_t vm_flags;
    int status;

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    for (;;) {
        TgpuVmFence fence;

        vm_flags = spin_lock_irqsave(&context->vm_lock);
        fence = context->bind_count ? context->bind_submitted : 0;
        spin_unlock_irqrestore(&context->vm_lock, vm_flags);
        if (!fence) {
            break;
        }
        status = vm_fence_wait(context, fence);
        if (status != TGPU_SUCCESS) {
            return status;
        }
    }
    status = synchronize_context(context);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    /* Lifetime lock precedes the per-VM lock.  Mark inactive while both are
     * held so timer-IRQ progress cannot enter a half-destroyed address space. */
    context_flags = spin_lock_irqsave(&contexts_lock);
    vm_flags = spin_lock_irqsave(&context->vm_lock);
    if (!context->active || context->owner != task_current()) {
        spin_unlock_irqrestore(&context->vm_lock, vm_flags);
        spin_unlock_irqrestore(&contexts_lock, context_flags);
        return TGPU_ERROR_INVALID;
    }
    context->active = false;
    /* Keep IRQs masked until vm_lock is released.  Restoring context_flags
     * here would reopen the timer-IRQ recursion window while vm_lock is held. */
    spin_unlock_irqrestore(&contexts_lock, vm_flags);
    gpu_vm_context_program(context->context_id, context->vm_root,
                           context->vm_generation, false);
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        if (context->memory[index].active) {
            if (vram_free(context->memory[index].physical_offset,
                          context->memory[index].mapped_size) != 0) {
                spin_unlock_irqrestore(&context->vm_lock, context_flags);
                return TGPU_ERROR_INVALID;
            }
            context->memory[index].active = false;
        }
    }
    for (u32 l1 = 0; l1 < GPGPU_VM_TABLE_ENTRIES; l1++) {
        if (context->l2_table[l1] &&
            vram_free_ctrl(context->l2_table[l1],
                           GPGPU_VM_TABLE_ALIGN) != 0) {
            spin_unlock_irqrestore(&context->vm_lock, context_flags);
            return TGPU_ERROR_INVALID;
        }
        context->l2_table[l1] = 0;
    }
    if (vram_free_ctrl(context->vm_root, GPGPU_VM_TABLE_ALIGN) != 0) {
        spin_unlock_irqrestore(&context->vm_lock, context_flags);
        return TGPU_ERROR_INVALID;
    }
    context->page_table_pages = 0;
    context->vm_root = 0;
    gpuva_init(&context->va_space);
    memset(context->reservations, 0, sizeof(context->reservations));
    for (u32 index = 0; index < TGPU_MAX_HOST_REGIONS; index++) {
        TgpuKmdHostMemory *host = &context->host_memory[index];

        if (!host->active) {
            continue;
        }
        if (host->allocated) {
            PageTable_unmap_range(&context->owner->pagetable,
                                  host->user_ptr, host->mapped_size);
            dma_free_pages(&host->buffer);
        }
        memset(host, 0, sizeof(*host));
    }
    dma_free_pages(&context->event_timestamps);
    memset(&context->event_timestamps, 0,
           sizeof(context->event_timestamps));
    context->owner = NULL;
    printk("GPUVM DESTROY PASS context=%d pt_pages=%d bos=0 vmas=%d\n",
           context->context_id, context->page_table_pages,
           context->va_space.node_count);
    spin_unlock_irqrestore(&context->vm_lock, context_flags);
    return TGPU_SUCCESS;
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
    generation = next_generation(host->generation);
    memset(host, 0, sizeof(*host));
    host->generation = generation;
    host->active = true;
    host->allocated = true;
    spin_unlock_irqrestore(&context->vm_lock, flags);

    user_ptr = TGPU_HOST_VA_BASE +
        (u64)(context->context_id - 1U) * TGPU_HOST_CONTEXT_STRIDE +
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
    u32 slot;
    u32 generation;
    reg_t flags;

    if (!context || request->flags || request->host_memory ||
        !request->user_ptr || !request->size ||
        request->size > GPGPU_DMA_MAX_BYTES ||
        PageTable_user_range(&context->owner->pagetable,
                             request->user_ptr, request->size,
                             PTE_R | PTE_W, &physical,
                             &contiguous) != 0) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    for (slot = 0; slot < TGPU_MAX_HOST_REGIONS; slot++) {
        TgpuKmdHostMemory *current = &context->host_memory[slot];
        u64 start = request->user_ptr;
        u64 end = start + request->size;

        if (current->active && start < current->user_ptr + current->size &&
            current->user_ptr < end) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_BUSY;
        }
        if (!host && !current->active) {
            host = current;
        }
    }
    if (!host) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_NO_MEMORY;
    }
    slot = host - context->host_memory;
    generation = next_generation(host->generation);
    memset(host, 0, sizeof(*host));
    host->active = true;
    host->generation = generation;
    host->physically_contiguous = contiguous;
    host->user_ptr = request->user_ptr;
    host->size = request->size;
    host->mapped_size = PGROUNDUP(
        (request->user_ptr & (PAGE_SIZE - 1)) + request->size);
    host->physical_address = physical;
    request->host_memory = make_handle(slot, generation);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
}

static int host_release(TgpuHostMemoryRequest *request, bool allocated)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdHostMemory *host;
    DmaBuffer buffer = { 0 };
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
    if (host->inflight) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    generation = host->generation;
    user_ptr = host->user_ptr;
    mapped_size = host->mapped_size;
    buffer = host->buffer;
    memset(host, 0, sizeof(*host));
    host->generation = generation;
    spin_unlock_irqrestore(&context->vm_lock, flags);

    if (allocated) {
        PageTable_unmap_range(&context->owner->pagetable,
                              user_ptr, mapped_size);
        dma_free_pages(&buffer);
    }
    return TGPU_SUCCESS;
}

static int memory_alloc(TgpuMemoryRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuVmBindOp operation;
    TgpuVmFence fence;
    TgpuMemory handle;
    TgpuVaReservation reservation;
    u64 address = 0;
    int status;
    reg_t flags;

    if (!context || !request->size) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    /* reservation_create mutates the published VA tree.  A pending bind owns
     * a snapshot that will replace that tree at commit, so legacy malloc must
     * not insert a reservation behind the snapshot. */
    if (context->bind_count) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_BUSY;
    }
    status = reservation_create(context, &address, request->size,
                                GPGPU_VM_PAGE_SIZE, 0, &reservation);
    if (status != TGPU_SUCCESS) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    status = memory_create_object(context, request->size, false, &handle);
    if (status != TGPU_SUCCESS) {
        reservation_destroy(context, reservation);
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return status;
    }
    operation = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_MAP,
        .memory = handle,
        .permissions = TGPU_VM_READ | TGPU_VM_WRITE,
        .va = address,
        .size = align_up_vm(request->size),
    };
    status = vm_enqueue_bind_locked(context, &operation, 1, 0, &fence);
    if (status != TGPU_SUCCESS) {
        memory_destroy_object(context, handle);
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
    TgpuKmdMemory *memory = get_memory(context, handle);
    if (!memory) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    memory->gpu_va = address;
    memory->legacy_reservation = reservation;
    request->device_ptr = address;
    request->memory = handle;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;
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
    if (!memory->legacy_reservation || !memory->gpu_va) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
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
    u64 copied = 0;
    int status;

    if (!memory || !request->size ||
        (request->memory_offset & 3) ||
        request->memory_offset > memory->size ||
        request->size > memory->size - request->memory_offset ||
        (request->kind != TGPU_MEMCPY_HOST_TO_DEVICE &&
         request->kind != TGPU_MEMCPY_DEVICE_TO_HOST)) {
        return TGPU_ERROR_INVALID;
    }
    status = synchronize_context(context);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    while (copied < request->size) {
        u32 chunk = request->size - copied > TGPU_DMA_BOUNCE_SIZE
                  ? TGPU_DMA_BOUNCE_SIZE
                  : (u32)(request->size - copied);
        u32 dma_size = (chunk + 3) & ~3U;
        u64 device_offset = memory->physical_offset +
                            request->memory_offset + copied;

        if (request->kind == TGPU_MEMCPY_HOST_TO_DEVICE) {
            memset(dma_bounce, 0, dma_size);
            if (copy_from_user(dma_bounce, request->user_ptr + copied,
                               chunk) != 0) {
                return TGPU_ERROR_INVALID;
            }
        }
        status = gpu_dma_copy((u64)dma_bounce, device_offset, dma_size,
                              request->kind ==
                                  TGPU_MEMCPY_HOST_TO_DEVICE,
                              TGPU_TIMEOUT_DEFAULT);
        if (status != TGPU_SUCCESS) {
            return status;
        }
        if (request->kind == TGPU_MEMCPY_DEVICE_TO_HOST &&
            copy_to_user(request->user_ptr + copied, dma_bounce,
                         chunk) != 0) {
            return TGPU_ERROR_INVALID;
        }
        copied += chunk;
    }
    return TGPU_SUCCESS;
}

static int async_copy_finalize_through(TgpuKmdContext *context,
                                       u64 seqno, bool copy_to_host)
{
    int first_error = TGPU_SUCCESS;
    bool saw_not_ready = false;

    if (!context || !seqno) {
        return TGPU_SUCCESS;
    }
    for (u32 index = 0; index < TGPU_ASYNC_COPY_SLOTS; index++) {
        TgpuAsyncCopy completed;
        int status;
        reg_t flags = spin_lock_irqsave(&context->vm_lock);
        TgpuAsyncCopy *copy = &context->async_copies[index];

        if (!copy->active || !copy->submitted ||
            copy->fence.seqno > seqno) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            continue;
        }
        status = copy_to_host ? query_optional_fence(&copy->fence)
                              : TGPU_ERROR_EXECUTION;
        if (status == TGPU_ERROR_NOT_READY) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            saw_not_ready = true;
            continue;
        }
        completed = *copy;
        host_region_put_locked(context, completed.host_region_index);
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
        if (first_error == TGPU_SUCCESS && status < TGPU_SUCCESS) {
            first_error = status;
        }
    }
    return first_error != TGPU_SUCCESS ? first_error :
           saw_not_ready ? TGPU_ERROR_NOT_READY : TGPU_SUCCESS;
}

static int memory_copy_async(TgpuMemcpyAsyncRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *memory;
    TgpuKmdHostMemory *host;
    TgpuStreamQueue *stream_queue;
    TgpuAsyncCopy *copy = NULL;
    GPGPUCommand command;
    void *cpu_addr = NULL;
    u64 phys_addr = 0;
    u32 dma_size;
    u32 first_page = 0;
    u32 page_count = 0;
    u64 device_offset;
    u64 ticket = 0;
    u32 host_index = 0;
    reg_t flags;
    int status;

    if (!context || request->reserved || !request->user_ptr ||
        !request->size || request->size > GPGPU_DMA_MAX_BYTES ||
        (request->kind != TGPU_MEMCPY_HOST_TO_DEVICE &&
         request->kind != TGPU_MEMCPY_DEVICE_TO_HOST)) {
        return TGPU_ERROR_INVALID;
    }
    status = async_copy_finalize_through(context, ~(u64)0, true);
    if (status < TGPU_SUCCESS) {
        return status;
    }
    dma_size = (u32)request->size;
    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, request->memory);
    stream_queue = get_stream_queue(context, request->stream);
    if (!memory || !stream_queue ||
        request->memory_offset > memory->size ||
        request->size > memory->size - request->memory_offset ||
        memory->physical_offset + request->memory_offset >
            ~(u64)0 - dma_size ||
        dma_size > memory->size - request->memory_offset) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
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
    device_offset = memory->physical_offset + request->memory_offset;
    memset(copy, 0, sizeof(*copy));
    copy->active = true;
    copy->kind = request->kind;
    copy->memory = request->memory;
    copy->stream = request->stream;
    copy->user_ptr = request->user_ptr;
    copy->size = request->size;
    copy->dma_size = dma_size;
    copy->width = dma_size;
    copy->height = 1;
    copy->host_pitch = dma_size;
    copy->host_region_index = -1;
    host = find_host_range(context, request->user_ptr,
                           request->size, &host_index);
    if (host) {
        host->inflight++;
        copy->host_region_index = host_index;
        if (host->physically_contiguous) {
            copy->direct = true;
            phys_addr = host->physical_address +
                        (request->user_ptr - host->user_ptr);
        }
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);

    /* Page allocation and user copies can touch megabytes.  They must not
     * run with vm_lock held and local interrupts masked.  The reserved,
     * non-submitted slot pins the BO lifetime while this syscall prepares
     * its KMD-owned staging range. */
    if (!copy->direct) {
        status = async_dma_alloc(dma_size, &first_page, &page_count,
                                 &phys_addr, &cpu_addr);
        if (status != TGPU_SUCCESS) {
            goto abort_slot;
        }
        memset(cpu_addr, 0, dma_size);
        if (request->kind == TGPU_MEMCPY_HOST_TO_DEVICE &&
            copy_from_user(cpu_addr, request->user_ptr,
                           request->size) != 0) {
            status = TGPU_ERROR_INVALID;
            goto abort_staging;
        }
    }

    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, request->memory);
    stream_queue = get_stream_queue(context, request->stream);
    if (!copy->active || copy->submitted || !memory || !stream_queue ||
        memory->physical_offset + request->memory_offset != device_offset) {
        host_region_put_locked(context, copy->host_region_index);
        memset(copy, 0, sizeof(*copy));
        spin_unlock_irqrestore(&context->vm_lock, flags);
        status = TGPU_ERROR_STALE;
        goto abort_staging_only;
    }
    copy->pool_page = first_page;
    copy->pool_pages = page_count;
    memset(&command, 0, sizeof(command));
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = phys_addr;
    command.kernel_args = device_offset;
    command.grid_dim[0] = dma_size;
    command.flags = GPGPU_CMD_FLAG_VM | context->context_id;
    if (request->kind == TGPU_MEMCPY_DEVICE_TO_HOST) {
        command.flags |= GPGPU_CMD_FLAG_DMA_FROM_VRAM;
    }
    status = stream_enqueue_command_locked(
        context, request->stream, &command,
        (int)(copy - context->async_copies), &ticket);
    if (status != TGPU_SUCCESS) {
        host_region_put_locked(context, copy->host_region_index);
        memset(copy, 0, sizeof(*copy));
        spin_unlock_irqrestore(&context->vm_lock, flags);
        goto abort_staging_only;
    }
    /* A software-queued copy may not own a hardware seqno yet.  Never
     * report the previous work item's fence as if it belonged to this copy.
     * The public completion contract is the stream timeline; this field is
     * diagnostics-only and remains zero until this ticket is published. */
    request->fence_seqno = stream_queue->submitted_ticket >= ticket
                         ? stream_queue->last_fence.seqno : 0;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;

abort_staging:
    async_dma_free(first_page, page_count);
abort_slot:
    flags = spin_lock_irqsave(&context->vm_lock);
    if (copy->active && !copy->submitted) {
        host_region_put_locked(context, copy->host_region_index);
        memset(copy, 0, sizeof(*copy));
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;

abort_staging_only:
    async_dma_free(first_page, page_count);
    return status;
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
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *memory;
    TgpuKmdHostMemory *host;
    TgpuStreamQueue *stream_queue;
    TgpuAsyncCopy *copy = NULL;
    GPGPUCommand command;
    void *cpu_addr = NULL;
    u64 phys_addr = 0;
    u64 host_span;
    u64 memory_span;
    u64 staging_size;
    u64 device_offset;
    u64 ticket = 0;
    u32 first_page = 0;
    u32 page_count = 0;
    u32 host_index = 0;
    u32 guest_pitch;
    reg_t flags;
    int status;

    if (!context || request->reserved || !request->user_ptr ||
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
    staging_size = request->width * request->height;
    status = async_copy_finalize_through(context, ~(u64)0, true);
    if (status < TGPU_SUCCESS) {
        return status;
    }

    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, request->memory);
    stream_queue = get_stream_queue(context, request->stream);
    if (!memory || !stream_queue ||
        request->memory_offset > memory->size ||
        memory_span > memory->size - request->memory_offset ||
        memory->physical_offset + request->memory_offset <
            memory->physical_offset) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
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
    device_offset = memory->physical_offset + request->memory_offset;
    memset(copy, 0, sizeof(*copy));
    copy->active = true;
    copy->kind = request->kind;
    copy->memory = request->memory;
    copy->stream = request->stream;
    copy->user_ptr = request->user_ptr;
    copy->size = staging_size;
    copy->dma_size = staging_size;
    copy->width = request->width;
    copy->height = request->height;
    copy->host_pitch = request->host_pitch;
    copy->host_region_index = -1;
    host = find_host_range(context, request->user_ptr,
                           host_span, &host_index);
    if (host) {
        host->inflight++;
        copy->host_region_index = host_index;
        if (host->physically_contiguous) {
            copy->direct = true;
            phys_addr = host->physical_address +
                        (request->user_ptr - host->user_ptr);
        }
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);

    guest_pitch = copy->direct ? (u32)request->host_pitch
                               : (u32)request->width;
    if (!copy->direct) {
        status = async_dma_alloc((u32)staging_size,
                                 &first_page, &page_count,
                                 &phys_addr, &cpu_addr);
        if (status != TGPU_SUCCESS) {
            goto abort_slot;
        }
        memset(cpu_addr, 0, staging_size);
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
        host_region_put_locked(context, copy->host_region_index);
        memset(copy, 0, sizeof(*copy));
        spin_unlock_irqrestore(&context->vm_lock, flags);
        status = TGPU_ERROR_STALE;
        goto abort_staging_only;
    }
    copy->pool_page = first_page;
    copy->pool_pages = page_count;
    memset(&command, 0, sizeof(command));
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA_2D;
    command.kernel_addr = phys_addr;
    command.kernel_args = device_offset;
    command.grid_dim[0] = request->width;
    command.grid_dim[1] = request->height;
    command.grid_dim[2] = guest_pitch;
    command.block_dim[0] = request->memory_pitch;
    command.flags = GPGPU_CMD_FLAG_VM | context->context_id;
    if (request->kind == TGPU_MEMCPY_DEVICE_TO_HOST) {
        command.flags |= GPGPU_CMD_FLAG_DMA_FROM_VRAM;
    }
    status = stream_enqueue_command_locked(
        context, request->stream, &command,
        (int)(copy - context->async_copies), &ticket);
    if (status != TGPU_SUCCESS) {
        host_region_put_locked(context, copy->host_region_index);
        memset(copy, 0, sizeof(*copy));
        spin_unlock_irqrestore(&context->vm_lock, flags);
        goto abort_staging_only;
    }
    request->fence_seqno = stream_queue->submitted_ticket >= ticket
                         ? stream_queue->last_fence.seqno : 0;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;

abort_staging:
    async_dma_free(first_page, page_count);
abort_slot:
    flags = spin_lock_irqsave(&context->vm_lock);
    if (copy->active && !copy->submitted) {
        host_region_put_locked(context, copy->host_region_index);
        memset(copy, 0, sizeof(*copy));
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;

abort_staging_only:
    if (page_count) {
        async_dma_free(first_page, page_count);
    }
    return status;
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
            stream->generation = next_generation(stream->generation);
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

static int stream_query(TgpuStreamRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuTimelinePoint point;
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
    point = stream_queue_point(request->stream, queue);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    status = timeline_point_query(context, &point, &fence);
    if (status == TGPU_SUCCESS) {
        status = async_copy_finalize_through(context, fence.seqno, true);
    } else if (status < TGPU_SUCCESS) {
        async_copy_finalize_through(context, fence.seqno, false);
    }
    return status;
}

static int stream_synchronize(TgpuStreamRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuTimelinePoint point;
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
    point = stream_queue_point(request->stream, queue);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    status = timeline_point_wait(context, &point, &fence);
    {
        int finalize = async_copy_finalize_through(
            context, fence.seqno, status == TGPU_SUCCESS);

        if (status == TGPU_SUCCESS && finalize != TGPU_SUCCESS) {
            status = finalize;
        }
    }
    return status;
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
        event->point.reset_generation != gpu_reset_generation()) {
        spin_unlock_irqrestore(&context->vm_lock, lock_flags);
        return TGPU_ERROR_STALE;
    }
    if (event->point.ticket) {
        bool merged = false;

        for (u32 index = 0; index < queue->pending_dependency_count;
             index++) {
            TgpuTimelinePoint *pending =
                &queue->pending_dependencies[index];

            if (pending->stream == event->point.stream &&
                pending->stream_generation ==
                    event->point.stream_generation) {
                if (event->point.ticket > pending->ticket) {
                    *pending = event->point;
                }
                merged = true;
                break;
            }
        }
        if (!merged) {
            if (queue->pending_dependency_count >=
                TGPU_DEVICE_SYNC_MAX_FENCES) {
                spin_unlock_irqrestore(&context->vm_lock, lock_flags);
                return TGPU_ERROR_BUSY;
            }
            queue->pending_dependencies[
                queue->pending_dependency_count++] = event->point;
        }
    }
    stream_schedule_context_locked(context);
    spin_unlock_irqrestore(&context->vm_lock, lock_flags);
    return TGPU_SUCCESS;
}

static int kernel_offset(u32 kernel_id, u64 *offset)
{
    const GpuKernelBlob *blob;
    size_t size;

    if (kernel_id >= GPU_KERNEL_COUNT || !offset) {
        return TGPU_ERROR_INVALID;
    }
    if (!kernel_uploaded[kernel_id]) {
        blob = gpu_kernel_blob((GpuKernelId)kernel_id);
        if (!blob || blob->end <= blob->start) {
            return TGPU_ERROR_INVALID;
        }
        size = (size_t)blob->end - (size_t)blob->start;
        kernel_offsets[kernel_id] = vram_alloc_ctrl(size);
        if (kernel_offsets[kernel_id] == VRAM_ALLOC_FAIL) {
            return TGPU_ERROR_NO_MEMORY;
        }
        gpu_upload(kernel_offsets[kernel_id], blob->start, size);
        kernel_uploaded[kernel_id] = true;
    }
    *offset = kernel_offsets[kernel_id];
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
    status = kernel_offset(request->kernel_id, &offset);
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
        context, request->stream, &command, -1, NULL);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}

void gpu_umd_vm_restore(void)
{
    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        if (contexts[index].active) {
            gpu_vm_context_program(contexts[index].context_id,
                                   contexts[index].vm_root,
                                   contexts[index].vm_generation, true);
        }
    }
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
            event->generation = next_generation(event->generation);
            event->flags = request->flags;
            event->record_generation = 0;
            event->recorded = false;
            event->timestamp_valid = false;
            event->timestamp_ns = 0;
            memset(&event->point, 0, sizeof(event->point));
            event->status = TGPU_SUCCESS;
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
    event->active = false;
    event->recorded = false;
    event->timestamp_valid = false;
    event->timestamp_ns = 0;
    memset(&event->point, 0, sizeof(event->point));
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
        context, request->stream, request->event, event);
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;
}

static int event_query(TgpuEventRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *event;
    TgpuTimelinePoint point;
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
    status = event->status;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    if (status == TGPU_SUCCESS && point.ticket) {
        status = timeline_point_query(context, &point, &fence);
    }
    if (status == TGPU_SUCCESS) {
        status = async_copy_finalize_through(context, fence.seqno, true);
    } else if (status < TGPU_SUCCESS) {
        async_copy_finalize_through(context, fence.seqno, false);
    }
    return status;
}

static int event_synchronize(TgpuEventRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *event;
    TgpuTimelinePoint point;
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
    status = event->status;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    if (status == TGPU_SUCCESS && point.ticket) {
        status = timeline_point_wait(context, &point, &fence);
    }
    {
        int finalize = async_copy_finalize_through(
            context, fence.seqno, status == TGPU_SUCCESS);

        if (status == TGPU_SUCCESS && finalize != TGPU_SUCCESS) {
            status = finalize;
        }
    }
    return status;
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

static size_t operation_size(u32 operation)
{
    switch (operation) {
    case TGPU_OP_DEVICE_GET:
        return sizeof(TgpuDeviceProperties);
    case TGPU_OP_CONTEXT_CREATE:
    case TGPU_OP_CONTEXT_DESTROY:
        return sizeof(TgpuContextRequest);
    case TGPU_OP_MEMORY_ALLOC:
    case TGPU_OP_MEMORY_FREE:
        return sizeof(TgpuMemoryRequest);
    case TGPU_OP_MEMCPY:
        return sizeof(TgpuMemcpyRequest);
    case TGPU_OP_MEMCPY_ASYNC:
        return sizeof(TgpuMemcpyAsyncRequest);
    case TGPU_OP_MEMCPY_2D_ASYNC:
        return sizeof(TgpuMemcpy2DAsyncRequest);
    case TGPU_OP_HOST_ALLOC:
    case TGPU_OP_HOST_FREE:
    case TGPU_OP_HOST_REGISTER:
    case TGPU_OP_HOST_UNREGISTER:
        return sizeof(TgpuHostMemoryRequest);
    case TGPU_OP_STREAM_CREATE:
    case TGPU_OP_STREAM_DESTROY:
    case TGPU_OP_STREAM_QUERY:
    case TGPU_OP_STREAM_SYNCHRONIZE:
        return sizeof(TgpuStreamRequest);
    case TGPU_OP_STREAM_CREATE_CONFIG:
    case TGPU_OP_STREAM_GET_FLAGS:
    case TGPU_OP_STREAM_GET_PRIORITY:
    case TGPU_OP_STREAM_PRIORITY_RANGE:
        return sizeof(TgpuStreamConfigRequest);
    case TGPU_OP_STREAM_WAIT_EVENT:
        return sizeof(TgpuStreamWaitEventRequest);
    case TGPU_OP_KERNEL_LAUNCH:
        return sizeof(TgpuLaunchRequest);
    case TGPU_OP_EVENT_CREATE:
    case TGPU_OP_EVENT_DESTROY:
    case TGPU_OP_EVENT_RECORD:
    case TGPU_OP_EVENT_QUERY:
    case TGPU_OP_EVENT_SYNCHRONIZE:
        return sizeof(TgpuEventRequest);
    case TGPU_OP_EVENT_CREATE_FLAGS:
        return sizeof(TgpuEventCreateRequest);
    case TGPU_OP_EVENT_ELAPSED_TIME:
        return sizeof(TgpuEventElapsedTimeRequest);
    case TGPU_OP_VA_RESERVE:
    case TGPU_OP_VA_FREE:
        return sizeof(TgpuVaRequest);
    case TGPU_OP_MEM_CREATE:
    case TGPU_OP_MEM_DESTROY:
        return sizeof(TgpuMemoryCreateRequest);
    case TGPU_OP_VM_BIND:
        return sizeof(TgpuVmBindRequest);
    case TGPU_OP_VM_BIND_QUERY:
    case TGPU_OP_VM_BIND_WAIT:
        return sizeof(TgpuVmFenceRequest);
    case TGPU_OP_VM_STATS:
        return sizeof(TgpuVmStats);
    case TGPU_OP_DEVICE_SYNCHRONIZE:
        return sizeof(TgpuDeviceSynchronizeRequest);
    default:
        return 0;
    }
}

int gpu_umd_syscall(u32 operation, u64 user_request, size_t request_size)
{
    TgpuRequest request;
    size_t expected = operation_size(operation);
    int status;

    if (!expected || request_size != expected ||
        copy_from_user(&request, user_request, expected) != 0 ||
        request.properties.version != TGPU_UAPI_VERSION) {
        return TGPU_ERROR_INVALID;
    }
    switch (operation) {
    case TGPU_OP_DEVICE_GET:
        request.properties.abi_version = GPGPU_ABI_VERSION;
        request.properties.vram_size = g_gpu.bar[2].size;
        request.properties.max_threads_per_block =
            GPGPU_MAX_THREADS_PER_BLOCK;
        request.properties.max_grid_blocks = GPGPU_MAX_GRID_BLOCKS;
        request.properties.max_shared_memory = GPGPU_MAX_SHARED_MEM;
        request.properties.ring_entries = 64;
        request.properties.async_engine = 1;
        request.properties.vm_bind_max_ops = TGPU_VM_BIND_MAX_OPS;
        request.properties.gpu_page_size = GPGPU_VM_PAGE_SIZE;
        request.properties.gpu_va_bits = 32;
        request.properties.capabilities = TGPU_CAP_GPUVA |
            TGPU_CAP_ASYNC_VM_BIND | TGPU_CAP_RANGE_TLB_INV |
            TGPU_CAP_VM_PROTECT | TGPU_CAP_DEVICE_SYNC |
            TGPU_CAP_ASYNC_MEMCPY | TGPU_CAP_STREAM_CONFIG |
            TGPU_CAP_STREAM_WAIT_EVENT |
            TGPU_CAP_STREAM_DEFERRED_DESTROY |
            TGPU_CAP_MEMCPY_2D_ASYNC | TGPU_CAP_HOST_PINNED |
            TGPU_CAP_EVENT_MARKER | TGPU_CAP_EVENT_TIMING;
        request.properties.reserved = 0;
        status = TGPU_SUCCESS;
        break;
    case TGPU_OP_CONTEXT_CREATE:
        status = context_create(&request.context);
        break;
    case TGPU_OP_CONTEXT_DESTROY:
        status = context_destroy(&request.context);
        break;
    case TGPU_OP_MEMORY_ALLOC:
        status = memory_alloc(&request.memory);
        break;
    case TGPU_OP_MEMORY_FREE:
        status = memory_free(&request.memory);
        break;
    case TGPU_OP_MEMCPY:
        status = memory_copy(&request.memcpy);
        break;
    case TGPU_OP_MEMCPY_ASYNC:
        status = memory_copy_async(&request.memcpy_async);
        break;
    case TGPU_OP_MEMCPY_2D_ASYNC:
        status = memory_copy_2d_async(&request.memcpy_2d_async);
        break;
    case TGPU_OP_HOST_ALLOC:
        status = host_alloc(&request.host_memory);
        break;
    case TGPU_OP_HOST_FREE:
        status = host_release(&request.host_memory, true);
        break;
    case TGPU_OP_HOST_REGISTER:
        status = host_register(&request.host_memory);
        break;
    case TGPU_OP_HOST_UNREGISTER:
        status = host_release(&request.host_memory, false);
        break;
    case TGPU_OP_STREAM_CREATE:
        status = stream_create(&request.stream);
        break;
    case TGPU_OP_STREAM_DESTROY:
        status = stream_destroy(&request.stream);
        break;
    case TGPU_OP_STREAM_QUERY:
        status = stream_query(&request.stream);
        break;
    case TGPU_OP_STREAM_SYNCHRONIZE:
        status = stream_synchronize(&request.stream);
        break;
    case TGPU_OP_STREAM_CREATE_CONFIG:
        status = stream_create_config(&request.stream_config);
        break;
    case TGPU_OP_STREAM_GET_FLAGS:
        status = stream_get_flags(&request.stream_config);
        break;
    case TGPU_OP_STREAM_GET_PRIORITY:
        status = stream_get_priority(&request.stream_config);
        break;
    case TGPU_OP_STREAM_WAIT_EVENT:
        status = stream_wait_event(&request.stream_wait_event);
        break;
    case TGPU_OP_STREAM_PRIORITY_RANGE:
        status = stream_priority_range(&request.stream_config);
        break;
    case TGPU_OP_KERNEL_LAUNCH:
        status = kernel_launch(&request.launch);
        break;
    case TGPU_OP_EVENT_CREATE:
        status = event_create(&request.event);
        break;
    case TGPU_OP_EVENT_DESTROY:
        status = event_destroy(&request.event);
        break;
    case TGPU_OP_EVENT_RECORD:
        status = event_record(&request.event);
        break;
    case TGPU_OP_EVENT_QUERY:
        status = event_query(&request.event);
        break;
    case TGPU_OP_EVENT_SYNCHRONIZE:
        status = event_synchronize(&request.event);
        break;
    case TGPU_OP_EVENT_CREATE_FLAGS:
        status = event_create_with_flags(&request.event_create);
        break;
    case TGPU_OP_EVENT_ELAPSED_TIME:
        status = event_elapsed_time(&request.event_elapsed);
        break;
    case TGPU_OP_VA_RESERVE:
        status = va_reserve_request(&request.va);
        break;
    case TGPU_OP_VA_FREE:
        status = va_free_request(&request.va);
        break;
    case TGPU_OP_MEM_CREATE:
        status = memory_create_request(&request.memory_create);
        break;
    case TGPU_OP_MEM_DESTROY:
        status = memory_destroy_request(&request.memory_create);
        break;
    case TGPU_OP_VM_BIND:
        status = vm_bind_request(&request.vm_bind);
        break;
    case TGPU_OP_VM_BIND_QUERY:
        status = vm_fence_query(get_context(request.vm_fence.context),
                                request.vm_fence.fence);
        break;
    case TGPU_OP_VM_BIND_WAIT:
        status = vm_fence_wait(get_context(request.vm_fence.context),
                               request.vm_fence.fence);
        break;
    case TGPU_OP_VM_STATS:
        status = vm_stats_request(&request.vm_stats);
        break;
    case TGPU_OP_DEVICE_SYNCHRONIZE:
        status = synchronize_context_info(
            get_context(request.device_sync.context),
            &request.device_sync);
        break;
    default:
        status = TGPU_ERROR_INVALID;
        break;
    }
    if (status >= TGPU_SUCCESS &&
        copy_to_user(user_request, &request, expected) != 0) {
        return TGPU_ERROR_INVALID;
    }
    return status;
}
