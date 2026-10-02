#ifndef RVOS_TGPU_RUNTIME_API_H
#define RVOS_TGPU_RUNTIME_API_H

/*
 * CUDA-style RVOS UMD facade.
 *
 * Include this header in new applications.  It keeps the validated explicit
 * context/BO API in gpu_runtime.h as the implementation substrate, while the
 * macros at the bottom present current-device, device-pointer, stream and
 * event calls that are familiar to CUDA Runtime users.
 */
#include <rvos/gpu_runtime.h>

typedef int tgpuError_t;
typedef TgpuStream tgpuStream_t;
typedef TgpuEvent tgpuEvent_t;
typedef u32 tgpuGraph_t;
typedef u32 tgpuGraphExec_t;
typedef TgpuMemPool tgpuMemPool_t;
typedef TgpuDeviceProperties tgpuDeviceProp;

typedef struct tgpuMemLocation {
    u32 type;
    int id;
} tgpuMemLocation;

typedef struct tgpuMemPoolProps {
    u32 allocType;
    u32 handleTypes;
    tgpuMemLocation location;
    u64 reserved[4];
} tgpuMemPoolProps;

typedef enum tgpuMemPoolAttr {
    tgpuMemPoolReuseFollowEventDependencies =
        TGPU_MEM_POOL_REUSE_FOLLOW_EVENT_DEPENDENCIES,
    tgpuMemPoolReuseAllowOpportunistic =
        TGPU_MEM_POOL_REUSE_ALLOW_OPPORTUNISTIC,
    tgpuMemPoolReuseAllowInternalDependencies =
        TGPU_MEM_POOL_REUSE_ALLOW_INTERNAL_DEPENDENCIES,
    tgpuMemPoolAttrReleaseThreshold = TGPU_MEM_POOL_RELEASE_THRESHOLD,
    tgpuMemPoolAttrReservedMemCurrent =
        TGPU_MEM_POOL_RESERVED_MEM_CURRENT,
    tgpuMemPoolAttrReservedMemHigh = TGPU_MEM_POOL_RESERVED_MEM_HIGH,
    tgpuMemPoolAttrUsedMemCurrent = TGPU_MEM_POOL_USED_MEM_CURRENT,
    tgpuMemPoolAttrUsedMemHigh = TGPU_MEM_POOL_USED_MEM_HIGH,
} tgpuMemPoolAttr;

typedef struct tgpuDim3 {
    u32 x;
    u32 y;
    u32 z;
} tgpuDim3;

typedef enum tgpuMemcpyKind {
    tgpuMemcpyHostToHost = 0,
    tgpuMemcpyHostToDevice = 1,
    tgpuMemcpyDeviceToHost = 2,
    tgpuMemcpyDeviceToDevice = 3,
    tgpuMemcpyDefault = 4,
} tgpuMemcpyKind;

typedef enum tgpuStreamCaptureMode {
    tgpuStreamCaptureModeGlobal = 0,
    tgpuStreamCaptureModeThreadLocal = 1,
    tgpuStreamCaptureModeRelaxed = 2,
} tgpuStreamCaptureMode;

#define tgpuSuccess                    TGPU_SUCCESS
#define tgpuErrorInvalidValue          TGPU_ERROR_INVALID
#define tgpuErrorResourceBusy          TGPU_ERROR_BUSY
#define tgpuErrorLaunchTimeout         TGPU_ERROR_TIMEOUT
#define tgpuErrorStale                 TGPU_ERROR_STALE
#define tgpuErrorMemoryAllocation      TGPU_ERROR_NO_MEMORY
#define tgpuErrorLaunchFailure         TGPU_ERROR_EXECUTION
#define tgpuErrorNotSupported          TGPU_ERROR_NOT_SUPPORTED
#define tgpuErrorNotReady              TGPU_ERROR_NOT_READY
#define tgpuStreamDefault              ((tgpuStream_t)TGPU_STREAM_DEFAULT)
#define tgpuStreamNonBlocking          TGPU_STREAM_NON_BLOCKING
#define tgpuHostRegisterDefault        0U
#define tgpuEventDefault               TGPU_EVENT_DEFAULT
#define tgpuEventBlockingSync          TGPU_EVENT_BLOCKING_SYNC
#define tgpuEventDisableTiming         TGPU_EVENT_DISABLE_TIMING
#define tgpuPreloadedWeights           TGPU_PRELOAD_WEIGHTS
#define tgpuPreloadedSincos            TGPU_PRELOAD_SINCOS
#define tgpuMemAllocationTypePinned    TGPU_MEM_ALLOCATION_TYPE_PINNED
#define tgpuMemHandleTypeNone          TGPU_MEM_HANDLE_TYPE_NONE
#define tgpuMemLocationTypeDevice      TGPU_MEM_LOCATION_TYPE_DEVICE

#define tgpuMakeDim3(x_value, y_value, z_value) \
    ((tgpuDim3){ (u32)(x_value), (u32)(y_value), (u32)(z_value) })
#define TGPU_GRID(x_value, y_value, z_value) \
    tgpuMakeDim3((x_value), (y_value), (z_value))
#define TGPU_BLOCK(x_value, y_value, z_value) \
    tgpuMakeDim3((x_value), (y_value), (z_value))

tgpuError_t tgpuGetDeviceCount(int *count);
tgpuError_t tgpuRuntimeGetDeviceProperties(tgpuDeviceProp *properties,
                                           int device);
tgpuError_t tgpuSetDevice(int device);
tgpuError_t tgpuGetDevice(int *device);
tgpuError_t tgpuGetCurrentContext(TgpuContext *context);
tgpuError_t tgpuDeviceSynchronize(void);
tgpuError_t tgpuDeviceReset(void);

tgpuError_t tgpuRuntimeMalloc(void **device_pointer, size_t size);
tgpuError_t tgpuRuntimeMallocManaged(void **pointer, size_t size);
tgpuError_t tgpuRuntimeManagedGetInfo(const void *pointer,
                                      TgpuManagedRequest *query);
tgpuError_t tgpuRuntimeFree(void *device_pointer);
tgpuError_t tgpuRuntimeMallocAsync(void **device_pointer, size_t size,
                                   tgpuStream_t stream);
tgpuError_t tgpuRuntimeMallocFromPoolAsync(void **device_pointer,
                                           size_t size,
                                           tgpuMemPool_t pool,
                                           tgpuStream_t stream);
tgpuError_t tgpuRuntimeFreeAsync(void *device_pointer,
                                 tgpuStream_t stream);
tgpuError_t tgpuRuntimeMemPoolCreate(tgpuMemPool_t *pool,
                                     const tgpuMemPoolProps *properties);
tgpuError_t tgpuRuntimeMemPoolDestroy(tgpuMemPool_t pool);
tgpuError_t tgpuRuntimeMemPoolSetAttribute(tgpuMemPool_t pool,
                                           tgpuMemPoolAttr attribute,
                                           const void *value);
tgpuError_t tgpuRuntimeMemPoolGetAttribute(tgpuMemPool_t pool,
                                           tgpuMemPoolAttr attribute,
                                           void *value);
tgpuError_t tgpuRuntimeDeviceSetMemPool(int device, tgpuMemPool_t pool);
tgpuError_t tgpuRuntimeDeviceGetMemPool(tgpuMemPool_t *pool, int device);
tgpuError_t tgpuRuntimeDeviceGetDefaultMemPool(tgpuMemPool_t *pool,
                                               int device);
tgpuError_t tgpuImportPreloaded(TgpuPreloadKind kind,
                                void **device_pointer, size_t *size);
/* Zero-initialize a new transport. Reuse the same endpoints only after
 * COMPLETE; an active window or pending transfer is left untouched. */
tgpuError_t tgpuRuntimeTransportWindow(TgpuTransport *transport,
                                       TgpuContext source_context,
                                       const void *source,
                                       TgpuContext target_context,
                                       void *target, size_t size);
tgpuError_t tgpuRuntimeMemcpy(void *destination, const void *source,
                              size_t size, tgpuMemcpyKind kind);
tgpuError_t tgpuRuntimeMemcpyAsync(void *destination, const void *source,
                                   size_t size, tgpuMemcpyKind kind,
                                   tgpuStream_t stream);
tgpuError_t tgpuRuntimeMemcpy2DAsync(void *destination,
                                     size_t destination_pitch,
                                     const void *source,
                                     size_t source_pitch,
                                     size_t width, size_t height,
                                     tgpuMemcpyKind kind,
                                     tgpuStream_t stream);
tgpuError_t tgpuRuntimeMallocHost(void **pointer, size_t size);
tgpuError_t tgpuRuntimeFreeHost(void *pointer);
tgpuError_t tgpuRuntimeHostRegister(void *pointer, size_t size, u32 flags);
tgpuError_t tgpuRuntimeHostUnregister(void *pointer);

tgpuError_t tgpuRuntimeStreamCreate(tgpuStream_t *stream);
tgpuError_t tgpuRuntimeStreamCreateWithFlags(tgpuStream_t *stream,
                                             u32 flags);
tgpuError_t tgpuRuntimeStreamCreateWithPriority(tgpuStream_t *stream,
                                                u32 flags, int priority);
tgpuError_t tgpuRuntimeStreamDestroy(tgpuStream_t stream);
tgpuError_t tgpuRuntimeStreamQuery(tgpuStream_t stream);
tgpuError_t tgpuRuntimeStreamSynchronize(tgpuStream_t stream);
tgpuError_t tgpuRuntimeStreamGetFlags(tgpuStream_t stream, u32 *flags);
tgpuError_t tgpuRuntimeStreamGetPriority(tgpuStream_t stream,
                                         int *priority);
tgpuError_t tgpuDeviceGetStreamPriorityRange(int *least_priority,
                                             int *greatest_priority);
tgpuError_t tgpuRuntimeStreamWaitEvent(tgpuStream_t stream,
                                       tgpuEvent_t event, u32 flags);
tgpuError_t tgpuRuntimeStreamBeginCapture(tgpuStream_t stream,
                                          tgpuStreamCaptureMode mode);
tgpuError_t tgpuRuntimeStreamEndCapture(tgpuStream_t stream,
                                        tgpuGraph_t *graph);

tgpuError_t tgpuRuntimeEventCreate(tgpuEvent_t *event);
tgpuError_t tgpuRuntimeEventCreateWithFlags(tgpuEvent_t *event, u32 flags);
tgpuError_t tgpuRuntimeEventDestroy(tgpuEvent_t event);
tgpuError_t tgpuRuntimeEventRecord(tgpuEvent_t event,
                                   tgpuStream_t stream);
tgpuError_t tgpuRuntimeEventQuery(tgpuEvent_t event);
tgpuError_t tgpuRuntimeEventSynchronize(tgpuEvent_t event);
tgpuError_t tgpuRuntimeEventElapsedTime(float *milliseconds,
                                        tgpuEvent_t start,
                                        tgpuEvent_t stop);
tgpuError_t tgpuRuntimeGraphInstantiate(tgpuGraphExec_t *graph_exec,
                                        tgpuGraph_t graph);
tgpuError_t tgpuRuntimeGraphLaunch(tgpuGraphExec_t graph_exec,
                                   tgpuStream_t stream);
tgpuError_t tgpuRuntimeGraphDestroy(tgpuGraph_t graph);
tgpuError_t tgpuRuntimeGraphExecDestroy(tgpuGraphExec_t graph_exec);

/*
 * The project currently registers RV32 kernels by numeric ID.  This helper
 * gives the launch CUDA-like dim3/stream ordering without pretending that a
 * host function pointer is a PTX/SASS kernel symbol.
 */
tgpuError_t tgpuLaunchKernelById(u32 kernel_id,
                                 const void *device_arguments,
                                 tgpuDim3 grid_dimension,
                                 tgpuDim3 block_dimension,
                                 size_t shared_memory,
                                 tgpuStream_t stream);

const char *tgpuGetErrorName(tgpuError_t error);
const char *tgpuGetErrorString(tgpuError_t error);
tgpuError_t tgpuGetLastError(void);
tgpuError_t tgpuPeekAtLastError(void);

/*
 * These function-like macros intentionally activate only for applications
 * that include this facade.  Existing code including gpu_runtime.h keeps its
 * explicit context/BO signatures and remains source compatible.
 */
#define tgpuGetDeviceProperties(properties, device) \
    tgpuRuntimeGetDeviceProperties((properties), (device))
#define tgpuMalloc(device_pointer, size) \
    tgpuRuntimeMalloc((void **)(device_pointer), (size))
#define tgpuMallocManaged(pointer, size) \
    tgpuRuntimeMallocManaged((void **)(pointer), (size))
#define tgpuFree(device_pointer) \
    tgpuRuntimeFree((void *)(device_pointer))
#define tgpuMallocAsync(device_pointer, size, stream) \
    tgpuRuntimeMallocAsync((void **)(device_pointer), (size), (stream))
#define tgpuMallocFromPoolAsync(device_pointer, size, pool, stream) \
    tgpuRuntimeMallocFromPoolAsync((void **)(device_pointer), (size), \
                                   (pool), (stream))
#define tgpuFreeAsync(device_pointer, stream) \
    tgpuRuntimeFreeAsync((void *)(device_pointer), (stream))
#define tgpuMemPoolCreate(pool, properties) \
    tgpuRuntimeMemPoolCreate((pool), (properties))
#define tgpuMemPoolDestroy(pool) \
    tgpuRuntimeMemPoolDestroy((pool))
#define tgpuMemPoolSetAttribute(pool, attribute, value) \
    tgpuRuntimeMemPoolSetAttribute((pool), (attribute), (value))
#define tgpuMemPoolGetAttribute(pool, attribute, value) \
    tgpuRuntimeMemPoolGetAttribute((pool), (attribute), (value))
#define tgpuDeviceSetMemPool(device, pool) \
    tgpuRuntimeDeviceSetMemPool((device), (pool))
#define tgpuDeviceGetMemPool(pool, device) \
    tgpuRuntimeDeviceGetMemPool((pool), (device))
#define tgpuDeviceGetDefaultMemPool(pool, device) \
    tgpuRuntimeDeviceGetDefaultMemPool((pool), (device))
#define tgpuMemcpy(destination, source, size, kind) \
    tgpuRuntimeMemcpy((void *)(destination), (const void *)(source), \
                      (size), (kind))
#define tgpuMemcpyAsync(destination, source, size, kind, stream) \
    tgpuRuntimeMemcpyAsync((void *)(destination), \
                           (const void *)(source), (size), (kind), (stream))
#define tgpuMemcpy2DAsync(destination, destination_pitch, source, \
                          source_pitch, width, height, kind, stream) \
    tgpuRuntimeMemcpy2DAsync((void *)(destination), (destination_pitch), \
                             (const void *)(source), (source_pitch), \
                             (width), (height), (kind), (stream))
#define tgpuMallocHost(pointer, size) \
    tgpuRuntimeMallocHost((void **)(pointer), (size))
#define tgpuFreeHost(pointer) \
    tgpuRuntimeFreeHost((void *)(pointer))
#define tgpuHostRegister(pointer, size, flags) \
    tgpuRuntimeHostRegister((void *)(pointer), (size), (flags))
#define tgpuHostUnregister(pointer) \
    tgpuRuntimeHostUnregister((void *)(pointer))
#define tgpuStreamCreate(stream) \
    tgpuRuntimeStreamCreate((stream))
#define tgpuStreamCreateWithFlags(stream, flags) \
    tgpuRuntimeStreamCreateWithFlags((stream), (flags))
#define tgpuStreamCreateWithPriority(stream, flags, priority) \
    tgpuRuntimeStreamCreateWithPriority((stream), (flags), (priority))
#define tgpuStreamDestroy(stream) \
    tgpuRuntimeStreamDestroy((stream))
#define tgpuStreamQuery(stream) \
    tgpuRuntimeStreamQuery((stream))
#define tgpuStreamSynchronize(stream) \
    tgpuRuntimeStreamSynchronize((stream))
#define tgpuStreamGetFlags(stream, flags) \
    tgpuRuntimeStreamGetFlags((stream), (flags))
#define tgpuStreamGetPriority(stream, priority) \
    tgpuRuntimeStreamGetPriority((stream), (priority))
#define tgpuStreamWaitEvent(stream, event, flags) \
    tgpuRuntimeStreamWaitEvent((stream), (event), (flags))
#define tgpuStreamBeginCapture(stream, mode) \
    tgpuRuntimeStreamBeginCapture((stream), (mode))
#define tgpuStreamEndCapture(stream, graph) \
    tgpuRuntimeStreamEndCapture((stream), (graph))
#define tgpuEventCreate(event) \
    tgpuRuntimeEventCreate((event))
#define tgpuEventCreateWithFlags(event, flags) \
    tgpuRuntimeEventCreateWithFlags((event), (flags))
#define tgpuEventDestroy(event) \
    tgpuRuntimeEventDestroy((event))
#define tgpuEventRecord(event, stream) \
    tgpuRuntimeEventRecord((event), (stream))
#define tgpuEventQuery(event) \
    tgpuRuntimeEventQuery((event))
#define tgpuEventSynchronize(event) \
    tgpuRuntimeEventSynchronize((event))
#define tgpuEventElapsedTime(milliseconds, start, stop) \
    tgpuRuntimeEventElapsedTime((milliseconds), (start), (stop))
#define tgpuGraphInstantiate(graph_exec, graph, error_node, log_buffer, \
                             buffer_size) \
    tgpuRuntimeGraphInstantiate((graph_exec), (graph))
#define tgpuGraphLaunch(graph_exec, stream) \
    tgpuRuntimeGraphLaunch((graph_exec), (stream))
#define tgpuGraphDestroy(graph) \
    tgpuRuntimeGraphDestroy((graph))
#define tgpuGraphExecDestroy(graph_exec) \
    tgpuRuntimeGraphExecDestroy((graph_exec))

#endif
