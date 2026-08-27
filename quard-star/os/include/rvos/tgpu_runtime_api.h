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
typedef TgpuDeviceProperties tgpuDeviceProp;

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

tgpuError_t tgpuRuntimeMalloc(void **device_pointer, size_t size);
tgpuError_t tgpuRuntimeFree(void *device_pointer);
tgpuError_t tgpuRuntimeMemcpy(void *destination, const void *source,
                              size_t size, tgpuMemcpyKind kind);
tgpuError_t tgpuRuntimeMemcpyAsync(void *destination, const void *source,
                                   size_t size, tgpuMemcpyKind kind,
                                   tgpuStream_t stream);

tgpuError_t tgpuRuntimeStreamCreate(tgpuStream_t *stream);
tgpuError_t tgpuRuntimeStreamDestroy(tgpuStream_t stream);
tgpuError_t tgpuRuntimeStreamQuery(tgpuStream_t stream);
tgpuError_t tgpuRuntimeStreamSynchronize(tgpuStream_t stream);

tgpuError_t tgpuRuntimeEventCreate(tgpuEvent_t *event);
tgpuError_t tgpuRuntimeEventDestroy(tgpuEvent_t event);
tgpuError_t tgpuRuntimeEventRecord(tgpuEvent_t event,
                                   tgpuStream_t stream);
tgpuError_t tgpuRuntimeEventQuery(tgpuEvent_t event);
tgpuError_t tgpuRuntimeEventSynchronize(tgpuEvent_t event);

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
#define tgpuFree(device_pointer) \
    tgpuRuntimeFree((void *)(device_pointer))
#define tgpuMemcpy(destination, source, size, kind) \
    tgpuRuntimeMemcpy((void *)(destination), (const void *)(source), \
                      (size), (kind))
#define tgpuMemcpyAsync(destination, source, size, kind, stream) \
    tgpuRuntimeMemcpyAsync((void *)(destination), \
                           (const void *)(source), (size), (kind), (stream))
#define tgpuStreamCreate(stream) \
    tgpuRuntimeStreamCreate((stream))
#define tgpuStreamDestroy(stream) \
    tgpuRuntimeStreamDestroy((stream))
#define tgpuStreamQuery(stream) \
    tgpuRuntimeStreamQuery((stream))
#define tgpuStreamSynchronize(stream) \
    tgpuRuntimeStreamSynchronize((stream))
#define tgpuEventCreate(event) \
    tgpuRuntimeEventCreate((event))
#define tgpuEventDestroy(event) \
    tgpuRuntimeEventDestroy((event))
#define tgpuEventRecord(event, stream) \
    tgpuRuntimeEventRecord((event), (stream))
#define tgpuEventQuery(event) \
    tgpuRuntimeEventQuery((event))
#define tgpuEventSynchronize(event) \
    tgpuRuntimeEventSynchronize((event))

#endif
