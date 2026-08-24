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

typedef struct {
    bool active;
    u32 generation;
    u64 offset;
    u64 size;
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
    GpuFence default_fence;
    TgpuKmdMemory memory[TGPU_MAX_MEMORY_OBJECTS];
    TgpuKmdStream streams[TGPU_MAX_STREAMS];
    TgpuKmdEvent events[TGPU_MAX_EVENTS];
} TgpuKmdContext;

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
static u64 kernel_offsets[GPU_KERNEL_COUNT];
static bool kernel_uploaded[GPU_KERNEL_COUNT];
static u8 dma_bounce[TGPU_DMA_BOUNCE_SIZE] __attribute__((aligned(4096)));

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

            memset(&contexts[index], 0, sizeof(contexts[index]));
            contexts[index].generation = generation;
            contexts[index].owner = owner;
            contexts[index].active = true;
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
            if (vram_free(context->memory[index].offset,
                          context->memory[index].size) != 0) {
                return TGPU_ERROR_INVALID;
            }
            context->memory[index].active = false;
        }
    }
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

            if (offset == VRAM_ALLOC_FAIL) {
                return TGPU_ERROR_NO_MEMORY;
            }
            memory->generation = next_generation(memory->generation);
            memory->offset = offset;
            memory->size = request->size;
            memory->active = true;
            request->device_ptr = offset;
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
    if (vram_free(memory->offset, memory->size) != 0) {
        return TGPU_ERROR_INVALID;
    }
    memory->active = false;
    memory->offset = 0;
    memory->size = 0;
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
        u64 device_offset = memory->offset +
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
    memset(&command, 0, sizeof(command));
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.kernel_addr = offset;
    command.kernel_args = args->offset + request->args_offset;
    command.shared_mem_size = request->shared_memory;
    for (u32 index = 0; index < 3; index++) {
        command.grid_dim[index] = request->grid[index];
        command.block_dim[index] = request->block[index];
    }
    return gpu_submit_batch(&command, 1, stream_fence);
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
