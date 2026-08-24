#include <timeros/os.h>
#include <timeros/gpgpu.h>
#include <timeros/gpgpu_uapi.h>
#include <timeros/gpu_kernels.h>
#include <timeros/pci.h>
#include <timeros/vram.h>

#define TGPU_MAX_CONTEXTS 8U
#define TGPU_MAX_MEMORY_OBJECTS 32U
#define TGPU_MAX_STREAMS 8U
#define TGPU_MAX_EVENTS 16U
#define TGPU_HANDLE_INDEX_MASK 0xffU
#define TGPU_DMA_BOUNCE_SIZE 4096U
#define TGPU_GVA_BASE 0x40000000ULL
#define TGPU_GVA_LIMIT (1ULL << 32)
#define TGPU_VM_PERMISSION_MASK (GPGPU_VM_PTE_READ | \
                                 GPGPU_VM_PTE_WRITE | \
                                 GPGPU_VM_PTE_EXEC)

typedef struct {
    bool active;
    u32 generation;
    u64 physical_offset;
    u64 gpu_va;
    u64 size;
    u64 mapped_size;
} TgpuKmdMemory;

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
    u32 generation;
    TaskControlBlock *owner;
    u32 context_id;
    u32 vm_generation;
    u64 vm_root;
    u64 next_gva;
    u64 *l2_table;
    GpuFence default_fence;
    TgpuKmdMemory memory[TGPU_MAX_MEMORY_OBJECTS];
    TgpuKmdStream streams[TGPU_MAX_STREAMS];
    TgpuKmdEvent events[TGPU_MAX_EVENTS];
    bool kernel_mapped[GPU_KERNEL_COUNT];
} TgpuKmdContext;

typedef struct {
    u64 root;
    u64 l2[GPGPU_VM_TABLE_ENTRIES];
} TgpuVmSlot;

typedef union {
    TgpuDeviceProperties properties;
    TgpuContextRequest context;
    TgpuMemoryRequest memory;
    TgpuMemcpyRequest memcpy;
    TgpuStreamRequest stream;
    TgpuLaunchRequest launch;
    TgpuEventRequest event;
} TgpuRequest;

static TgpuKmdContext contexts[TGPU_MAX_CONTEXTS];
static TgpuVmSlot vm_slots[TGPU_MAX_CONTEXTS];
static u64 kernel_offsets[GPU_KERNEL_COUNT];
static bool kernel_uploaded[GPU_KERNEL_COUNT];
static u8 dma_bounce[TGPU_DMA_BOUNCE_SIZE] __attribute__((aligned(4096)));
static u64 zero_vm_table[GPGPU_VM_TABLE_ENTRIES]
    __attribute__((aligned(16)));

static u32 next_generation(u32 generation);

static u64 align_up_vm(u64 value)
{
    if (value > ~(u64)0 - GPGPU_VM_PAGE_MASK) {
        return VRAM_ALLOC_FAIL;
    }
    return (value + GPGPU_VM_PAGE_MASK) & ~GPGPU_VM_PAGE_MASK;
}

static int vm_bump_and_program(TgpuKmdContext *context)
{
    context->vm_generation = next_generation(context->vm_generation);
    return gpu_vm_context_program(context->context_id, context->vm_root,
                                  context->vm_generation, true) == 0
         ? TGPU_SUCCESS : TGPU_ERROR_INVALID;
}

static int vm_ensure_l2(TgpuKmdContext *context, u32 l1)
{
    u64 entry;

    if (!context->l2_table[l1]) {
        u64 table = vram_alloc_ctrl_aligned(GPGPU_VM_TABLE_ALIGN,
                                            GPGPU_VM_TABLE_ALIGN);
        if (table == VRAM_ALLOC_FAIL) {
            return TGPU_ERROR_NO_MEMORY;
        }
        gpu_upload(table, zero_vm_table, sizeof(zero_vm_table));
        context->l2_table[l1] = table;
        entry = table | GPGPU_VM_PTE_VALID;
        gpu_upload(context->vm_root + (u64)l1 * sizeof(entry),
                   &entry, sizeof(entry));
    }
    return TGPU_SUCCESS;
}

static int vm_check_page(TgpuKmdContext *context, u64 gpu_va,
                         u64 physical, u64 permissions)
{
    u32 l1 = (gpu_va >> 24) & 0xff;
    u32 l2 = (gpu_va >> 16) & 0xff;
    u64 current;
    u64 expected = physical | permissions | GPGPU_VM_PTE_VALID |
                   GPGPU_VM_PTE_LEAF;

    gpu_download(&current, context->l2_table[l1] +
                 (u64)l2 * sizeof(current), sizeof(current));
    if ((current & GPGPU_VM_PTE_VALID) && current != expected) {
        return TGPU_ERROR_BUSY;
    }
    return TGPU_SUCCESS;
}

static void vm_write_page(TgpuKmdContext *context, u64 gpu_va,
                          u64 physical, u64 permissions)
{
    u32 l1 = (gpu_va >> 24) & 0xff;
    u32 l2 = (gpu_va >> 16) & 0xff;
    u64 entry;

    entry = physical | permissions | GPGPU_VM_PTE_VALID |
            GPGPU_VM_PTE_LEAF;
    gpu_upload(context->l2_table[l1] + (u64)l2 * sizeof(entry),
               &entry, sizeof(entry));
}

static void vm_clear_range(TgpuKmdContext *context, u64 gpu_va, u64 size)
{
    u64 invalid = 0;

    for (u64 offset = 0; offset < size; offset += GPGPU_VM_PAGE_SIZE) {
        u64 va = gpu_va + offset;
        u32 l1 = (va >> 24) & 0xff;
        u32 l2 = (va >> 16) & 0xff;

        if (context->l2_table[l1]) {
            gpu_upload(context->l2_table[l1] +
                       (u64)l2 * sizeof(invalid), &invalid, sizeof(invalid));
        }
    }
}

static int vm_map_range(TgpuKmdContext *context, u64 gpu_va,
                        u64 physical, u64 size, u64 permissions)
{
    u64 rounded = align_up_vm(size);

    if (!rounded || rounded == VRAM_ALLOC_FAIL || gpu_va >= TGPU_GVA_LIMIT ||
        rounded > TGPU_GVA_LIMIT - gpu_va || physical >= g_gpu.bar[2].size ||
        rounded > g_gpu.bar[2].size - physical || !permissions ||
        (permissions & ~TGPU_VM_PERMISSION_MASK) ||
        (gpu_va & GPGPU_VM_PAGE_MASK) ||
        (physical & GPGPU_VM_PAGE_MASK)) {
        return TGPU_ERROR_INVALID;
    }
    /* Linux DRM GPUVM-style prepare phase: allocate every required page-table
     * level and reject conflicts before publishing the first leaf PTE. */
    for (u64 offset = 0; offset < rounded; offset += GPGPU_VM_PAGE_SIZE) {
        int status = vm_ensure_l2(context,
                                  ((gpu_va + offset) >> 24) & 0xff);
        if (status != TGPU_SUCCESS) {
            return status;
        }
    }
    for (u64 offset = 0; offset < rounded; offset += GPGPU_VM_PAGE_SIZE) {
        int status = vm_check_page(context, gpu_va + offset,
                                   physical + offset, permissions);
        if (status != TGPU_SUCCESS) {
            return status;
        }
    }
    for (u64 offset = 0; offset < rounded; offset += GPGPU_VM_PAGE_SIZE) {
        vm_write_page(context, gpu_va + offset,
                      physical + offset, permissions);
    }
    /* PTE writes are visible before the generation change and the single
     * context invalidate.  This mirrors a batched TLB publish operation. */
    int status = vm_bump_and_program(context);

    if (status != TGPU_SUCCESS) {
        /* Never leave valid leaves pointing at storage the caller may free. */
        vm_clear_range(context, gpu_va, rounded);
        gpu_vm_context_invalidate(context->context_id);
    }
    return status;
}

static int vm_unmap_range(TgpuKmdContext *context, u64 gpu_va, u64 size)
{
    u64 rounded = align_up_vm(size);

    if (!rounded || rounded == VRAM_ALLOC_FAIL ||
        gpu_va >= TGPU_GVA_LIMIT || rounded > TGPU_GVA_LIMIT - gpu_va ||
        (gpu_va & GPGPU_VM_PAGE_MASK)) {
        return TGPU_ERROR_INVALID;
    }
    vm_clear_range(context, gpu_va, rounded);
    return vm_bump_and_program(context);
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

    if (!owner ||
        decode_handle(handle, TGPU_MAX_CONTEXTS,
                      &index, &generation) != 0 ||
        !contexts[index].active ||
        contexts[index].generation != generation ||
        contexts[index].owner != owner) {
        return NULL;
    }
    return &contexts[index];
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
    if (!fence || !fence->seqno) {
        return TGPU_SUCCESS;
    }
    return gpu_wait_fence(fence, TGPU_TIMEOUT_DEFAULT);
}

static int query_optional_fence(GpuFence *fence)
{
    if (!fence || !fence->seqno) {
        return TGPU_SUCCESS;
    }
    return gpu_query_fence(fence);
}

static int synchronize_context(TgpuKmdContext *context)
{
    int status = wait_optional_fence(&context->default_fence);

    if (status != TGPU_SUCCESS) {
        return status;
    }
    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        if (context->streams[index].active) {
            status = wait_optional_fence(&context->streams[index].fence);
            if (status != TGPU_SUCCESS) {
                return status;
            }
        }
    }
    return TGPU_SUCCESS;
}

static int context_create(TgpuContextRequest *request)
{
    TaskControlBlock *owner = task_current();

    if (!owner) {
        return TGPU_ERROR_INVALID;
    }
    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        if (contexts[index].active && contexts[index].owner == owner) {
            return TGPU_ERROR_BUSY;
        }
    }
    for (u32 index = 0; index < TGPU_MAX_CONTEXTS; index++) {
        if (!contexts[index].active) {
            u32 generation = next_generation(contexts[index].generation);
            u64 root = vm_slots[index].root;

            if (!root) {
                root = vram_alloc_ctrl_aligned(GPGPU_VM_TABLE_ALIGN,
                                               GPGPU_VM_TABLE_ALIGN);
                if (root == VRAM_ALLOC_FAIL) {
                    return TGPU_ERROR_NO_MEMORY;
                }
                vm_slots[index].root = root;
            }

            memset(&contexts[index], 0, sizeof(contexts[index]));
            contexts[index].generation = generation;
            contexts[index].owner = owner;
            contexts[index].context_id = index + 1;
            contexts[index].vm_generation = generation;
            contexts[index].vm_root = root;
            contexts[index].next_gva = TGPU_GVA_BASE;
            contexts[index].l2_table = vm_slots[index].l2;
            contexts[index].active = true;
            gpu_upload(root, zero_vm_table, sizeof(zero_vm_table));
            /* Retain page-table pages per hardware context slot, but clear all
             * leaves before reusing a slot.  This avoids control-arena leaks
             * and makes a stale context generation incapable of seeing the
             * previous owner's mappings. */
            for (u32 l1 = 0; l1 < GPGPU_VM_TABLE_ENTRIES; l1++) {
                if (contexts[index].l2_table[l1]) {
                    u64 root_entry = contexts[index].l2_table[l1] |
                                     GPGPU_VM_PTE_VALID;
                    gpu_upload(contexts[index].l2_table[l1], zero_vm_table,
                               sizeof(zero_vm_table));
                    gpu_upload(root + (u64)l1 * sizeof(root_entry),
                               &root_entry, sizeof(root_entry));
                }
            }
            if (gpu_vm_context_program(index + 1, root, generation,
                                       true) != 0) {
                contexts[index].active = false;
                return TGPU_ERROR_INVALID;
            }
            request->context = make_handle(index, generation);
            return TGPU_SUCCESS;
        }
    }
    return TGPU_ERROR_NO_MEMORY;
}

static int context_destroy(TgpuContextRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    int status;

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    status = synchronize_context(context);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        if (context->memory[index].active) {
            if (vm_unmap_range(context, context->memory[index].gpu_va,
                               context->memory[index].mapped_size) !=
                    TGPU_SUCCESS ||
                vram_free(context->memory[index].physical_offset,
                          context->memory[index].size) != 0) {
                return TGPU_ERROR_INVALID;
            }
            context->memory[index].active = false;
        }
    }
    gpu_vm_context_program(context->context_id, context->vm_root,
                           context->vm_generation, false);
    context->active = false;
    context->owner = NULL;
    return TGPU_SUCCESS;
}

static int memory_alloc(TgpuMemoryRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);

    if (!context || !request->size) {
        return TGPU_ERROR_INVALID;
    }
    for (u32 index = 0; index < TGPU_MAX_MEMORY_OBJECTS; index++) {
        TgpuKmdMemory *memory = &context->memory[index];

        if (!memory->active) {
            u64 offset = vram_alloc(request->size);
            u64 mapped = align_up_vm(request->size);
            u64 gpu_va = context->next_gva;

            if (offset == VRAM_ALLOC_FAIL) {
                return TGPU_ERROR_NO_MEMORY;
            }
            if (mapped == VRAM_ALLOC_FAIL ||
                gpu_va >= TGPU_GVA_LIMIT ||
                mapped > TGPU_GVA_LIMIT - gpu_va) {
                vram_free(offset, request->size);
                return TGPU_ERROR_NO_MEMORY;
            }
            if (vm_map_range(context, gpu_va, offset, mapped,
                             GPGPU_VM_PTE_READ | GPGPU_VM_PTE_WRITE) !=
                TGPU_SUCCESS) {
                vram_free(offset, request->size);
                return TGPU_ERROR_NO_MEMORY;
            }
            memory->generation = next_generation(memory->generation);
            memory->physical_offset = offset;
            memory->gpu_va = gpu_va;
            memory->size = request->size;
            memory->mapped_size = mapped;
            memory->active = true;
            context->next_gva += mapped;
            request->device_ptr = gpu_va;
            request->memory = make_handle(index, memory->generation);
            return TGPU_SUCCESS;
        }
    }
    return TGPU_ERROR_NO_MEMORY;
}

static int memory_free(TgpuMemoryRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    TgpuKmdMemory *memory = get_memory(context, request->memory);
    int status;

    if (!memory) {
        return TGPU_ERROR_INVALID;
    }
    /* cudaFree-like safety: do not recycle storage referenced by queued work. */
    status = synchronize_context(context);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    if (vm_unmap_range(context, memory->gpu_va, memory->mapped_size) !=
            TGPU_SUCCESS ||
        vram_free(memory->physical_offset, memory->size) != 0) {
        return TGPU_ERROR_INVALID;
    }
    memory->active = false;
    memory->physical_offset = 0;
    memory->gpu_va = 0;
    memory->size = 0;
    memory->mapped_size = 0;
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

static int stream_create(TgpuStreamRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    for (u32 index = 0; index < TGPU_MAX_STREAMS; index++) {
        TgpuKmdStream *stream = &context->streams[index];

        if (!stream->active) {
            stream->generation = next_generation(stream->generation);
            memset(&stream->fence, 0, sizeof(stream->fence));
            stream->active = true;
            request->stream = make_handle(index, stream->generation);
            return TGPU_SUCCESS;
        }
    }
    return TGPU_ERROR_NO_MEMORY;
}

static int stream_destroy(TgpuStreamRequest *request)
{
    TgpuKmdContext *context = get_context(request->context);
    GpuFence *fence = get_stream_fence(context, request->stream);
    u32 index;
    u32 generation;
    int status;

    if (!fence || request->stream == TGPU_STREAM_DEFAULT ||
        decode_handle(request->stream, TGPU_MAX_STREAMS,
                      &index, &generation) != 0) {
        return TGPU_ERROR_INVALID;
    }
    status = wait_optional_fence(fence);
    if (status == TGPU_SUCCESS) {
        context->streams[index].active = false;
    }
    return status;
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

    if (!args || !stream_fence || (request->args_offset & 3) ||
        request->args_offset >= args->size ||
        sizeof(u32) > args->size - request->args_offset) {
        return TGPU_ERROR_INVALID;
    }
    status = kernel_offset(request->kernel_id, &offset);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    if (!context->kernel_mapped[request->kernel_id]) {
        status = vm_map_range(context, offset & ~GPGPU_VM_PAGE_MASK,
                              offset & ~GPGPU_VM_PAGE_MASK,
                              GPGPU_VM_PAGE_SIZE,
                              GPGPU_VM_PTE_READ | GPGPU_VM_PTE_EXEC);
        if (status != TGPU_SUCCESS) {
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
    return gpu_submit_batch(&command, 1, stream_fence);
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
    case TGPU_OP_STREAM_CREATE:
        status = stream_create(&request.stream);
        break;
    case TGPU_OP_STREAM_DESTROY:
        status = stream_destroy(&request.stream);
        break;
    case TGPU_OP_STREAM_QUERY:
        {
            GpuFence *fence = get_stream_fence(
                get_context(request.stream.context),
                request.stream.stream);
            status = fence ? query_optional_fence(fence)
                           : TGPU_ERROR_INVALID;
        }
        break;
    case TGPU_OP_STREAM_SYNCHRONIZE:
        {
            GpuFence *fence = get_stream_fence(
                get_context(request.stream.context),
                request.stream.stream);
            status = fence ? wait_optional_fence(fence)
                           : TGPU_ERROR_INVALID;
        }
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
        {
            TgpuKmdEvent *event = get_event(
                get_context(request.event.context), request.event.event);
            status = event ? query_optional_fence(&event->fence)
                           : TGPU_ERROR_INVALID;
        }
        break;
    case TGPU_OP_EVENT_SYNCHRONIZE:
        {
            TgpuKmdEvent *event = get_event(
                get_context(request.event.context), request.event.event);
            status = event ? wait_optional_fence(&event->fence)
                           : TGPU_ERROR_INVALID;
        }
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
