/* Historical user-level observation fixture, not an S04 implementation. */
#include "tutorial.h"
#include <rvos/gpu_runtime.h>
#include <rvos/gpu_kernels.h>

typedef struct { u32 first, second; } PairArgs;

int tutorial_lesson_04(void)
{
    TgpuContext context = 0;
    TgpuMemory even_mem = 0, odd_mem = 0, in_mem = 0, out_mem = 0, args_mem = 0;
    u64 even_va = 0, odd_va = 0, in_va = 0, out_va = 0, args_va = 0;
    u32 even[32] = {0}, odd[32] = {0};
    static u32 input[32] = {
        0x00000000U, 0x3f800000U, 0x40000000U, 0x40400000U,
        0x40800000U, 0x40a00000U, 0x40c00000U, 0x40e00000U,
        0x41000000U, 0x41100000U, 0x41200000U, 0x41300000U,
        0x41400000U, 0x41500000U, 0x41600000U, 0x41700000U,
        0x41800000U, 0x41880000U, 0x41900000U, 0x41980000U,
        0x41a00000U, 0x41a80000U, 0x41b00000U, 0x41b80000U,
        0x41c00000U, 0x41c80000U, 0x41d00000U, 0x41d80000U,
        0x41e00000U, 0x41e80000U, 0x41f00000U, 0x41f80000U,
    };
    u32 output[32] = {0};
    PairArgs args;
    const u32 grid[3] = {1, 1, 1}, block[3] = {32, 1, 1};
    int result = -1;

    if (tgpuInit() != TGPU_SUCCESS ||
        tgpuContextCreate(&context) != TGPU_SUCCESS ||
        tgpuMalloc(context, &even_mem, &even_va, sizeof(even)) != TGPU_SUCCESS ||
        tgpuMalloc(context, &odd_mem, &odd_va, sizeof(odd)) != TGPU_SUCCESS ||
        tgpuMalloc(context, &in_mem, &in_va, sizeof(input)) != TGPU_SUCCESS ||
        tgpuMalloc(context, &out_mem, &out_va, sizeof(output)) != TGPU_SUCCESS ||
        tgpuMalloc(context, &args_mem, &args_va, sizeof(args)) != TGPU_SUCCESS)
        goto done;
    args = (PairArgs){(u32)even_va, (u32)odd_va};
    if (tgpuMemcpy(context, even_mem, 0, even, sizeof(even), TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, odd_mem, 0, odd, sizeof(odd), TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, args_mem, 0, &args, sizeof(args), TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuLaunchKernel(context, 0, GPU_KERNEL_DIVERGENCE, args_mem, 0, grid, block, 0) != TGPU_SUCCESS ||
        tgpuContextSynchronize(context) != TGPU_SUCCESS ||
        tgpuMemcpy(context, even_mem, 0, even, sizeof(even), TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS ||
        tgpuMemcpy(context, odd_mem, 0, odd, sizeof(odd), TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS)
        goto done;
    for (u32 i = 0; i < 32; i++) {
        if (even[i] != ((i & 1) ? 0 : 0xAAAA) ||
            odd[i] != ((i & 1) ? 0xBBBB : 0)) goto done;
    }
    args = (PairArgs){(u32)in_va, (u32)out_va};
    if (tgpuMemcpy(context, in_mem, 0, input, sizeof(input), TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, out_mem, 0, output, sizeof(output), TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, args_mem, 0, &args, sizeof(args), TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuLaunchKernel(context, 0, GPU_KERNEL_SHUFFLE, args_mem, 0, grid, block, 0) != TGPU_SUCCESS ||
        tgpuContextSynchronize(context) != TGPU_SUCCESS ||
        tgpuMemcpy(context, out_mem, 0, output, sizeof(output), TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS)
        goto done;
    for (u32 i = 0; i < 32; i++)
        if (output[i] != 0x43f80000U) goto done; /* IEEE-754 496.0f */
    printf("CH04 CHECK divergence=32 shuffle=496\n");
    result = 0;
done:
    if (args_mem && tgpuFree(context, args_mem) != TGPU_SUCCESS) result = -1;
    if (out_mem && tgpuFree(context, out_mem) != TGPU_SUCCESS) result = -1;
    if (in_mem && tgpuFree(context, in_mem) != TGPU_SUCCESS) result = -1;
    if (odd_mem && tgpuFree(context, odd_mem) != TGPU_SUCCESS) result = -1;
    if (even_mem && tgpuFree(context, even_mem) != TGPU_SUCCESS) result = -1;
    if (context && tgpuContextDestroy(context) != TGPU_SUCCESS) result = -1;
    return result;
}
