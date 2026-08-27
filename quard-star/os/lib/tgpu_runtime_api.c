#include <rvos/tgpu_runtime_api.h>
#include <rvos/string.h>

/* Access the explicit-context implementation hidden by facade macros. */
#undef tgpuGetDeviceProperties
#undef tgpuMalloc
#undef tgpuFree
#undef tgpuMemcpy
#undef tgpuMemcpyAsync
#undef tgpuStreamCreate
#undef tgpuStreamDestroy
#undef tgpuStreamQuery
#undef tgpuStreamSynchronize
#undef tgpuEventCreate
#undef tgpuEventDestroy
#undef tgpuEventRecord
#undef tgpuEventQuery
#undef tgpuEventSynchronize

#define TGPU_RUNTIME_MAX_ALLOCATIONS 64U
#define TGPU_RUNTIME_STATE_COLD 0x54474330U
#define TGPU_RUNTIME_STATE_READY 0x54474331U

typedef struct {
    bool active;
    TgpuContext context;
    TgpuMemory memory;
    u64 address;
    u64 size;
} TgpuRuntimeAllocation;

static int runtime_device = -1;
static TgpuContext runtime_context;
static tgpuError_t runtime_last_error = tgpuSuccess;
static TgpuRuntimeAllocation runtime_allocations[
    TGPU_RUNTIME_MAX_ALLOCATIONS];
/* Non-zero initializers stay in .data even on the minimal RVOS ELF loader. */
static u32 runtime_state = TGPU_RUNTIME_STATE_COLD;

static void runtime_initialize(void)
{
    if (runtime_state == TGPU_RUNTIME_STATE_READY) {
        return;
    }
    runtime_device = -1;
    runtime_context = 0;
    runtime_last_error = tgpuSuccess;
    memset(runtime_allocations, 0, sizeof(runtime_allocations));
    runtime_state = TGPU_RUNTIME_STATE_READY;
}

static tgpuError_t remember_error(tgpuError_t status)
{
    runtime_initialize();
    runtime_last_error = status;
    return status;
}

static tgpuError_t ensure_context(void)
{
    tgpuError_t status;

    runtime_initialize();
    if (runtime_context) {
        return tgpuSuccess;
    }
    if (runtime_device < 0) {
        runtime_device = 0;
    }
    if (runtime_device != 0) {
        return tgpuErrorInvalidValue;
    }
    status = tgpuContextCreate(&runtime_context);
    if (status != tgpuSuccess) {
        runtime_context = 0;
    }
    return status;
}

static TgpuRuntimeAllocation *find_allocation(const void *pointer,
                                              size_t size,
                                              bool exact_start)
{
    u64 address = (u64)pointer;

    for (u32 index = 0; index < TGPU_RUNTIME_MAX_ALLOCATIONS; index++) {
        TgpuRuntimeAllocation *allocation = &runtime_allocations[index];
        u64 offset;

        if (!allocation->active || allocation->context != runtime_context ||
            address < allocation->address) {
            continue;
        }
        offset = address - allocation->address;
        if ((exact_start && offset) || offset > allocation->size ||
            size > allocation->size - offset) {
            continue;
        }
        return allocation;
    }
    return NULL;
}

tgpuError_t tgpuGetDeviceCount(int *count)
{
    TgpuDeviceProperties properties;
    tgpuError_t status;

    runtime_initialize();
    if (!count) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuGetDeviceProperties(&properties);
    *count = status == tgpuSuccess ? 1 : 0;
    return remember_error(status);
}

tgpuError_t tgpuRuntimeGetDeviceProperties(tgpuDeviceProp *properties,
                                           int device)
{
    runtime_initialize();
    if (!properties || device != 0) {
        return remember_error(tgpuErrorInvalidValue);
    }
    return remember_error(tgpuGetDeviceProperties(properties));
}

tgpuError_t tgpuSetDevice(int device)
{
    tgpuError_t status;

    runtime_initialize();
    if (device != 0 || (runtime_context && runtime_device != device)) {
        return remember_error(tgpuErrorInvalidValue);
    }
    runtime_device = device;
    status = ensure_context();
    return remember_error(status);
}

tgpuError_t tgpuGetDevice(int *device)
{
    tgpuError_t status;

    if (!device) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status == tgpuSuccess) {
        *device = runtime_device;
    }
    return remember_error(status);
}

tgpuError_t tgpuGetCurrentContext(TgpuContext *context)
{
    tgpuError_t status;

    if (!context) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status == tgpuSuccess) {
        *context = runtime_context;
    }
    return remember_error(status);
}

tgpuError_t tgpuDeviceSynchronize(void)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuContextSynchronize(runtime_context);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeMalloc(void **device_pointer, size_t size)
{
    TgpuRuntimeAllocation *slot = NULL;
    TgpuMemory memory;
    u64 address;
    tgpuError_t status;

    if (!device_pointer || !size) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_ALLOCATIONS; index++) {
        if (!runtime_allocations[index].active) {
            slot = &runtime_allocations[index];
            break;
        }
    }
    if (!slot) {
        return remember_error(tgpuErrorMemoryAllocation);
    }
    status = tgpuMalloc(runtime_context, &memory, &address, size);
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    *slot = (TgpuRuntimeAllocation) {
        .active = true,
        .context = runtime_context,
        .memory = memory,
        .address = address,
        .size = size,
    };
    *device_pointer = (void *)address;
    return remember_error(tgpuSuccess);
}

tgpuError_t tgpuRuntimeFree(void *device_pointer)
{
    TgpuRuntimeAllocation *allocation;
    tgpuError_t status;

    if (!device_pointer || ensure_context() != tgpuSuccess) {
        return remember_error(tgpuErrorInvalidValue);
    }
    allocation = find_allocation(device_pointer, 0, true);
    if (!allocation) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuFree(runtime_context, allocation->memory);
    if (status == tgpuSuccess) {
        memset(allocation, 0, sizeof(*allocation));
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeMemcpy(void *destination, const void *source,
                              size_t size, tgpuMemcpyKind kind)
{
    TgpuRuntimeAllocation *allocation;
    u64 offset;
    tgpuError_t status;

    if (!destination || !source || !size) {
        return remember_error(tgpuErrorInvalidValue);
    }
    if (kind == tgpuMemcpyHostToHost) {
        memcpy(destination, source, size);
        return remember_error(tgpuSuccess);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (kind == tgpuMemcpyDefault) {
        bool destination_device =
            find_allocation(destination, size, false) != NULL;
        bool source_device = find_allocation(source, size, false) != NULL;

        kind = destination_device && !source_device
             ? tgpuMemcpyHostToDevice :
               !destination_device && source_device
             ? tgpuMemcpyDeviceToHost :
               !destination_device && !source_device
             ? tgpuMemcpyHostToHost : tgpuMemcpyDeviceToDevice;
        if (kind == tgpuMemcpyHostToHost) {
            memcpy(destination, source, size);
            return remember_error(tgpuSuccess);
        }
    }
    if (kind == tgpuMemcpyHostToDevice) {
        allocation = find_allocation(destination, size, false);
        if (!allocation) {
            return remember_error(tgpuErrorInvalidValue);
        }
        offset = (u64)destination - allocation->address;
        status = tgpuMemcpy(runtime_context, allocation->memory, offset,
                            (void *)source, size,
                            TGPU_MEMCPY_HOST_TO_DEVICE);
        return remember_error(status);
    }
    if (kind == tgpuMemcpyDeviceToHost) {
        allocation = find_allocation(source, size, false);
        if (!allocation) {
            return remember_error(tgpuErrorInvalidValue);
        }
        offset = (u64)source - allocation->address;
        status = tgpuMemcpy(runtime_context, allocation->memory, offset,
                            destination, size,
                            TGPU_MEMCPY_DEVICE_TO_HOST);
        return remember_error(status);
    }
    return remember_error(kind == tgpuMemcpyDeviceToDevice
        ? tgpuErrorNotSupported : tgpuErrorInvalidValue);
}

tgpuError_t tgpuRuntimeMemcpyAsync(void *destination, const void *source,
                                   size_t size, tgpuMemcpyKind kind,
                                   tgpuStream_t stream)
{
    TgpuRuntimeAllocation *allocation;
    u64 offset;
    tgpuError_t status;

    if (!destination || !source || !size) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (kind == tgpuMemcpyDefault) {
        bool destination_device =
            find_allocation(destination, size, false) != NULL;
        bool source_device = find_allocation(source, size, false) != NULL;

        kind = destination_device && !source_device
             ? tgpuMemcpyHostToDevice :
               !destination_device && source_device
             ? tgpuMemcpyDeviceToHost :
               !destination_device && !source_device
             ? tgpuMemcpyHostToHost : tgpuMemcpyDeviceToDevice;
    }
    if (kind == tgpuMemcpyHostToHost) {
        /* NVIDIA likewise defines H2H Async as host-synchronous.  Validate
         * the stream handle without requiring it to be idle. */
        status = tgpuStreamQuery(runtime_context, stream);
        if (status != tgpuSuccess && status != tgpuErrorNotReady) {
            return remember_error(status);
        }
        memcpy(destination, source, size);
        return remember_error(tgpuSuccess);
    }
    if (kind == tgpuMemcpyHostToDevice) {
        allocation = find_allocation(destination, size, false);
        if (!allocation) {
            return remember_error(tgpuErrorInvalidValue);
        }
        offset = (u64)destination - allocation->address;
        status = tgpuMemcpyAsync(runtime_context, allocation->memory,
                                 offset, (void *)source, size,
                                 TGPU_MEMCPY_HOST_TO_DEVICE, stream);
        return remember_error(status);
    }
    if (kind == tgpuMemcpyDeviceToHost) {
        allocation = find_allocation(source, size, false);
        if (!allocation) {
            return remember_error(tgpuErrorInvalidValue);
        }
        offset = (u64)source - allocation->address;
        status = tgpuMemcpyAsync(runtime_context, allocation->memory,
                                 offset, destination, size,
                                 TGPU_MEMCPY_DEVICE_TO_HOST, stream);
        return remember_error(status);
    }
    return remember_error(kind == tgpuMemcpyDeviceToDevice
        ? tgpuErrorNotSupported : tgpuErrorInvalidValue);
}

tgpuError_t tgpuRuntimeStreamCreate(tgpuStream_t *stream)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamCreate(runtime_context, stream);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeStreamDestroy(tgpuStream_t stream)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamDestroy(runtime_context, stream);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeStreamQuery(tgpuStream_t stream)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamQuery(runtime_context, stream);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeStreamSynchronize(tgpuStream_t stream)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamSynchronize(runtime_context, stream);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeEventCreate(tgpuEvent_t *event)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuEventCreate(runtime_context, event);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeEventDestroy(tgpuEvent_t event)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuEventDestroy(runtime_context, event);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeEventRecord(tgpuEvent_t event,
                                   tgpuStream_t stream)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuEventRecord(runtime_context, event, stream);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeEventQuery(tgpuEvent_t event)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuEventQuery(runtime_context, event);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeEventSynchronize(tgpuEvent_t event)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuEventSynchronize(runtime_context, event);
    }
    return remember_error(status);
}

tgpuError_t tgpuLaunchKernelById(u32 kernel_id,
                                 const void *device_arguments,
                                 tgpuDim3 grid_dimension,
                                 tgpuDim3 block_dimension,
                                 size_t shared_memory,
                                 tgpuStream_t stream)
{
    TgpuRuntimeAllocation *allocation;
    u32 grid[3] = {
        grid_dimension.x, grid_dimension.y, grid_dimension.z,
    };
    u32 block[3] = {
        block_dimension.x, block_dimension.y, block_dimension.z,
    };
    u64 offset;
    tgpuError_t status = ensure_context();

    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    allocation = find_allocation(device_arguments, sizeof(u32), false);
    if (!allocation || shared_memory > ~(u32)0) {
        return remember_error(tgpuErrorInvalidValue);
    }
    offset = (u64)device_arguments - allocation->address;
    status = tgpuLaunchKernel(runtime_context, stream, kernel_id,
                              allocation->memory, offset,
                              grid, block, (u32)shared_memory);
    return remember_error(status);
}

const char *tgpuGetErrorName(tgpuError_t error)
{
    runtime_initialize();
    switch (error) {
    case tgpuSuccess: return "tgpuSuccess";
    case tgpuErrorInvalidValue: return "tgpuErrorInvalidValue";
    case tgpuErrorResourceBusy: return "tgpuErrorResourceBusy";
    case tgpuErrorLaunchTimeout: return "tgpuErrorLaunchTimeout";
    case tgpuErrorStale: return "tgpuErrorStale";
    case tgpuErrorMemoryAllocation: return "tgpuErrorMemoryAllocation";
    case tgpuErrorLaunchFailure: return "tgpuErrorLaunchFailure";
    case tgpuErrorNotSupported: return "tgpuErrorNotSupported";
    case tgpuErrorNotReady: return "tgpuErrorNotReady";
    default: return "tgpuErrorUnknown";
    }
}

const char *tgpuGetErrorString(tgpuError_t error)
{
    runtime_initialize();
    switch (error) {
    case tgpuSuccess: return "operation completed successfully";
    case tgpuErrorInvalidValue: return "invalid value, pointer or handle";
    case tgpuErrorResourceBusy: return "resource is busy";
    case tgpuErrorLaunchTimeout: return "GPU work timed out";
    case tgpuErrorStale: return "fence or handle belongs to an old reset generation";
    case tgpuErrorMemoryAllocation: return "GPU memory allocation failed";
    case tgpuErrorLaunchFailure: return "asynchronous GPU execution failed";
    case tgpuErrorNotSupported: return "operation is not supported";
    case tgpuErrorNotReady: return "asynchronous work is not complete";
    default: return "unrecognized tgpu error";
    }
}

tgpuError_t tgpuGetLastError(void)
{
    runtime_initialize();
    tgpuError_t error = runtime_last_error;

    runtime_last_error = tgpuSuccess;
    return error;
}

tgpuError_t tgpuPeekAtLastError(void)
{
    runtime_initialize();
    return runtime_last_error;
}
