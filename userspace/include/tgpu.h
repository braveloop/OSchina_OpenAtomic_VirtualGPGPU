/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LIBTGPU_H
#define LIBTGPU_H
#include <stdint.h>
#include <stddef.h>
#include "abi/tgpu_uapi.h"

typedef struct tgpu_context *TgpuContext;
typedef struct tgpu_stream *TgpuStream;
typedef struct tgpu_event *TgpuEvent;
typedef uint32_t TgpuMemory;
typedef enum {
    TGPU_MEMCPY_HOST_TO_DEVICE = 1, TGPU_MEMCPY_DEVICE_TO_HOST = 2
} TgpuMemcpyKind;

int tgpuInit(void);
int tgpuContextCreate(TgpuContext *);
int tgpuContextCreateOnDevice(TgpuContext *, int device);
int tgpuContextDestroy(TgpuContext);
int tgpuContextSynchronize(TgpuContext);
int tgpuContextSetCurrent(TgpuContext);
int tgpuContextGetCurrent(TgpuContext *);
int tgpuDeviceSynchronize(void);

/* Optional, read-only, lifetime bound to this context. */
struct tgpu_model {
    uint64_t weights, weights_bytes, sincos, sincos_bytes;
};
int tgpuMapModel(TgpuContext, struct tgpu_model *);
int tgpuMalloc(TgpuContext, TgpuMemory *, uint64_t *, size_t);
int tgpuManagedAlloc(TgpuContext, TgpuMemory *, uint64_t *, size_t);
int tgpuFree(TgpuContext, TgpuMemory);
int tgpuVmBind(TgpuContext, const struct tgpu_binding *, size_t);
int tgpuMemcpy(TgpuContext, TgpuMemory, size_t, void *, size_t, TgpuMemcpyKind);
int tgpuMemcpyAsync(TgpuContext, TgpuMemory, size_t, void *, size_t, TgpuMemcpyKind, TgpuStream);
int tgpuCopyDeviceAsync(TgpuContext, TgpuMemory dst, size_t dst_offset,
                        TgpuMemory src, size_t src_offset, size_t, TgpuStream);
struct tgpu_perf {
    uint64_t fast, doorbells, exec_ns;
};
int tgpuGetPerf(TgpuContext, struct tgpu_perf *);
/* Copies the op list on submission. Hold the BO and its arguments until
 * the returned stream point completes. Each op uses blocks x 32 threads. */
int tgpuLaunchFastBatchAsync(TgpuContext, TgpuStream, TgpuMemory,
                             const struct tgpu_fast_op *, size_t);
int tgpuLaunchKernel(TgpuContext, TgpuStream, uint32_t, TgpuMemory, size_t,
                     const uint32_t grid[3], const uint32_t block[3], uint32_t);
int tgpuStreamCreate(TgpuContext, TgpuStream *);
int tgpuStreamDestroy(TgpuContext, TgpuStream);
int tgpuStreamQuery(TgpuContext, TgpuStream);
int tgpuStreamSynchronize(TgpuContext, TgpuStream);
int tgpuStreamWaitEvent(TgpuContext, TgpuStream, TgpuEvent, uint32_t);
int tgpuEventCreate(TgpuContext, TgpuEvent *);
int tgpuEventDestroy(TgpuContext, TgpuEvent);
int tgpuEventRecord(TgpuContext, TgpuEvent, TgpuStream);
int tgpuEventQuery(TgpuContext, TgpuEvent);
int tgpuEventSynchronize(TgpuContext, TgpuEvent);
#endif
