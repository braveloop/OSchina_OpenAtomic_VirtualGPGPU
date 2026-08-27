#include <rvos/gpu_runtime.h>
#include <rvos/gpu_kernels.h>
#include <rvos/syscall.h>
#include <rvos/string.h>

static int call_gpu(TgpuOperation operation, void *request, size_t size)
{
    return sys_gpu(operation, request, size);
}

int tgpuInit(void)
{
    TgpuDeviceProperties properties;

    return tgpuGetDeviceProperties(&properties);
}

int tgpuGetDeviceProperties(TgpuDeviceProperties *properties)
{
    if (!properties) {
        return TGPU_ERROR_INVALID;
    }
    memset(properties, 0, sizeof(*properties));
    properties->version = TGPU_UAPI_VERSION;
    return call_gpu(TGPU_OP_DEVICE_GET, properties, sizeof(*properties));
}

int tgpuContextCreate(TgpuContext *context)
{
    TgpuContextRequest request = {
        .version = TGPU_UAPI_VERSION,
    };
    int status;

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_CONTEXT_CREATE, &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *context = request.context;
    }
    return status;
}

int tgpuContextDestroy(TgpuContext context)
{
    TgpuContextRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
    };

    return call_gpu(TGPU_OP_CONTEXT_DESTROY, &request, sizeof(request));
}

int tgpuContextSynchronize(TgpuContext context)
{
    TgpuDeviceSynchronizeRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
    };

    return call_gpu(TGPU_OP_DEVICE_SYNCHRONIZE,
                    &request, sizeof(request));
}

int tgpuMalloc(TgpuContext context, TgpuMemory *memory,
               u64 *device_ptr, size_t size)
{
    TgpuMemoryRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .size = size,
    };
    int status;

    if (!memory || !device_ptr || !size) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_MEMORY_ALLOC, &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *memory = request.memory;
        *device_ptr = request.device_ptr;
    }
    return status;
}

int tgpuFree(TgpuContext context, TgpuMemory memory)
{
    TgpuMemoryRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .memory = memory,
    };

    return call_gpu(TGPU_OP_MEMORY_FREE, &request, sizeof(request));
}

int tgpuMemcpy(TgpuContext context, TgpuMemory memory,
               size_t memory_offset, void *host, size_t size,
               TgpuMemcpyKind kind)
{
    TgpuMemcpyRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .memory = memory,
        .kind = kind,
        .memory_offset = memory_offset,
        .user_ptr = (u64)host,
        .size = size,
    };

    if (!host || !size) {
        return TGPU_ERROR_INVALID;
    }
    return call_gpu(TGPU_OP_MEMCPY, &request, sizeof(request));
}

int tgpuMemcpyAsync(TgpuContext context, TgpuMemory memory,
                    size_t memory_offset, void *host, size_t size,
                    TgpuMemcpyKind kind, TgpuStream stream)
{
    TgpuMemcpyAsyncRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .memory = memory,
        .kind = kind,
        .stream = stream,
        .memory_offset = memory_offset,
        .user_ptr = (u64)host,
        .size = size,
    };

    if (!host || !size) {
        return TGPU_ERROR_INVALID;
    }
    return call_gpu(TGPU_OP_MEMCPY_ASYNC, &request, sizeof(request));
}

int tgpuStreamCreate(TgpuContext context, TgpuStream *stream)
{
    TgpuStreamRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
    };
    int status;

    if (!stream) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_STREAM_CREATE, &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *stream = request.stream;
    }
    return status;
}

static int stream_operation(TgpuOperation operation, TgpuContext context,
                            TgpuStream stream)
{
    TgpuStreamRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .stream = stream,
    };

    return call_gpu(operation, &request, sizeof(request));
}

int tgpuStreamDestroy(TgpuContext context, TgpuStream stream)
{
    return stream_operation(TGPU_OP_STREAM_DESTROY, context, stream);
}

int tgpuStreamQuery(TgpuContext context, TgpuStream stream)
{
    return stream_operation(TGPU_OP_STREAM_QUERY, context, stream);
}

int tgpuStreamSynchronize(TgpuContext context, TgpuStream stream)
{
    return stream_operation(TGPU_OP_STREAM_SYNCHRONIZE, context, stream);
}

int tgpuLaunchKernel(TgpuContext context, TgpuStream stream,
                     u32 kernel_id, TgpuMemory args_memory,
                     size_t args_offset, const u32 grid[3],
                     const u32 block[3], u32 shared_memory)
{
    TgpuLaunchRequest request;

    if (!grid || !block) {
        return TGPU_ERROR_INVALID;
    }
    memset(&request, 0, sizeof(request));
    request.version = TGPU_UAPI_VERSION;
    request.context = context;
    request.stream = stream;
    request.kernel_id = kernel_id;
    request.args_memory = args_memory;
    request.args_offset = args_offset;
    request.shared_memory = shared_memory;
    for (u32 index = 0; index < 3; index++) {
        request.grid[index] = grid[index];
        request.block[index] = block[index];
    }
    return call_gpu(TGPU_OP_KERNEL_LAUNCH, &request, sizeof(request));
}

int tgpuEventCreate(TgpuContext context, TgpuEvent *event)
{
    TgpuEventRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
    };
    int status;

    if (!event) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_EVENT_CREATE, &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *event = request.event;
    }
    return status;
}

static int event_operation(TgpuOperation operation, TgpuContext context,
                           TgpuEvent event, TgpuStream stream)
{
    TgpuEventRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .event = event,
        .stream = stream,
    };

    return call_gpu(operation, &request, sizeof(request));
}

int tgpuEventDestroy(TgpuContext context, TgpuEvent event)
{
    return event_operation(TGPU_OP_EVENT_DESTROY, context, event, 0);
}

int tgpuEventRecord(TgpuContext context, TgpuEvent event,
                    TgpuStream stream)
{
    return event_operation(TGPU_OP_EVENT_RECORD, context, event, stream);
}

int tgpuEventQuery(TgpuContext context, TgpuEvent event)
{
    return event_operation(TGPU_OP_EVENT_QUERY, context, event, 0);
}

int tgpuEventSynchronize(TgpuContext context, TgpuEvent event)
{
    return event_operation(TGPU_OP_EVENT_SYNCHRONIZE, context, event, 0);
}

int tgpuVaReserve(TgpuContext context, TgpuVaReservation *reservation,
                  u64 *address, size_t size, size_t alignment, u32 flags)
{
    TgpuVaRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .flags = flags,
        .size = size,
        .alignment = alignment,
        .address = address ? *address : 0,
    };
    int status;

    if (!reservation || !address || !size) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_VA_RESERVE, &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *reservation = request.reservation;
        *address = request.address;
    }
    return status;
}

int tgpuVaFree(TgpuContext context, TgpuVaReservation reservation)
{
    TgpuVaRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .reservation = reservation,
    };

    return call_gpu(TGPU_OP_VA_FREE, &request, sizeof(request));
}

int tgpuMemCreate(TgpuContext context, TgpuMemory *memory, size_t size)
{
    TgpuMemoryCreateRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .size = size,
    };
    int status;

    if (!memory || !size) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_MEM_CREATE, &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *memory = request.memory;
    }
    return status;
}

int tgpuMemDestroy(TgpuContext context, TgpuMemory memory)
{
    TgpuMemoryCreateRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .memory = memory,
    };

    return call_gpu(TGPU_OP_MEM_DESTROY, &request, sizeof(request));
}

int tgpuVmBind(TgpuContext context, const TgpuVmBindOp *operations,
               u32 operation_count, u32 flags, TgpuVmFence input_fence,
               TgpuVmFence *output_fence)
{
    TgpuVmBindRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .operation_count = operation_count,
        .flags = flags,
        .operations = (u64)operations,
        .input_fence = input_fence,
    };
    int status;

    if (!operations || !operation_count || !output_fence) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_VM_BIND, &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *output_fence = request.output_fence;
    }
    return status;
}

static int vm_fence_operation(TgpuOperation operation, TgpuContext context,
                              TgpuVmFence fence)
{
    TgpuVmFenceRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .fence = fence,
    };

    return call_gpu(operation, &request, sizeof(request));
}

int tgpuVmBindQuery(TgpuContext context, TgpuVmFence fence)
{
    return vm_fence_operation(TGPU_OP_VM_BIND_QUERY, context, fence);
}

int tgpuVmBindWait(TgpuContext context, TgpuVmFence fence)
{
    return vm_fence_operation(TGPU_OP_VM_BIND_WAIT, context, fence);
}

int tgpuVmGetStats(TgpuContext context, TgpuVmStats *stats)
{
    if (!stats) {
        return TGPU_ERROR_INVALID;
    }
    memset(stats, 0, sizeof(*stats));
    stats->version = TGPU_UAPI_VERSION;
    stats->context = context;
    return call_gpu(TGPU_OP_VM_STATS, stats, sizeof(*stats));
}
