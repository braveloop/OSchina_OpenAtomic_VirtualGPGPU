#ifndef TOS_GPU_KERNELS_H
#define TOS_GPU_KERNELS_H

#include <timeros/types.h>

typedef enum {
    GPU_KERNEL_ARGMAX,
    GPU_KERNEL_BROADCAST_ADD,
    GPU_KERNEL_DIVERGENCE,
    GPU_KERNEL_EMBEDDING_LOOKUP,
    GPU_KERNEL_FMADD,
    GPU_KERNEL_GEMM,
    GPU_KERNEL_PV,
    GPU_KERNEL_PV_DECODE,
    GPU_KERNEL_QKT_DECODE,
    GPU_KERNEL_QKT_SCALE,
    GPU_KERNEL_RMSNORM,
    GPU_KERNEL_ROPE,
    GPU_KERNEL_SHUFFLE,
    GPU_KERNEL_SILU,
    GPU_KERNEL_SOFTMAX,
    GPU_KERNEL_SOFTMAX16,
    GPU_KERNEL_SOFTMAX_DECODE,
    GPU_KERNEL_VEC_ADD,
    GPU_KERNEL_VEXP,
    GPU_KERNEL_VMUL,
    GPU_KERNEL_MEMCPY_DEV,
    GPU_KERNEL_COUNT
} GpuKernelId;

typedef struct {
    const char *name;
    const u8 *start;
    const u8 *end;
} GpuKernelBlob;

const GpuKernelBlob *gpu_kernel_blob(GpuKernelId id);
void gpu_kernel_table_selftest(void);

#endif
