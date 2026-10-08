/* Historical user-level observation fixture, not an S03 implementation. */
#include "tutorial.h"
#include <rvos/gpu_runtime.h>
#include <rvos/gpu_kernels.h>

typedef struct { u32 a, b, c; } VecAddArgs;

int tutorial_lesson_03(void)
{
    TgpuContext context = 0;
    TgpuMemory a_mem = 0, b_mem = 0, c_mem = 0, args_mem = 0;
    u64 a_va = 0, b_va = 0, c_va = 0, args_va = 0;
    u32 a[32], b[32], c[32];
    VecAddArgs args;
    const u32 grid[3] = {1, 1, 1}, block[3] = {32, 1, 1};
    int result = -1;

    for (u32 i = 0; i < 32; i++) {
        a[i] = i * 3;
        b[i] = 100 - i;
        c[i] = 0;
    }
    if (tgpuInit() != TGPU_SUCCESS ||
        tgpuContextCreate(&context) != TGPU_SUCCESS ||
        tgpuMalloc(context, &a_mem, &a_va, sizeof(a)) != TGPU_SUCCESS ||
        tgpuMalloc(context, &b_mem, &b_va, sizeof(b)) != TGPU_SUCCESS ||
        tgpuMalloc(context, &c_mem, &c_va, sizeof(c)) != TGPU_SUCCESS ||
        tgpuMalloc(context, &args_mem, &args_va, sizeof(args)) != TGPU_SUCCESS)
        goto done;
    args = (VecAddArgs){(u32)a_va, (u32)b_va, (u32)c_va};
    if (tgpuMemcpy(context, a_mem, 0, a, sizeof(a),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, b_mem, 0, b, sizeof(b),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, c_mem, 0, c, sizeof(c),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, args_mem, 0, &args, sizeof(args),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuLaunchKernel(context, TGPU_STREAM_DEFAULT, GPU_KERNEL_VEC_ADD,
                         args_mem, 0, grid, block, 0) != TGPU_SUCCESS ||
        tgpuContextSynchronize(context) != TGPU_SUCCESS ||
        tgpuMemcpy(context, c_mem, 0, c, sizeof(c),
                   TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS)
        goto done;
    for (u32 i = 0; i < 32; i++) {
        if (c[i] != a[i] + b[i]) {
            printf("CH03 mismatch lane=%d got=%d expected=%d\n",
                   i, c[i], a[i] + b[i]);
            goto done;
        }
    }
    printf("CH03 CHECK 32 lanes first=%d last=%d\n", c[0], c[31]);
    result = 0;
done:
    if (args_mem && tgpuFree(context, args_mem) != TGPU_SUCCESS) result = -1;
    if (c_mem && tgpuFree(context, c_mem) != TGPU_SUCCESS) result = -1;
    if (b_mem && tgpuFree(context, b_mem) != TGPU_SUCCESS) result = -1;
    if (a_mem && tgpuFree(context, a_mem) != TGPU_SUCCESS) result = -1;
    if (context && tgpuContextDestroy(context) != TGPU_SUCCESS) result = -1;
    return result;
}
