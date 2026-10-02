#ifndef RVOS_GPU_RUNTIME_H
#define RVOS_GPU_RUNTIME_H

#include <rvos/gpgpu_uapi.h>

int tgpuInit(void);
int tgpuGetDeviceProperties(TgpuDeviceProperties *properties);
int tgpuGetDevicePropertiesRaw(TgpuDeviceProperties *properties, int device);
int tgpuContextCreate(TgpuContext *context);
int tgpuContextCreateOnDevice(TgpuContext *context, int device);
int tgpuContextDestroy(TgpuContext context);
int tgpuContextGetCurrent(TgpuContext *context);
int tgpuContextSetCurrent(TgpuContext context);
int tgpuContextPushCurrent(TgpuContext context);
int tgpuContextPopCurrent(TgpuContext *context);
int tgpuContextGetDevice(TgpuContext context, int *device);
int tgpuContextGetInfo(TgpuContext context, TgpuContextInfoRequest *info);
int tgpuDevicePrimaryContextRetain(TgpuContext *context, int device);
int tgpuDevicePrimaryContextRelease(int device);
int tgpuDevicePrimaryContextReset(int device);
int tgpuDevicePrimaryContextGetState(int device,
                                     TgpuPrimaryContextRequest *state);
int tgpuContextSynchronize(TgpuContext context);
int tgpuMalloc(TgpuContext context, TgpuMemory *memory,
               u64 *device_ptr, size_t size);
int tgpuFree(TgpuContext context, TgpuMemory memory);
int tgpuMemoryAllocAsync(TgpuContext context, TgpuMemory *memory,
                         u64 *device_ptr, size_t size, TgpuStream stream,
                         TgpuMemPool pool);
int tgpuMemoryFreeAsync(TgpuContext context, TgpuMemory memory,
                        u64 device_ptr, TgpuStream stream);
int tgpuMemPoolCreateRaw(TgpuContext context, TgpuMemPool *pool,
                         u32 allocation_type, u32 handle_types,
                         u32 location_type, int location_id);
int tgpuMemPoolDestroyRaw(TgpuContext context, TgpuMemPool pool);
int tgpuMemPoolSetAttributeRaw(TgpuContext context, TgpuMemPool pool,
                               TgpuMemPoolAttribute attribute, u64 value);
int tgpuMemPoolGetAttributeRaw(TgpuContext context, TgpuMemPool pool,
                               TgpuMemPoolAttribute attribute, u64 *value);
int tgpuDeviceSetMemPoolRaw(TgpuContext context, int device,
                            TgpuMemPool pool);
int tgpuDeviceGetMemPoolRaw(TgpuContext context, int device,
                            TgpuMemPool *pool);
int tgpuDeviceGetDefaultMemPoolRaw(TgpuContext context, int device,
                                   TgpuMemPool *pool);
int tgpuManagedAlloc(TgpuContext context, TgpuMemory *memory,
                     u64 *pointer, size_t size);
int tgpuManagedQuery(TgpuContext context, TgpuMemory memory,
                     TgpuManagedRequest *query);
int tgpuMemcpy(TgpuContext context, TgpuMemory memory,
               size_t memory_offset, void *host, size_t size,
               TgpuMemcpyKind kind);
int tgpuMemcpyAsync(TgpuContext context, TgpuMemory memory,
                    size_t memory_offset, void *host, size_t size,
                    TgpuMemcpyKind kind, TgpuStream stream);
int tgpuMemcpyD2DAsync(TgpuContext context, TgpuMemory target_memory,
                       u64 target_va, TgpuMemory source_memory,
                       u64 source_va, size_t size, TgpuStream stream);

/* Host-staged cross-device transport.  A consumer may use target_va only
 * after Completion succeeds; Post injects no cross-device Stream wait.
 * COMPLETE may Post again with the same window metadata, not a permanent
 * pin: each Post revalidates endpoints, mapping, permissions and host refs.
 * This is not Peer or RDMA. */
typedef enum {
    TGPU_TRANSPORT_DISCONNECTED = 0,
    TGPU_TRANSPORT_CONNECTED,
    TGPU_TRANSPORT_WINDOW_READY,
    TGPU_TRANSPORT_SOURCE_PENDING,
    TGPU_TRANSPORT_TARGET_PENDING,
    TGPU_TRANSPORT_COMPLETE,
    TGPU_TRANSPORT_ABORTED,
} TgpuTransportState;

typedef struct {
    TgpuTransportState state;
    u32 slot;
    TgpuContext source_context;
    TgpuContext target_context;
    u32 source_device;
    u32 target_device;
    u32 source_reset_generation;
    u32 target_reset_generation;
    u32 source_resource_epoch;
    u32 target_resource_epoch;
    TgpuMemory source_memory;
    TgpuMemory target_memory;
    TgpuStream source_stream;
    TgpuStream target_stream;
    TgpuHostMemory source_host;
    TgpuHostMemory target_host;
    void *staging;
    u64 source_va;
    u64 target_va;
    u64 source_offset;
    u64 target_offset;
    u64 size;
    u64 completed_bytes;
    u64 request_id;
    u32 chunk_bytes;
    int terminal_status;
} TgpuTransport;

int tgpuTransportCapability(TgpuContext source, TgpuContext target,
                            u32 *capabilities);
int tgpuTransportConnect(TgpuTransport *transport,
                         TgpuContext source, TgpuContext target);
int tgpuTransportRegisterWindow(TgpuTransport *transport,
                                TgpuMemory source_memory, u64 source_va,
                                TgpuMemory target_memory, u64 target_va,
                                size_t size);
int tgpuTransportPost(TgpuTransport *transport, u64 request_id,
                      TgpuStream source_stream, TgpuStream target_stream);
int tgpuTransportProgress(TgpuTransport *transport);
int tgpuTransportCompletion(TgpuTransport *transport, u64 *completed_bytes);
int tgpuTransportAbort(TgpuTransport *transport);
int tgpuMemcpy2DAsync(TgpuContext context, TgpuMemory memory,
                      size_t memory_offset, size_t memory_pitch,
                      void *host, size_t host_pitch, size_t width,
                      size_t height, TgpuMemcpyKind kind,
                      TgpuStream stream);
int tgpuHostAlloc(TgpuContext context, TgpuHostMemory *host_memory,
                  void **pointer, size_t size, u32 flags);
int tgpuHostFree(TgpuContext context, TgpuHostMemory host_memory,
                 void *pointer);
int tgpuHostRegister(TgpuContext context, TgpuHostMemory *host_memory,
                     void *pointer, size_t size, u32 flags);
int tgpuHostUnregister(TgpuContext context, TgpuHostMemory host_memory,
                       void *pointer);
int tgpuStreamCreate(TgpuContext context, TgpuStream *stream);
int tgpuStreamCreateWithFlags(TgpuContext context, TgpuStream *stream,
                              u32 flags);
int tgpuStreamCreateWithPriority(TgpuContext context, TgpuStream *stream,
                                 u32 flags, int priority);
int tgpuStreamDestroy(TgpuContext context, TgpuStream stream);
int tgpuStreamQuery(TgpuContext context, TgpuStream stream);
int tgpuStreamSynchronize(TgpuContext context, TgpuStream stream);
int tgpuStreamGetFlags(TgpuContext context, TgpuStream stream, u32 *flags);
int tgpuStreamGetPriority(TgpuContext context, TgpuStream stream,
                          int *priority);
int tgpuStreamGetPriorityRange(TgpuContext context, int *least_priority,
                               int *greatest_priority);
int tgpuStreamWaitEvent(TgpuContext context, TgpuStream stream,
                        TgpuEvent event, u32 flags);
int tgpuLaunchKernel(TgpuContext context, TgpuStream stream,
                     u32 kernel_id, TgpuMemory args_memory,
                     size_t args_offset, const u32 grid[3],
                     const u32 block[3], u32 shared_memory);
int tgpuEventCreate(TgpuContext context, TgpuEvent *event);
int tgpuEventCreateWithFlags(TgpuContext context, TgpuEvent *event,
                             u32 flags);
int tgpuEventDestroy(TgpuContext context, TgpuEvent event);
int tgpuEventRecord(TgpuContext context, TgpuEvent event,
                    TgpuStream stream);
int tgpuEventQuery(TgpuContext context, TgpuEvent event);
int tgpuEventSynchronize(TgpuContext context, TgpuEvent event);
int tgpuEventElapsedTimeNs(TgpuContext context, u64 *elapsed_ns,
                           TgpuEvent start, TgpuEvent stop);
int tgpuGraphInstantiateNodes(TgpuContext context,
                              const TgpuGraphNode *nodes, u32 node_count,
                              TgpuGraphExecutable *graph_exec);
int tgpuGraphLaunchExecutable(TgpuContext context, TgpuStream stream,
                              TgpuGraphExecutable graph_exec);
int tgpuGraphDestroyExecutable(TgpuContext context,
                               TgpuGraphExecutable graph_exec);
int tgpuPreloadImport(TgpuContext context, TgpuPreloadKind kind,
                      TgpuMemory *memory, u64 *device_ptr, u64 *size);
int tgpuVaReserve(TgpuContext context, TgpuVaReservation *reservation,
                  u64 *address, size_t size, size_t alignment, u32 flags);
int tgpuVaFree(TgpuContext context, TgpuVaReservation reservation);
int tgpuMemCreate(TgpuContext context, TgpuMemory *memory, size_t size);
int tgpuMemDestroy(TgpuContext context, TgpuMemory memory);
int tgpuVmBind(TgpuContext context, const TgpuVmBindOp *operations,
               u32 operation_count, u32 flags, TgpuVmFence input_fence,
               TgpuVmFence *output_fence);
int tgpuVmBindQuery(TgpuContext context, TgpuVmFence fence);
int tgpuVmBindWait(TgpuContext context, TgpuVmFence fence);
int tgpuVmGetStats(TgpuContext context, TgpuVmStats *stats);

#endif
