#ifndef RVOS_GPU_RUNTIME_H
#define RVOS_GPU_RUNTIME_H

#include <rvos/gpgpu_uapi.h>

int tgpuInit(void);
int tgpuGetDeviceProperties(TgpuDeviceProperties *properties);
int tgpuContextCreate(TgpuContext *context);
int tgpuContextDestroy(TgpuContext context);
int tgpuContextSynchronize(TgpuContext context);
int tgpuMalloc(TgpuContext context, TgpuMemory *memory,
               u64 *device_ptr, size_t size);
int tgpuFree(TgpuContext context, TgpuMemory memory);
int tgpuMemcpy(TgpuContext context, TgpuMemory memory,
               size_t memory_offset, void *host, size_t size,
               TgpuMemcpyKind kind);
int tgpuMemcpyAsync(TgpuContext context, TgpuMemory memory,
                    size_t memory_offset, void *host, size_t size,
                    TgpuMemcpyKind kind, TgpuStream stream);
int tgpuStreamCreate(TgpuContext context, TgpuStream *stream);
int tgpuStreamDestroy(TgpuContext context, TgpuStream stream);
int tgpuStreamQuery(TgpuContext context, TgpuStream stream);
int tgpuStreamSynchronize(TgpuContext context, TgpuStream stream);
int tgpuLaunchKernel(TgpuContext context, TgpuStream stream,
                     u32 kernel_id, TgpuMemory args_memory,
                     size_t args_offset, const u32 grid[3],
                     const u32 block[3], u32 shared_memory);
int tgpuEventCreate(TgpuContext context, TgpuEvent *event);
int tgpuEventDestroy(TgpuContext context, TgpuEvent event);
int tgpuEventRecord(TgpuContext context, TgpuEvent event,
                    TgpuStream stream);
int tgpuEventQuery(TgpuContext context, TgpuEvent event);
int tgpuEventSynchronize(TgpuContext context, TgpuEvent event);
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
