#include <rvos/gpu_runtime.h>
#include <rvos/gpgpu_abi.h>
#include <rvos/gpu_kernels.h>
#include <rvos/syscall.h>
#include <rvos/string.h>
static bool trace_marker_enabled;

static bool trace_work_operation(TgpuOperation operation)
{
    return operation == TGPU_OP_MEMCPY_ASYNC ||
           operation == TGPU_OP_MEMCPY_D2D_ASYNC ||
           operation == TGPU_OP_MEMCPY_2D_ASYNC ||
           operation == TGPU_OP_KERNEL_LAUNCH ||
           operation == TGPU_OP_EVENT_RECORD ||
           operation == TGPU_OP_GRAPH_LAUNCH ||
           operation == TGPU_OP_MEMORY_ALLOC_ASYNC ||
           operation == TGPU_OP_MEMORY_FREE_ASYNC;
}

static u64 trace_user_tick(void)
{
    u64 tick;

    asm volatile("rdtime %0" : "=r"(tick));
    return tick;
}

static int call_gpu(TgpuOperation operation, void *request, size_t size)
{
    if (trace_marker_enabled && trace_work_operation(operation)) {
        TgpuTraceBeginRequest marker = {
            .version = TGPU_UAPI_VERSION,
            .operation = operation,
            .request = (u64)request,
            .request_size = size,
            .user_tick = trace_user_tick(),
        };

        (void)sys_gpu(TGPU_OP_TRACE_BEGIN, &marker, sizeof(marker));
    }
    return sys_gpu(operation, request, size);
}
int tgpuInit(void)
{
    TgpuDeviceProperties properties;
    return tgpuGetDeviceProperties(&properties);
}
int tgpuGetDeviceProperties(TgpuDeviceProperties *properties)
{
    return tgpuGetDevicePropertiesRaw(properties, 0);
}
int tgpuGetDevicePropertiesRaw(TgpuDeviceProperties *properties, int device)
{
    if (!properties || device < 0) {
        return TGPU_ERROR_INVALID;
    }
    memset(properties, 0, sizeof(*properties));
    properties->version = TGPU_UAPI_VERSION;
    properties->device = (u32)device;
    int status = call_gpu(TGPU_OP_DEVICE_GET, properties,
                          sizeof(*properties));

    if (status == TGPU_SUCCESS &&
        (properties->capabilities & TGPU_CAP_TRACE_MARKER)) {
        trace_marker_enabled = true;
    }
    return status;
}
int tgpuContextCreate(TgpuContext *context)
{
    return tgpuContextCreateOnDevice(context, 0);
}
int tgpuContextCreateOnDevice(TgpuContext *context, int device)
{
    TgpuContextRequest request = {
        .version = TGPU_UAPI_VERSION,
        .device = (u32)device,
    };
    int status;
    if (!context || device < 0) {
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
static int context_call(TgpuOperation operation, TgpuContext *context)
{
    TgpuContextRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context ? *context : 0,
    };
    int status = call_gpu(operation, &request, sizeof(request));

    if (status == TGPU_SUCCESS && context) {
        *context = request.context;
    }
    return status;
}
int tgpuContextGetCurrent(TgpuContext *context)
{
    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    *context = 0;
    return context_call(TGPU_OP_CONTEXT_GET_CURRENT, context);
}
int tgpuContextSetCurrent(TgpuContext context)
{
    return context_call(TGPU_OP_CONTEXT_SET_CURRENT, &context);
}
int tgpuContextPushCurrent(TgpuContext context)
{
    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    return context_call(TGPU_OP_CONTEXT_PUSH_CURRENT, &context);
}
int tgpuContextPopCurrent(TgpuContext *context)
{
    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    *context = 0;
    return context_call(TGPU_OP_CONTEXT_POP_CURRENT, context);
}
int tgpuContextGetInfo(TgpuContext context, TgpuContextInfoRequest *info)
{
    if (!context || !info) {
        return TGPU_ERROR_INVALID;
    }
    memset(info, 0, sizeof(*info));
    info->version = TGPU_UAPI_VERSION;
    info->context = context;
    return call_gpu(TGPU_OP_CONTEXT_GET_INFO, info, sizeof(*info));
}
int tgpuContextGetDevice(TgpuContext context, int *device)
{
    TgpuContextInfoRequest info;
    int status;

    if (!device) {
        return TGPU_ERROR_INVALID;
    }
    status = tgpuContextGetInfo(context, &info);
    if (status == TGPU_SUCCESS) {
        *device = (int)info.device;
    }
    return status;
}
static int primary_call(TgpuOperation operation, int device,
                        TgpuPrimaryContextRequest *request)
{
    TgpuPrimaryContextRequest local = {
        .version = TGPU_UAPI_VERSION,
        .device = (u32)device,
    };
    int status;

    if (device < 0) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(operation, &local, sizeof(local));
    if (status == TGPU_SUCCESS && request) {
        *request = local;
    }
    return status;
}
int tgpuDevicePrimaryContextRetain(TgpuContext *context, int device)
{
    TgpuPrimaryContextRequest state;
    int status;

    if (!context) {
        return TGPU_ERROR_INVALID;
    }
    status = primary_call(TGPU_OP_PRIMARY_CONTEXT_RETAIN, device, &state);
    if (status == TGPU_SUCCESS) {
        *context = state.context;
    }
    return status;
}
int tgpuDevicePrimaryContextRelease(int device)
{
    return primary_call(TGPU_OP_PRIMARY_CONTEXT_RELEASE, device, NULL);
}
int tgpuDevicePrimaryContextReset(int device)
{
    return primary_call(TGPU_OP_PRIMARY_CONTEXT_RESET, device, NULL);
}
int tgpuDevicePrimaryContextGetState(int device,
                                     TgpuPrimaryContextRequest *state)
{
    if (!state) {
        return TGPU_ERROR_INVALID;
    }
    return primary_call(TGPU_OP_PRIMARY_CONTEXT_GET_STATE, device, state);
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
    if (!memory || !device_ptr) {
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
int tgpuMemoryAllocAsync(TgpuContext context, TgpuMemory *memory,
                         u64 *device_ptr, size_t size, TgpuStream stream,
                         TgpuMemPool pool)
{
    TgpuMemoryAllocAsyncRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .stream = stream,
        .pool = pool,
        .size = size,
    };
    int status;

    if (!memory || !device_ptr) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_MEMORY_ALLOC_ASYNC,
                      &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *memory = request.memory;
        *device_ptr = request.device_ptr;
    }
    return status;
}
int tgpuMemoryFreeAsync(TgpuContext context, TgpuMemory memory,
                        u64 device_ptr, TgpuStream stream)
{
    TgpuMemoryFreeAsyncRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .stream = stream,
        .memory = memory,
        .device_ptr = device_ptr,
    };

    return call_gpu(TGPU_OP_MEMORY_FREE_ASYNC,
                    &request, sizeof(request));
}
static int mem_pool_control(TgpuOperation operation, TgpuContext context,
                            TgpuMemPool *pool, int device,
                            TgpuMemPoolAttribute attribute, u64 *value,
                            u32 allocation_type, u32 handle_types,
                            u32 location_type, int location_id)
{
    TgpuMemPoolRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .pool = *pool,
        .device = (u32)device,
        .attribute = (u32)attribute,
        .allocation_type = allocation_type,
        .handle_types = handle_types,
        .location_type = location_type,
        .location_id = location_id,
        .value = value ? *value : 0,
    };
    int status = call_gpu(operation, &request, sizeof(request));

    if (status == TGPU_SUCCESS) {
        *pool = request.pool;
        if (value) {
            *value = request.value;
        }
    }
    return status;
}
int tgpuMemPoolCreateRaw(TgpuContext context, TgpuMemPool *pool,
                         u32 allocation_type, u32 handle_types,
                         u32 location_type, int location_id)
{
    if (!pool) {
        return TGPU_ERROR_INVALID;
    }
    *pool = 0;
    return mem_pool_control(TGPU_OP_MEM_POOL_CREATE, context, pool,
                            location_id,
                            0, NULL, allocation_type, handle_types,
                            location_type, location_id);
}
int tgpuMemPoolDestroyRaw(TgpuContext context, TgpuMemPool pool)
{
    return mem_pool_control(TGPU_OP_MEM_POOL_DESTROY, context, &pool, 0,
                            0, NULL, 0, 0, 0, 0);
}
int tgpuMemPoolSetAttributeRaw(TgpuContext context, TgpuMemPool pool,
                               TgpuMemPoolAttribute attribute, u64 value)
{
    return mem_pool_control(TGPU_OP_MEM_POOL_SET_ATTRIBUTE, context, &pool,
                            0, attribute, &value, 0, 0, 0, 0);
}
int tgpuMemPoolGetAttributeRaw(TgpuContext context, TgpuMemPool pool,
                               TgpuMemPoolAttribute attribute, u64 *value)
{
    u64 scalar = 0;
    int status;

    if (!value) {
        return TGPU_ERROR_INVALID;
    }
    status = mem_pool_control(TGPU_OP_MEM_POOL_GET_ATTRIBUTE, context, &pool,
                              0, attribute, &scalar, 0, 0, 0, 0);
    if (status == TGPU_SUCCESS) {
        *value = scalar;
    }
    return status;
}
int tgpuDeviceSetMemPoolRaw(TgpuContext context, int device,
                            TgpuMemPool pool)
{
    return mem_pool_control(TGPU_OP_DEVICE_SET_MEM_POOL, context, &pool,
                            device, 0, NULL, 0, 0, 0, 0);
}
int tgpuDeviceGetMemPoolRaw(TgpuContext context, int device,
                            TgpuMemPool *pool)
{
    if (!pool) {
        return TGPU_ERROR_INVALID;
    }
    *pool = 0;
    return mem_pool_control(TGPU_OP_DEVICE_GET_MEM_POOL, context, pool,
                            device, 0, NULL, 0, 0, 0, 0);
}
int tgpuDeviceGetDefaultMemPoolRaw(TgpuContext context, int device,
                                   TgpuMemPool *pool)
{
    if (!pool) {
        return TGPU_ERROR_INVALID;
    }
    *pool = 0;
    return mem_pool_control(TGPU_OP_DEVICE_GET_DEFAULT_MEM_POOL, context,
                            pool, device, 0, NULL, 0, 0, 0, 0);
}
int tgpuManagedAlloc(TgpuContext context, TgpuMemory *memory,
                     u64 *pointer, size_t size)
{
    TgpuManagedRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .size = size,
    };
    int status;

    if (!memory || !pointer || !size) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_MANAGED_ALLOC, &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *memory = request.memory;
        *pointer = request.device_ptr;
    }
    return status;
}
int tgpuManagedQuery(TgpuContext context, TgpuMemory memory,
                     TgpuManagedRequest *query)
{
    if (!query || !memory) {
        return TGPU_ERROR_INVALID;
    }
    memset(query, 0, sizeof(*query));
    query->version = TGPU_UAPI_VERSION;
    query->context = context;
    query->memory = memory;
    return call_gpu(TGPU_OP_MANAGED_QUERY, query, sizeof(*query));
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
int tgpuMemcpyD2DAsync(TgpuContext context, TgpuMemory target_memory,
                       u64 target_va, TgpuMemory source_memory,
                       u64 source_va, size_t size, TgpuStream stream)
{
    TgpuMemcpyD2DAsyncRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .source_memory = source_memory,
        .target_memory = target_memory,
        .stream = stream,
        .source_va = source_va,
        .target_va = target_va,
        .size = size,
    };

    return call_gpu(TGPU_OP_MEMCPY_D2D_ASYNC, &request, sizeof(request));
}
int tgpuMemcpy2DAsync(TgpuContext context, TgpuMemory memory,
                      size_t memory_offset, size_t memory_pitch,
                      void *host, size_t host_pitch, size_t width,
                      size_t height, TgpuMemcpyKind kind,
                      TgpuStream stream)
{
    TgpuMemcpy2DAsyncRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .memory = memory,
        .kind = kind,
        .stream = stream,
        .memory_offset = memory_offset,
        .user_ptr = (u64)host,
        .memory_pitch = memory_pitch,
        .host_pitch = host_pitch,
        .width = width,
        .height = height,
    };
    if (!host || !width || !height || width > memory_pitch ||
        width > host_pitch) {
        return TGPU_ERROR_INVALID;
    }
    return call_gpu(TGPU_OP_MEMCPY_2D_ASYNC,
                    &request, sizeof(request));
}
static int host_memory_create(TgpuOperation operation, TgpuContext context,
                              TgpuHostMemory *host_memory, void **pointer,
                              size_t size, u32 flags)
{
    TgpuHostMemoryRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .flags = flags,
        .user_ptr = pointer ? (u64)*pointer : 0,
        .size = size,
    };
    int status;
    if (!host_memory || !pointer || !size) {
        return TGPU_ERROR_INVALID;
    }
    *host_memory = 0;
    status = call_gpu(operation, &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *host_memory = request.host_memory;
        *pointer = (void *)request.user_ptr;
    }
    return status;
}
int tgpuHostAlloc(TgpuContext context, TgpuHostMemory *host_memory,
                  void **pointer, size_t size, u32 flags)
{
    if (pointer) {
        *pointer = NULL;
    }
    return host_memory_create(TGPU_OP_HOST_ALLOC, context, host_memory,
                              pointer, size, flags);
}
int tgpuHostRegister(TgpuContext context, TgpuHostMemory *host_memory,
                     void *pointer, size_t size, u32 flags)
{
    void *registered = pointer;
    return host_memory_create(TGPU_OP_HOST_REGISTER, context, host_memory,
                              &registered, size, flags);
}
static int host_memory_release(TgpuOperation operation,
                               TgpuContext context,
                               TgpuHostMemory host_memory, void *pointer)
{
    TgpuHostMemoryRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .host_memory = host_memory,
        .user_ptr = (u64)pointer,
    };
    if (!host_memory || !pointer) {
        return TGPU_ERROR_INVALID;
    }
    return call_gpu(operation, &request, sizeof(request));
}
int tgpuHostFree(TgpuContext context, TgpuHostMemory host_memory,
                 void *pointer)
{
    return host_memory_release(TGPU_OP_HOST_FREE, context,
                               host_memory, pointer);
}
int tgpuHostUnregister(TgpuContext context, TgpuHostMemory host_memory,
                       void *pointer)
{
    return host_memory_release(TGPU_OP_HOST_UNREGISTER, context,
                               host_memory, pointer);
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
static int stream_create_config(TgpuContext context, TgpuStream *stream,
                                u32 flags, int priority)
{
    TgpuStreamConfigRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .flags = flags,
        .priority = priority,
    };
    int status;
    if (!stream) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_STREAM_CREATE_CONFIG,
                      &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *stream = request.stream;
    }
    return status;
}
int tgpuStreamCreateWithFlags(TgpuContext context, TgpuStream *stream,
                              u32 flags)
{
    return stream_create_config(context, stream, flags,
                                TGPU_STREAM_PRIORITY_LEAST);
}
int tgpuStreamCreateWithPriority(TgpuContext context, TgpuStream *stream,
                                 u32 flags, int priority)
{
    return stream_create_config(context, stream, flags, priority);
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
static int stream_config_operation(TgpuOperation operation,
                                   TgpuContext context, TgpuStream stream,
                                   TgpuStreamConfigRequest *request)
{
    memset(request, 0, sizeof(*request));
    request->version = TGPU_UAPI_VERSION;
    request->context = context;
    request->stream = stream;
    return call_gpu(operation, request, sizeof(*request));
}
int tgpuStreamGetFlags(TgpuContext context, TgpuStream stream, u32 *flags)
{
    TgpuStreamConfigRequest request;
    int status;
    if (!flags) {
        return TGPU_ERROR_INVALID;
    }
    status = stream_config_operation(TGPU_OP_STREAM_GET_FLAGS,
                                     context, stream, &request);
    if (status == TGPU_SUCCESS) {
        *flags = request.flags;
    }
    return status;
}
int tgpuStreamGetPriority(TgpuContext context, TgpuStream stream,
                          int *priority)
{
    TgpuStreamConfigRequest request;
    int status;
    if (!priority) {
        return TGPU_ERROR_INVALID;
    }
    status = stream_config_operation(TGPU_OP_STREAM_GET_PRIORITY,
                                     context, stream, &request);
    if (status == TGPU_SUCCESS) {
        *priority = request.priority;
    }
    return status;
}
int tgpuStreamGetPriorityRange(TgpuContext context, int *least_priority,
                               int *greatest_priority)
{
    TgpuStreamConfigRequest request;
    int status;
    if (!least_priority || !greatest_priority) {
        return TGPU_ERROR_INVALID;
    }
    status = stream_config_operation(TGPU_OP_STREAM_PRIORITY_RANGE,
                                     context, TGPU_STREAM_DEFAULT,
                                     &request);
    if (status == TGPU_SUCCESS) {
        *least_priority = request.least_priority;
        *greatest_priority = request.greatest_priority;
    }
    return status;
}
int tgpuStreamWaitEvent(TgpuContext context, TgpuStream stream,
                        TgpuEvent event, u32 flags)
{
    TgpuStreamWaitEventRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .stream = stream,
        .event = event,
        .flags = flags,
    };
    return call_gpu(TGPU_OP_STREAM_WAIT_EVENT,
                    &request, sizeof(request));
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
int tgpuEventCreateWithFlags(TgpuContext context, TgpuEvent *event,
                             u32 flags)
{
    TgpuEventCreateRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .flags = flags,
    };
    int status;
    if (!event || (flags & ~TGPU_EVENT_FLAG_MASK)) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_EVENT_CREATE_FLAGS,
                      &request, sizeof(request));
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
int tgpuEventElapsedTimeNs(TgpuContext context, u64 *elapsed_ns,
                           TgpuEvent start, TgpuEvent stop)
{
    TgpuEventElapsedTimeRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .start = start,
        .stop = stop,
    };
    int status;
    if (!elapsed_ns) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_EVENT_ELAPSED_TIME,
                      &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *elapsed_ns = request.elapsed_ns;
    }
    return status;
}
int tgpuGraphInstantiateNodes(TgpuContext context,
                              const TgpuGraphNode *nodes, u32 node_count,
                              TgpuGraphExecutable *graph_exec)
{
    TgpuGraphInstantiateRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .node_count = node_count,
        .nodes = (u64)nodes,
    };
    int status;
    if (!nodes || !node_count || node_count > TGPU_GRAPH_MAX_NODES ||
        !graph_exec) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_GRAPH_INSTANTIATE,
                      &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *graph_exec = request.graph_exec;
    }
    return status;
}
int tgpuGraphLaunchExecutable(TgpuContext context, TgpuStream stream,
                              TgpuGraphExecutable graph_exec)
{
    TgpuGraphLaunchRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .stream = stream,
        .graph_exec = graph_exec,
    };
    return call_gpu(TGPU_OP_GRAPH_LAUNCH, &request, sizeof(request));
}
int tgpuGraphDestroyExecutable(TgpuContext context,
                               TgpuGraphExecutable graph_exec)
{
    TgpuGraphExecRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .graph_exec = graph_exec,
    };
    return call_gpu(TGPU_OP_GRAPH_EXEC_DESTROY,
                    &request, sizeof(request));
}
int tgpuPreloadImport(TgpuContext context, TgpuPreloadKind kind,
                      TgpuMemory *memory, u64 *device_ptr, u64 *size)
{
    TgpuPreloadImportRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .kind = kind,
    };
    int status;
    if (!memory || !device_ptr || !size ||
        (kind != TGPU_PRELOAD_WEIGHTS && kind != TGPU_PRELOAD_SINCOS)) {
        return TGPU_ERROR_INVALID;
    }
    status = call_gpu(TGPU_OP_PRELOAD_IMPORT, &request, sizeof(request));
    if (status == TGPU_SUCCESS) {
        *memory = request.memory;
        *device_ptr = request.device_ptr;
        *size = request.size;
    }
    return status;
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

#define TGPU_TRANSPORT_SLOTS 4U
#define TGPU_TRANSPORT_CHUNK_BYTES 65536U
typedef struct {
    u32 active;
    TgpuHostMemory host;
    void *buffer;
} TgpuTransportSlot;
static TgpuTransportSlot transport_slots[TGPU_TRANSPORT_SLOTS];
static TgpuContext transport_staging_context;

/* The slots' pinned pages belong to one separate, process-lifetime Context.
 * Neither endpoint reset may release them while a transfer is aborting. */
static int transport_slot_prepare(TgpuTransportSlot *slot)
{
    int status;

    if (slot->buffer) {
        return TGPU_SUCCESS;
    }
    if (!transport_staging_context) {
        status = tgpuContextCreateOnDevice(&transport_staging_context, 0);
        if (status != TGPU_SUCCESS) {
            return status;
        }
    }
    status = tgpuHostAlloc(transport_staging_context, &slot->host,
                           &slot->buffer,
                           TGPU_TRANSPORT_CHUNK_BYTES, 0);
    return status;
}

static int transport_endpoint(TgpuContext context,
                              TgpuTransportEndpointRequest *endpoint)
{
    *endpoint = (TgpuTransportEndpointRequest) {
        .version = TGPU_UAPI_VERSION,
        .context = context,
    };
    return call_gpu(TGPU_OP_TRANSPORT_ENDPOINT, endpoint,
                    sizeof(*endpoint));
}

static int transport_generations_valid(const TgpuTransport *transport)
{
    TgpuTransportEndpointRequest source;
    TgpuTransportEndpointRequest target;

    if (transport_endpoint(transport->source_context, &source) !=
            TGPU_SUCCESS ||
        transport_endpoint(transport->target_context, &target) !=
            TGPU_SUCCESS ||
        !source.resources_active || !target.resources_active ||
        source.device != transport->source_device ||
        target.device != transport->target_device ||
        source.reset_generation != transport->source_reset_generation ||
        target.reset_generation != transport->target_reset_generation ||
        source.resource_epoch != transport->source_resource_epoch ||
        target.resource_epoch != transport->target_resource_epoch) {
        return TGPU_ERROR_STALE;
    }
    return TGPU_SUCCESS;
}

static int transport_window(TgpuContext context, TgpuMemory memory,
                            u64 gpu_va, u64 size, u32 permissions,
                            u64 *offset)
{
    TgpuTransportWindowRequest request = {
        .version = TGPU_UAPI_VERSION,
        .context = context,
        .memory = memory,
        .permissions = permissions,
        .gpu_va = gpu_va,
        .size = size,
    };
    int status = call_gpu(TGPU_OP_TRANSPORT_WINDOW, &request,
                          sizeof(request));

    if (status == TGPU_SUCCESS) {
        *offset = request.memory_offset;
    }
    return status;
}

static void transport_release(TgpuTransport *transport)
{
    if (transport->target_host) {
        (void)tgpuHostUnregister(transport->target_context,
                                 transport->target_host,
                                 transport->staging);
        transport->target_host = 0;
    }
    if (transport->source_host) {
        (void)tgpuHostUnregister(transport->source_context,
                                 transport->source_host,
                                 transport->staging);
        transport->source_host = 0;
    }
    transport->staging = NULL;
    if (transport->slot < TGPU_TRANSPORT_SLOTS) {
        __atomic_store_n(&transport_slots[transport->slot].active, 0,
                         __ATOMIC_RELEASE);
        transport->slot = TGPU_TRANSPORT_SLOTS;
    }
}

int tgpuTransportCapability(TgpuContext source, TgpuContext target,
                            u32 *capabilities)
{
    TgpuTransportEndpointRequest source_info;
    TgpuTransportEndpointRequest target_info;

    if (!capabilities) {
        return TGPU_ERROR_INVALID;
    }
    *capabilities = 0;
    if (transport_endpoint(source, &source_info) != TGPU_SUCCESS ||
        transport_endpoint(target, &target_info) != TGPU_SUCCESS ||
        !source_info.resources_active || !target_info.resources_active) {
        return TGPU_ERROR_INVALID;
    }
    if (source_info.device != target_info.device) {
        *capabilities = TGPU_CAP_HOST_STAGED;
    }
    return TGPU_SUCCESS;
}

int tgpuTransportConnect(TgpuTransport *transport,
                         TgpuContext source, TgpuContext target)
{
    TgpuTransportEndpointRequest source_info;
    TgpuTransportEndpointRequest target_info;

    if (!transport || transport_endpoint(source, &source_info) !=
            TGPU_SUCCESS ||
        transport_endpoint(target, &target_info) != TGPU_SUCCESS ||
        !source_info.resources_active || !target_info.resources_active ||
        source_info.device == target_info.device) {
        return TGPU_ERROR_INVALID;
    }
    *transport = (TgpuTransport) {
        .state = TGPU_TRANSPORT_CONNECTED,
        .slot = TGPU_TRANSPORT_SLOTS,
        .source_context = source,
        .target_context = target,
        .source_device = source_info.device,
        .target_device = target_info.device,
        .source_reset_generation = source_info.reset_generation,
        .target_reset_generation = target_info.reset_generation,
        .source_resource_epoch = source_info.resource_epoch,
        .target_resource_epoch = target_info.resource_epoch,
    };
    return TGPU_SUCCESS;
}

int tgpuTransportRegisterWindow(TgpuTransport *transport,
                                TgpuMemory source_memory, u64 source_va,
                                TgpuMemory target_memory, u64 target_va,
                                size_t size)
{
    u64 source_offset;
    u64 target_offset;
    int status;

    if (!transport || (transport->state != TGPU_TRANSPORT_CONNECTED &&
                       transport->state != TGPU_TRANSPORT_COMPLETE) ||
        !size || size > GPGPU_DMA_MAX_BYTES) {
        return TGPU_ERROR_INVALID;
    }
    status = transport_generations_valid(transport);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    status = transport_window(transport->source_context, source_memory,
                              source_va, size, TGPU_VM_READ,
                              &source_offset);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    status = transport_window(transport->target_context, target_memory,
                              target_va, size, TGPU_VM_WRITE,
                              &target_offset);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    transport->source_memory = source_memory;
    transport->target_memory = target_memory;
    transport->source_va = source_va;
    transport->target_va = target_va;
    transport->source_offset = source_offset;
    transport->target_offset = target_offset;
    transport->size = size;
    transport->completed_bytes = 0;
    transport->terminal_status = TGPU_ERROR_NOT_READY;
    transport->state = TGPU_TRANSPORT_WINDOW_READY;
    return TGPU_SUCCESS;
}

int tgpuTransportPost(TgpuTransport *transport, u64 request_id,
                      TgpuStream source_stream, TgpuStream target_stream)
{
    TgpuTransport pending;
    u64 source_offset;
    u64 target_offset;
    u32 chunk;
    int status;

    if (!transport || (transport->state != TGPU_TRANSPORT_WINDOW_READY &&
                       transport->state != TGPU_TRANSPORT_COMPLETE) ||
        !request_id) {
        return TGPU_ERROR_INVALID;
    }
    status = transport_generations_valid(transport);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    if (transport_window(transport->source_context,
                         transport->source_memory,
                         transport->source_va, transport->size,
                         TGPU_VM_READ, &source_offset) !=
            TGPU_SUCCESS ||
        transport_window(transport->target_context,
                         transport->target_memory,
                         transport->target_va, transport->size,
                         TGPU_VM_WRITE, &target_offset) !=
            TGPU_SUCCESS) {
        return TGPU_ERROR_INVALID;
    }
    pending = *transport;
    pending.slot = TGPU_TRANSPORT_SLOTS;
    pending.source_host = 0;
    pending.target_host = 0;
    pending.staging = NULL;
    for (u32 slot = 0; slot < TGPU_TRANSPORT_SLOTS; slot++) {
        u32 expected = 0;

        if (__atomic_compare_exchange_n(&transport_slots[slot].active,
                                        &expected,
                                        1, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            pending.slot = slot;
            break;
        }
    }
    if (pending.slot == TGPU_TRANSPORT_SLOTS) {
        return TGPU_ERROR_BUSY;
    }
    chunk = transport->size < TGPU_TRANSPORT_CHUNK_BYTES
          ? (u32)transport->size : TGPU_TRANSPORT_CHUNK_BYTES;
    status = transport_slot_prepare(&transport_slots[pending.slot]);
    if (status != TGPU_SUCCESS) {
        transport_release(&pending);
        return status;
    }
    pending.staging = transport_slots[pending.slot].buffer;
    status = tgpuHostRegister(transport->source_context,
                              &pending.source_host,
                              pending.staging, chunk, 0);
    if (status != TGPU_SUCCESS) {
        transport_release(&pending);
        return status;
    }
    status = tgpuHostRegister(transport->target_context,
                              &pending.target_host,
                              pending.staging, chunk, 0);
    if (status != TGPU_SUCCESS) {
        transport_release(&pending);
        return status;
    }
    status = tgpuMemcpyAsync(transport->source_context,
                             transport->source_memory,
                             source_offset,
                             pending.staging, chunk,
                             TGPU_MEMCPY_DEVICE_TO_HOST, source_stream);
    if (status != TGPU_SUCCESS) {
        transport_release(&pending);
        return status;
    }
    transport->slot = pending.slot;
    transport->staging = pending.staging;
    transport->source_host = pending.source_host;
    transport->target_host = pending.target_host;
    transport->source_offset = source_offset;
    transport->target_offset = target_offset;
    transport->source_stream = source_stream;
    transport->target_stream = target_stream;
    transport->request_id = request_id;
    transport->chunk_bytes = chunk;
    transport->completed_bytes = 0;
    transport->terminal_status = TGPU_ERROR_NOT_READY;
    transport->state = TGPU_TRANSPORT_SOURCE_PENDING;
    return TGPU_SUCCESS;
}

int tgpuTransportAbort(TgpuTransport *transport)
{
    if (!transport || transport->state == TGPU_TRANSPORT_DISCONNECTED) {
        return TGPU_ERROR_INVALID;
    }
    if (transport->state == TGPU_TRANSPORT_SOURCE_PENDING) {
        (void)tgpuStreamSynchronize(transport->source_context,
                                     transport->source_stream);
    } else if (transport->state == TGPU_TRANSPORT_TARGET_PENDING) {
        (void)tgpuStreamSynchronize(transport->target_context,
                                     transport->target_stream);
    }
    transport_release(transport);
    transport->state = TGPU_TRANSPORT_ABORTED;
    if (transport->terminal_status == TGPU_ERROR_NOT_READY) {
        transport->terminal_status = TGPU_ERROR_EXECUTION;
    }
    return TGPU_SUCCESS;
}

int tgpuTransportProgress(TgpuTransport *transport)
{
    int status;
    u64 offset;

    if (!transport) {
        return TGPU_ERROR_INVALID;
    }
    if (transport->state == TGPU_TRANSPORT_COMPLETE ||
        transport->state == TGPU_TRANSPORT_ABORTED) {
        return transport->terminal_status;
    }
    if (transport->state != TGPU_TRANSPORT_SOURCE_PENDING &&
        transport->state != TGPU_TRANSPORT_TARGET_PENDING) {
        return TGPU_ERROR_INVALID;
    }
    status = transport_generations_valid(transport);
    if (status != TGPU_SUCCESS) {
        transport->terminal_status = status;
        (void)tgpuTransportAbort(transport);
        return status;
    }
    status = transport->state == TGPU_TRANSPORT_SOURCE_PENDING
           ? tgpuStreamQuery(transport->source_context,
                             transport->source_stream)
           : tgpuStreamQuery(transport->target_context,
                             transport->target_stream);
    if (status == TGPU_ERROR_NOT_READY) {
        return status;
    }
    if (status != TGPU_SUCCESS) {
        transport->terminal_status = status;
        (void)tgpuTransportAbort(transport);
        return status;
    }
    if (transport->state == TGPU_TRANSPORT_SOURCE_PENDING) {
        status = transport_window(transport->source_context,
                                  transport->source_memory,
                                  transport->source_va +
                                      transport->completed_bytes,
                                  transport->chunk_bytes,
                                  TGPU_VM_READ, &offset);
        if (status == TGPU_SUCCESS) {
            status = transport_window(transport->target_context,
                                  transport->target_memory,
                                  transport->target_va +
                                      transport->completed_bytes,
                                  transport->chunk_bytes,
                                  TGPU_VM_WRITE, &offset);
        }
        if (status == TGPU_SUCCESS) {
            status = tgpuMemcpyAsync(transport->target_context,
                                     transport->target_memory, offset,
                                     transport->staging,
                                     transport->chunk_bytes,
                                     TGPU_MEMCPY_HOST_TO_DEVICE,
                                     transport->target_stream);
        }
        if (status == TGPU_SUCCESS) {
            transport->state = TGPU_TRANSPORT_TARGET_PENDING;
            return TGPU_ERROR_NOT_READY;
        }
    } else {
        status = transport_window(transport->source_context,
                                  transport->source_memory,
                                  transport->source_va +
                                      transport->completed_bytes,
                                  transport->chunk_bytes,
                                  TGPU_VM_READ, &offset);
        if (status == TGPU_SUCCESS) {
            status = transport_window(transport->target_context,
                                  transport->target_memory,
                                  transport->target_va +
                                      transport->completed_bytes,
                                  transport->chunk_bytes,
                                  TGPU_VM_WRITE, &offset);
        }
        if (status == TGPU_SUCCESS) {
            transport->completed_bytes += transport->chunk_bytes;
            if (transport->completed_bytes == transport->size) {
                transport_release(transport);
                transport->state = TGPU_TRANSPORT_COMPLETE;
                transport->terminal_status = TGPU_SUCCESS;
                return TGPU_SUCCESS;
            }
            transport->chunk_bytes =
                transport->size - transport->completed_bytes <
                    TGPU_TRANSPORT_CHUNK_BYTES
                ? (u32)(transport->size - transport->completed_bytes)
                : TGPU_TRANSPORT_CHUNK_BYTES;
            status = transport_window(transport->source_context,
                                      transport->source_memory,
                                      transport->source_va +
                                          transport->completed_bytes,
                                      transport->chunk_bytes,
                                      TGPU_VM_READ, &offset);
            if (status == TGPU_SUCCESS) {
                status = tgpuMemcpyAsync(transport->source_context,
                                         transport->source_memory, offset,
                                         transport->staging,
                                         transport->chunk_bytes,
                                         TGPU_MEMCPY_DEVICE_TO_HOST,
                                         transport->source_stream);
            }
            if (status == TGPU_SUCCESS) {
                transport->state = TGPU_TRANSPORT_SOURCE_PENDING;
                return TGPU_ERROR_NOT_READY;
            }
        }
    }
    transport->terminal_status = status;
    (void)tgpuTransportAbort(transport);
    return status;
}

int tgpuTransportCompletion(TgpuTransport *transport, u64 *completed_bytes)
{
    int status = tgpuTransportProgress(transport);

    if (completed_bytes && transport) {
        *completed_bytes = transport->completed_bytes;
    }
    return status;
}
