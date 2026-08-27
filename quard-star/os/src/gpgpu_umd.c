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
#define TGPU_ASYNC_DMA_POOL_ORDER 12U
#define TGPU_ASYNC_DMA_POOL_PAGES (1U << TGPU_ASYNC_DMA_POOL_ORDER)
#define TGPU_ASYNC_DMA_BITMAP_WORDS (TGPU_ASYNC_DMA_POOL_PAGES / 32U)
#define TGPU_HANDLE_INDEX_MASK 0xffU
#define TGPU_DMA_BOUNCE_SIZE 4096U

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
    bool active;
    u32 generation;
    GpuFence fence;
} TgpuKmdStream;

typedef struct {
    bool active;
    u32 generation;
    GpuFence fence;
} TgpuKmdEvent;

typedef struct {
    bool active;
    bool submitted;
    u32 kind;
    TgpuMemory memory;
    TgpuStream stream;
    u32 pool_page;
    u32 pool_pages;
    u64 user_ptr;
    u64 size;
    u32 dma_size;
    GpuFence fence;
} TgpuAsyncCopy;

typedef struct {
    bool active;
    TgpuVmFence fence;
    TgpuVmFence input_fence;
    GpuFence execution_fence;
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
    GpuFence default_fence;
    TgpuKmdMemory memory[TGPU_MAX_MEMORY_OBJECTS];
    TgpuKmdStream streams[TGPU_MAX_STREAMS];
    TgpuKmdEvent events[TGPU_MAX_EVENTS];
    TgpuAsyncCopy async_copies[TGPU_ASYNC_COPY_SLOTS];
    bool kernel_mapped[GPU_KERNEL_COUNT];
} TgpuKmdContext;

typedef struct {
    GpuFence fences[TGPU_DEVICE_SYNC_MAX_FENCES];
    u32 fence_count;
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
    TgpuStreamRequest stream;
    TgpuLaunchRequest launch;
    TgpuEventRequest event;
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

static GpuFence vm_latest_execution_fence(TgpuKmdContext *context)
{
    GpuFence latest = context->default_fence;

    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        if (context->streams[index].active &&
            context->streams[index].fence.seqno > latest.seqno) {
            latest = context->streams[index].fence;
        }
    }
    return latest;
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

static GpuFence *get_stream_fence(TgpuKmdContext *context,
                                  TgpuStream handle)
{
    u32 index;
    u32 generation;

    if (!context) {
        return NULL;
    }
    if (handle == TGPU_STREAM_DEFAULT) {
        return &context->default_fence;
    }
    if (decode_handle(handle, TGPU_MAX_STREAMS,
                      &index, &generation) != 0 ||
        !context->streams[index].active ||
        context->streams[index].generation != generation) {
        return NULL;
    }
    return &context->streams[index].fence;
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
    snapshot->reset_generation = gpu_reset_generation();
    if (context->default_fence.seqno) {
        snapshot->fences[snapshot->fence_count++] =
            context->default_fence;
        snapshot->max_seqno = context->default_fence.seqno;
    }
    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        if (context->streams[index].active &&
            context->streams[index].fence.seqno) {
            snapshot->fences[snapshot->fence_count++] =
                context->streams[index].fence;
            if (context->streams[index].fence.seqno >
                snapshot->max_seqno) {
                snapshot->max_seqno =
                    context->streams[index].fence.seqno;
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

    for (u32 index = 0; index < snapshot->fence_count; index++) {
        int status = wait_optional_fence(&snapshot->fences[index]);

        if (first_error == TGPU_SUCCESS && status != TGPU_SUCCESS) {
            first_error = status;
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
        request->stream_fence_count = snapshot.fence_count;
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
    bind->execution_fence = vm_latest_execution_fence(context);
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

        if (!context->active || !context->bind_count) {
            continue;
        }
        flags = spin_lock_irqsave(&context->vm_lock);
        if (!context->active || !context->bind_count) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            continue;
        }
        bind = &context->binds[context->bind_head];
        if (bind->input_fence > context->bind_completed) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            continue;
        }
        dependency = query_optional_fence(&bind->execution_fence);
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

            if (root == VRAM_ALLOC_FAIL) {
                spin_unlock_irqrestore(&contexts_lock, flags);
                return TGPU_ERROR_NO_MEMORY;
            }

            memset(&contexts[index], 0, sizeof(contexts[index]));
            contexts[index].generation = generation;
            contexts[index].owner = owner;
            contexts[index].context_id = index + 1;
            contexts[index].vm_generation = generation;
            contexts[index].vm_root = root;
            contexts[index].page_table_pages = 1;
            contexts[index].active = true;
            gpuva_init(&contexts[index].va_space);
            gpu_upload(root, zero_vm_table, sizeof(zero_vm_table));
            if (gpu_vm_context_program(index + 1, root, generation,
                                       true) != 0) {
                contexts[index].active = false;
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
    context->owner = NULL;
    printk("GPUVM DESTROY PASS context=%d pt_pages=%d bos=0 vmas=%d\n",
           context->context_id, context->page_table_pages,
           context->va_space.node_count);
    spin_unlock_irqrestore(&context->vm_lock, context_flags);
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
        memset(copy, 0, sizeof(*copy));
        spin_unlock_irqrestore(&context->vm_lock, flags);

        if (status == TGPU_SUCCESS && copy_to_host &&
            completed.kind == TGPU_MEMCPY_DEVICE_TO_HOST) {
            const void *source = (u8 *)async_dma_pool.cpu_addr +
                (u64)completed.pool_page * PAGE_SIZE;

            if (copy_to_user(completed.user_ptr, source,
                             completed.size) != 0) {
                status = TGPU_ERROR_INVALID;
            }
        }
        async_dma_free(completed.pool_page, completed.pool_pages);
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
    GpuFence *stream_fence;
    TgpuAsyncCopy *copy = NULL;
    void *cpu_addr = NULL;
    u64 phys_addr = 0;
    u32 dma_size;
    u32 first_page = 0;
    u32 page_count = 0;
    u64 device_offset;
    reg_t flags;
    int status;

    if (!context || request->reserved || !request->user_ptr ||
        !request->size || request->size > GPGPU_DMA_MAX_BYTES ||
        (request->memory_offset & 3) ||
        (request->kind != TGPU_MEMCPY_HOST_TO_DEVICE &&
         request->kind != TGPU_MEMCPY_DEVICE_TO_HOST)) {
        return TGPU_ERROR_INVALID;
    }
    status = async_copy_finalize_through(context, ~(u64)0, true);
    if (status < TGPU_SUCCESS) {
        return status;
    }
    dma_size = ((u32)request->size + 3U) & ~3U;
    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, request->memory);
    stream_fence = get_stream_fence(context, request->stream);
    if (!memory || !stream_fence ||
        request->memory_offset > memory->size ||
        request->size > memory->size - request->memory_offset ||
        memory->physical_offset + request->memory_offset >
            ~(u64)0 - dma_size) {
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
    spin_unlock_irqrestore(&context->vm_lock, flags);

    /* Page allocation and user copies can touch megabytes.  They must not
     * run with vm_lock held and local interrupts masked.  The reserved,
     * non-submitted slot pins the BO lifetime while this syscall prepares
     * its KMD-owned staging range. */
    status = async_dma_alloc(dma_size, &first_page, &page_count,
                             &phys_addr, &cpu_addr);
    if (status != TGPU_SUCCESS) {
        goto abort_slot;
    }
    memset(cpu_addr, 0, dma_size);
    if (request->kind == TGPU_MEMCPY_HOST_TO_DEVICE &&
        copy_from_user(cpu_addr, request->user_ptr, request->size) != 0) {
        status = TGPU_ERROR_INVALID;
        goto abort_staging;
    }

    flags = spin_lock_irqsave(&context->vm_lock);
    memory = get_memory(context, request->memory);
    stream_fence = get_stream_fence(context, request->stream);
    if (!copy->active || copy->submitted || !memory || !stream_fence ||
        memory->physical_offset + request->memory_offset != device_offset) {
        memset(copy, 0, sizeof(*copy));
        spin_unlock_irqrestore(&context->vm_lock, flags);
        status = TGPU_ERROR_STALE;
        goto abort_staging_only;
    }
    copy->pool_page = first_page;
    copy->pool_pages = page_count;
    status = gpu_submit_dma(
        phys_addr, device_offset,
        dma_size, request->kind == TGPU_MEMCPY_DEVICE_TO_HOST,
        context->context_id, &copy->fence);
    if (status != 0) {
        memset(copy, 0, sizeof(*copy));
        spin_unlock_irqrestore(&context->vm_lock, flags);
        status = status == -3 ? TGPU_ERROR_BUSY : TGPU_ERROR_EXECUTION;
        goto abort_staging_only;
    }
    copy->submitted = true;
    *stream_fence = copy->fence;
    request->fence_seqno = copy->fence.seqno;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_SUCCESS;

abort_staging:
    async_dma_free(first_page, page_count);
abort_slot:
    flags = spin_lock_irqsave(&context->vm_lock);
    if (copy->active && !copy->submitted) {
        memset(copy, 0, sizeof(*copy));
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return status;

abort_staging_only:
    async_dma_free(first_page, page_count);
    return status;
}

static int stream_create(TgpuStreamRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    reg_t flags;

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        TgpuKmdStream *stream = &context->streams[index];

        if (!stream->active) {
            stream->generation = next_generation(stream->generation);
            memset(&stream->fence, 0, sizeof(stream->fence));
            stream->active = true;
            request->stream = make_handle(index, stream->generation);
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&context->vm_lock, flags);
    return TGPU_ERROR_NO_MEMORY;
}

static int stream_query(TgpuStreamRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    GpuFence snapshot;
    GpuFence *fence;
    reg_t flags;
    int status;

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    fence = get_stream_fence(context, request->stream);
    if (!fence) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    snapshot = *fence;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    status = query_optional_fence(&snapshot);
    if (status == TGPU_SUCCESS) {
        status = async_copy_finalize_through(context, snapshot.seqno, true);
    } else if (status < TGPU_SUCCESS) {
        async_copy_finalize_through(context, snapshot.seqno, false);
    }
    return status;
}

static int stream_synchronize(TgpuStreamRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    GpuFence snapshot;
    GpuFence *fence;
    reg_t flags;
    int status;

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    fence = get_stream_fence(context, request->stream);
    if (!fence) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    snapshot = *fence;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    status = wait_optional_fence(&snapshot);
    {
        int finalize = async_copy_finalize_through(
            context, snapshot.seqno, status == TGPU_SUCCESS);

        if (status == TGPU_SUCCESS && finalize != TGPU_SUCCESS) {
            status = finalize;
        }
    }
    return status;
}

static int stream_destroy(TgpuStreamRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    GpuFence snapshot;
    u32 index;
    u32 generation;
    reg_t flags;
    int status;

    if (!context || request->stream == TGPU_STREAM_DEFAULT ||
        decode_handle(request->stream, TGPU_MAX_STREAMS,
                      &index, &generation) != 0) {
        return TGPU_ERROR_INVALID;
    }
    for (;;) {
        flags = spin_lock_irqsave(&context->vm_lock);
        if (!context->streams[index].active ||
            context->streams[index].generation != generation) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_INVALID;
        }
        snapshot = context->streams[index].fence;
        spin_unlock_irqrestore(&context->vm_lock, flags);
        status = wait_optional_fence(&snapshot);
        if (status != TGPU_SUCCESS) {
            async_copy_finalize_through(context, snapshot.seqno, false);
            return status;
        }
        status = async_copy_finalize_through(context, snapshot.seqno, true);
        if (status != TGPU_SUCCESS) {
            return status;
        }
        flags = spin_lock_irqsave(&context->vm_lock);
        if (!context->streams[index].active ||
            context->streams[index].generation != generation) {
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_ERROR_INVALID;
        }
        if (context->streams[index].fence.seqno == snapshot.seqno &&
            context->streams[index].fence.generation ==
                snapshot.generation) {
            context->streams[index].active = false;
            spin_unlock_irqrestore(&context->vm_lock, flags);
            return TGPU_SUCCESS;
        }
        spin_unlock_irqrestore(&context->vm_lock, flags);
    }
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
    GpuFence *stream_fence = get_stream_fence(context, request->stream);
    GPGPUCommand command;
    u64 offset;
    int status;
    reg_t flags;

    if (!args || !stream_fence || (request->args_offset & 3) ||
        request->args_offset >= args->size ||
        sizeof(u32) > args->size - request->args_offset) {
        return TGPU_ERROR_INVALID;
    }
    status = kernel_offset(request->kernel_id, &offset);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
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
    status = gpu_submit_batch(&command, 1, stream_fence);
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

static int event_create(TgpuEventRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    for (u32 index = 0; index < TGPU_MAX_EVENTS; index++) {
        TgpuKmdEvent *event = &context->events[index];

        if (!event->active) {
            event->generation = next_generation(event->generation);
            memset(&event->fence, 0, sizeof(event->fence));
            event->active = true;
            request->event = make_handle(index, event->generation);
            return TGPU_SUCCESS;
        }
    }
    return TGPU_ERROR_NO_MEMORY;
}

static int event_destroy(TgpuEventRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *event = get_event(context, request->event);

    if (!event) {
        return TGPU_ERROR_INVALID;
    }
    event->active = false;
    memset(&event->fence, 0, sizeof(event->fence));
    return TGPU_SUCCESS;
}

static int event_record(TgpuEventRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *event = get_event(context, request->event);
    GpuFence *fence = get_stream_fence(context, request->stream);

    if (!event || !fence) {
        return TGPU_ERROR_INVALID;
    }
    event->fence = *fence;
    return TGPU_SUCCESS;
}

static int event_query(TgpuEventRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *event;
    GpuFence snapshot;
    reg_t flags;
    int status;

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    event = get_event(context, request->event);
    if (!event) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    snapshot = event->fence;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    status = query_optional_fence(&snapshot);
    if (status == TGPU_SUCCESS) {
        status = async_copy_finalize_through(context, snapshot.seqno, true);
    } else if (status < TGPU_SUCCESS) {
        async_copy_finalize_through(context, snapshot.seqno, false);
    }
    return status;
}

static int event_synchronize(TgpuEventRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdEvent *event;
    GpuFence snapshot;
    reg_t flags;
    int status;

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    flags = spin_lock_irqsave(&context->vm_lock);
    event = get_event(context, request->event);
    if (!event) {
        spin_unlock_irqrestore(&context->vm_lock, flags);
        return TGPU_ERROR_INVALID;
    }
    snapshot = event->fence;
    spin_unlock_irqrestore(&context->vm_lock, flags);
    status = wait_optional_fence(&snapshot);
    {
        int finalize = async_copy_finalize_through(
            context, snapshot.seqno, status == TGPU_SUCCESS);

        if (status == TGPU_SUCCESS && finalize != TGPU_SUCCESS) {
            status = finalize;
        }
    }
    return status;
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
    case TGPU_OP_STREAM_CREATE:
    case TGPU_OP_STREAM_DESTROY:
    case TGPU_OP_STREAM_QUERY:
    case TGPU_OP_STREAM_SYNCHRONIZE:
        return sizeof(TgpuStreamRequest);
    case TGPU_OP_KERNEL_LAUNCH:
        return sizeof(TgpuLaunchRequest);
    case TGPU_OP_EVENT_CREATE:
    case TGPU_OP_EVENT_DESTROY:
    case TGPU_OP_EVENT_RECORD:
    case TGPU_OP_EVENT_QUERY:
    case TGPU_OP_EVENT_SYNCHRONIZE:
        return sizeof(TgpuEventRequest);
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
            TGPU_CAP_ASYNC_MEMCPY;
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
