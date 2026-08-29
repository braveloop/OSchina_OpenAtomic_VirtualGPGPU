#include <rvos/tgpu_runtime_api.h>
#include <rvos/string.h>

/* Access the explicit-context implementation hidden by facade macros. */
#undef tgpuGetDeviceProperties
#undef tgpuMalloc
#undef tgpuFree
#undef tgpuMemcpy
#undef tgpuMemcpyAsync
#undef tgpuMemcpy2DAsync
#undef tgpuMallocHost
#undef tgpuFreeHost
#undef tgpuHostRegister
#undef tgpuHostUnregister
#undef tgpuStreamCreate
#undef tgpuStreamCreateWithFlags
#undef tgpuStreamCreateWithPriority
#undef tgpuStreamDestroy
#undef tgpuStreamQuery
#undef tgpuStreamSynchronize
#undef tgpuStreamGetFlags
#undef tgpuStreamGetPriority
#undef tgpuStreamWaitEvent
#undef tgpuEventCreate
#undef tgpuEventCreateWithFlags
#undef tgpuEventDestroy
#undef tgpuEventRecord
#undef tgpuEventQuery
#undef tgpuEventSynchronize
#undef tgpuEventElapsedTime

#define TGPU_RUNTIME_MAX_ALLOCATIONS 64U
#define TGPU_RUNTIME_MAX_HOST_REGIONS 16U
#define TGPU_RUNTIME_STATE_COLD 0x54474330U
#define TGPU_RUNTIME_STATE_READY 0x54474331U

typedef struct {
    bool active;
    TgpuContext context;
    TgpuMemory memory;
    u64 address;
    u64 size;
} TgpuRuntimeAllocation;

typedef struct {
    bool active;
    bool allocated;
    TgpuContext context;
    TgpuHostMemory host_memory;
    u64 address;
    u64 size;
} TgpuRuntimeHostRegion;

static int runtime_device = -1;
static TgpuContext runtime_context;
static tgpuError_t runtime_last_error = tgpuSuccess;
static TgpuRuntimeAllocation runtime_allocations[
    TGPU_RUNTIME_MAX_ALLOCATIONS];
static TgpuRuntimeHostRegion runtime_host_regions[
    TGPU_RUNTIME_MAX_HOST_REGIONS];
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
    memset(runtime_host_regions, 0, sizeof(runtime_host_regions));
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

static TgpuRuntimeHostRegion *find_host_region(const void *pointer,
                                               size_t size,
                                               bool exact_start)
{
    u64 address = (u64)pointer;

    for (u32 index = 0; index < TGPU_RUNTIME_MAX_HOST_REGIONS; index++) {
        TgpuRuntimeHostRegion *region = &runtime_host_regions[index];
        u64 offset;

        if (!region->active || region->context != runtime_context ||
            address < region->address) {
            continue;
        }
        offset = address - region->address;
        if ((exact_start && offset) || offset > region->size ||
            size > region->size - offset) {
            continue;
        }
        return region;
    }
    return NULL;
}

static int runtime_rectangle_span(size_t pitch, size_t width,
                                  size_t height, size_t *span)
{
    size_t rows;

    if (!span || !width || !height || width > pitch) {
        return -1;
    }
    rows = height - 1;
    if (rows && pitch > (~(size_t)0 - width) / rows) {
        return -1;
    }
    *span = rows * pitch + width;
    return 0;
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

tgpuError_t tgpuRuntimeMemcpy2DAsync(void *destination,
                                     size_t destination_pitch,
                                     const void *source,
                                     size_t source_pitch,
                                     size_t width, size_t height,
                                     tgpuMemcpyKind kind,
                                     tgpuStream_t stream)
{
    TgpuRuntimeAllocation *allocation;
    size_t destination_span;
    size_t source_span;
    u64 offset;
    tgpuError_t status;

    if (!destination || !source ||
        runtime_rectangle_span(destination_pitch, width, height,
                               &destination_span) != 0 ||
        runtime_rectangle_span(source_pitch, width, height,
                               &source_span) != 0) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (kind == tgpuMemcpyDefault) {
        bool destination_device =
            find_allocation(destination, destination_span, false) != NULL;
        bool source_device =
            find_allocation(source, source_span, false) != NULL;

        kind = destination_device && !source_device
             ? tgpuMemcpyHostToDevice :
               !destination_device && source_device
             ? tgpuMemcpyDeviceToHost :
               !destination_device && !source_device
             ? tgpuMemcpyHostToHost : tgpuMemcpyDeviceToDevice;
    }
    if (kind == tgpuMemcpyHostToHost) {
        status = tgpuStreamQuery(runtime_context, stream);
        if (status != tgpuSuccess && status != tgpuErrorNotReady) {
            return remember_error(status);
        }
        for (size_t row = 0; row < height; row++) {
            memcpy((u8 *)destination + row * destination_pitch,
                   (const u8 *)source + row * source_pitch, width);
        }
        return remember_error(tgpuSuccess);
    }
    if (kind == tgpuMemcpyHostToDevice) {
        allocation = find_allocation(destination, destination_span, false);
        if (!allocation) {
            return remember_error(tgpuErrorInvalidValue);
        }
        offset = (u64)destination - allocation->address;
        status = tgpuMemcpy2DAsync(
            runtime_context, allocation->memory, offset,
            destination_pitch, (void *)source, source_pitch,
            width, height, TGPU_MEMCPY_HOST_TO_DEVICE, stream);
        return remember_error(status);
    }
    if (kind == tgpuMemcpyDeviceToHost) {
        allocation = find_allocation(source, source_span, false);
        if (!allocation) {
            return remember_error(tgpuErrorInvalidValue);
        }
        offset = (u64)source - allocation->address;
        status = tgpuMemcpy2DAsync(
            runtime_context, allocation->memory, offset,
            source_pitch, destination, destination_pitch,
            width, height, TGPU_MEMCPY_DEVICE_TO_HOST, stream);
        return remember_error(status);
    }
    return remember_error(kind == tgpuMemcpyDeviceToDevice
        ? tgpuErrorNotSupported : tgpuErrorInvalidValue);
}

tgpuError_t tgpuRuntimeMallocHost(void **pointer, size_t size)
{
    TgpuRuntimeHostRegion *slot = NULL;
    TgpuHostMemory host_memory;
    tgpuError_t status;

    if (!pointer || !size) {
        return remember_error(tgpuErrorInvalidValue);
    }
    *pointer = NULL;
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_HOST_REGIONS; index++) {
        if (!runtime_host_regions[index].active) {
            slot = &runtime_host_regions[index];
            break;
        }
    }
    if (!slot) {
        return remember_error(tgpuErrorMemoryAllocation);
    }
    status = tgpuHostAlloc(runtime_context, &host_memory,
                           pointer, size, 0);
    if (status != tgpuSuccess) {
        *pointer = NULL;
        return remember_error(status);
    }
    *slot = (TgpuRuntimeHostRegion) {
        .active = true,
        .allocated = true,
        .context = runtime_context,
        .host_memory = host_memory,
        .address = (u64)*pointer,
        .size = size,
    };
    return remember_error(tgpuSuccess);
}

tgpuError_t tgpuRuntimeFreeHost(void *pointer)
{
    TgpuRuntimeHostRegion *region;
    tgpuError_t status;

    if (!pointer) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    region = find_host_region(pointer, 0, true);
    if (!region || !region->allocated) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuHostFree(runtime_context, region->host_memory, pointer);
    if (status == tgpuSuccess) {
        memset(region, 0, sizeof(*region));
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeHostRegister(void *pointer, size_t size, u32 flags)
{
    TgpuRuntimeHostRegion *slot = NULL;
    TgpuHostMemory host_memory;
    tgpuError_t status;

    if (!pointer || !size || flags != tgpuHostRegisterDefault) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (find_host_region(pointer, size, false)) {
        return remember_error(tgpuErrorResourceBusy);
    }
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_HOST_REGIONS; index++) {
        if (!runtime_host_regions[index].active) {
            slot = &runtime_host_regions[index];
            break;
        }
    }
    if (!slot) {
        return remember_error(tgpuErrorMemoryAllocation);
    }
    status = tgpuHostRegister(runtime_context, &host_memory,
                              pointer, size, flags);
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    *slot = (TgpuRuntimeHostRegion) {
        .active = true,
        .allocated = false,
        .context = runtime_context,
        .host_memory = host_memory,
        .address = (u64)pointer,
        .size = size,
    };
    return remember_error(tgpuSuccess);
}

tgpuError_t tgpuRuntimeHostUnregister(void *pointer)
{
    TgpuRuntimeHostRegion *region;
    tgpuError_t status;

    if (!pointer) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    region = find_host_region(pointer, 0, true);
    if (!region || region->allocated) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuHostUnregister(runtime_context, region->host_memory,
                                pointer);
    if (status == tgpuSuccess) {
        memset(region, 0, sizeof(*region));
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeStreamCreate(tgpuStream_t *stream)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamCreate(runtime_context, stream);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeStreamCreateWithFlags(tgpuStream_t *stream,
                                             u32 flags)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamCreateWithFlags(runtime_context, stream, flags);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeStreamCreateWithPriority(tgpuStream_t *stream,
                                                u32 flags, int priority)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamCreateWithPriority(runtime_context, stream,
                                              flags, priority);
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

tgpuError_t tgpuRuntimeStreamGetFlags(tgpuStream_t stream, u32 *flags)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamGetFlags(runtime_context, stream, flags);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeStreamGetPriority(tgpuStream_t stream,
                                         int *priority)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamGetPriority(runtime_context, stream, priority);
    }
    return remember_error(status);
}

tgpuError_t tgpuDeviceGetStreamPriorityRange(int *least_priority,
                                             int *greatest_priority)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamGetPriorityRange(runtime_context,
                                            least_priority,
                                            greatest_priority);
    }
    return remember_error(status);
}

tgpuError_t tgpuRuntimeStreamWaitEvent(tgpuStream_t stream,
                                       tgpuEvent_t event, u32 flags)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuStreamWaitEvent(runtime_context, stream,
                                     event, flags);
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

tgpuError_t tgpuRuntimeEventCreateWithFlags(tgpuEvent_t *event, u32 flags)
{
    tgpuError_t status = ensure_context();

    if (status == tgpuSuccess) {
        status = tgpuEventCreateWithFlags(runtime_context, event, flags);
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

/* Convert nanoseconds/1,000,000 to a positive IEEE-754 binary32 value using
 * integer arithmetic.  RVOS user programs use an RV64IMAC soft-float ABI and
 * are linked without libgcc, so emitting an ordinary float division here
 * would introduce an unavailable compiler-runtime helper. */
static u32 event_milliseconds_bits(u64 nanoseconds)
{
    const u64 divisor = 1000000ULL;
    u64 significand;
    int exponent;

    if (!nanoseconds) {
        return 0;
    }
    if (nanoseconds >= divisor) {
        u64 whole = nanoseconds / divisor;

        exponent = 0;
        while (whole >>= 1) {
            exponent++;
        }
    } else {
        u64 scaled = nanoseconds;

        exponent = 0;
        do {
            scaled <<= 1;
            exponent--;
        } while (scaled < divisor);
    }
    if (exponent >= 23) {
        u64 rounding_divisor = divisor << (exponent - 23);
        u64 remainder;

        significand = nanoseconds / rounding_divisor;
        remainder = nanoseconds % rounding_divisor;
        if (remainder > rounding_divisor / 2 ||
            (remainder == rounding_divisor / 2 &&
             (significand & 1))) {
            significand++;
        }
    } else {
        u32 shift = (u32)(23 - exponent);
        u64 numerator = nanoseconds << shift;
        u64 remainder;

        significand = numerator / divisor;
        remainder = numerator % divisor;
        if (remainder > divisor / 2 ||
            (remainder == divisor / 2 && (significand & 1))) {
            significand++;
        }
    }
    if (significand >= (1ULL << 24)) {
        significand >>= 1;
        exponent++;
    }
    return (u32)(exponent + 127) << 23 |
           ((u32)significand & 0x7fffffU);
}

tgpuError_t tgpuRuntimeEventElapsedTime(float *milliseconds,
                                        tgpuEvent_t start,
                                        tgpuEvent_t stop)
{
    u64 elapsed_ns;
    u32 bits;
    tgpuError_t status;

    if (!milliseconds) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status == tgpuSuccess) {
        status = tgpuEventElapsedTimeNs(runtime_context, &elapsed_ns,
                                        start, stop);
    }
    if (status == tgpuSuccess) {
        bits = event_milliseconds_bits(elapsed_ns);
        memcpy(milliseconds, &bits, sizeof(bits));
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
