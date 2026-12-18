/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef TGPU_LINUX_H
#define TGPU_LINUX_H
#include <linux/types.h>
#include <linux/ioctl.h>

/* Handles belong to one open file. The driver never accepts DMA addresses. */
#define TGPU_LINUX_ABI 1
#define TGPU_OP_INFO 0
#define TGPU_OP_ALLOC 1
#define TGPU_OP_FREE 2
#define TGPU_OP_H2D 3
#define TGPU_OP_D2H 4
#define TGPU_OP_LAUNCH 5
#define TGPU_OP_PROTECT 6
#define TGPU_OP_D2D 7
#define TGPU_OP_MANAGED 8
#define TGPU_OP_BIND 9
/* Map the two optional read-only model blobs. Returns weight VA/bytes in
 * gpu_va/size, rotary table VA/bytes in offset/other. */
#define TGPU_OP_MODEL 10
/* One argument BO, one stream point, up to four ordered device IBs.
 * ptr points at size entries. No raw descriptors or DMA addresses. */
#define TGPU_OP_FAST_BATCH 11
/* Read-only, privileged card counters. Returns Host Fast dispatches in
 * size, doorbells in offset and device execution ns in ticket. */
#define TGPU_OP_PERF 12
#define TGPU_BATCH_MAX 256
struct tgpu_fast_op {
    __u32 kernel_id, selector, blocks, arg_offset;
};
#define TGPU_READ 2
#define TGPU_WRITE 4
enum tgpu_kernel_id {
    GPU_KERNEL_ARGMAX, GPU_KERNEL_BROADCAST_ADD, GPU_KERNEL_DIVERGENCE,
    GPU_KERNEL_EMBEDDING_LOOKUP, GPU_KERNEL_FMADD, GPU_KERNEL_GEMM,
    GPU_KERNEL_PV, GPU_KERNEL_PV_DECODE, GPU_KERNEL_QKT_DECODE,
    GPU_KERNEL_QKT_SCALE, GPU_KERNEL_RMSNORM, GPU_KERNEL_ROPE,
    GPU_KERNEL_SHUFFLE, GPU_KERNEL_SILU, GPU_KERNEL_SOFTMAX,
    GPU_KERNEL_SOFTMAX16, GPU_KERNEL_SOFTMAX_DECODE, GPU_KERNEL_VEC_ADD,
    GPU_KERNEL_VEXP, GPU_KERNEL_VMUL, GPU_KERNEL_MEMCPY_DEV, GPU_KERNEL_COUNT
};
#define TGPU_BIND_MAX 64

struct tgpu_binding {
    __u32 handle, permissions; /* zero revokes the binding */
};

struct tgpu_request {
    __u32 abi, op;
    __u32 handle, other;
    __aligned_u64 gpu_va, ptr, offset, size;
    __u32 grid[3], block[3];
    __u32 shared_bytes, kernel_id;
    __aligned_u64 ticket, seqno;
    __u32 stream, generation, context, flags;
};
#define DRM_IOCTL_TGPU_EXEC _IOWR('d', 0x40, struct tgpu_request)
#endif
