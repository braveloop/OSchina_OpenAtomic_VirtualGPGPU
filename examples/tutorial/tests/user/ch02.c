/* Historical user-level observation fixture, not an S02 implementation. */
#include "tutorial.h"
#include <rvos/gpu_runtime.h>
#include <rvos/gpu_kernels.h>

typedef struct { u32 even; u32 odd; } BranchArgs;

int tutorial_lesson_02(void)
{
    TgpuDeviceProperties properties;
    TgpuContext context = 0;
    TgpuMemory even_mem = 0, odd_mem = 0, args_mem = 0;
    u64 even_va = 0, odd_va = 0, args_va = 0;
    u32 even[32] = {0}, odd[32] = {0};
    BranchArgs args;
    const u32 grid[3] = {1, 1, 1}, block[3] = {32, 1, 1};
    int result = -1;

    if (tgpuInit() != TGPU_SUCCESS ||
        tgpuGetDeviceProperties(&properties) != TGPU_SUCCESS ||
        properties.device_count == 0 || properties.ring_entries == 0 ||
        tgpuContextCreate(&context) != TGPU_SUCCESS ||
        tgpuMalloc(context, &even_mem, &even_va, sizeof(even)) != TGPU_SUCCESS ||
        tgpuMalloc(context, &odd_mem, &odd_va, sizeof(odd)) != TGPU_SUCCESS ||
        tgpuMalloc(context, &args_mem, &args_va, sizeof(args)) != TGPU_SUCCESS)
        goto done;
    args.even = (u32)even_va;
    args.odd = (u32)odd_va;
    if (tgpuMemcpy(context, even_mem, 0, even, sizeof(even),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, odd_mem, 0, odd, sizeof(odd),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, args_mem, 0, &args, sizeof(args),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuLaunchKernel(context, TGPU_STREAM_DEFAULT, GPU_KERNEL_DIVERGENCE,
                         args_mem, 0, grid, block, 0) != TGPU_SUCCESS ||
        tgpuContextSynchronize(context) != TGPU_SUCCESS ||
        tgpuMemcpy(context, even_mem, 0, even, sizeof(even),
                   TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS ||
        tgpuMemcpy(context, odd_mem, 0, odd, sizeof(odd),
                   TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS ||
        even[0] != 0xAAAA || odd[1] != 0xBBBB)
        goto done;
    printf("CH02 CHECK device=%d ring=%d PCI=%x even=%x odd=%x\n",
           properties.device, properties.ring_entries, properties.pci_bdf,
           even[0], odd[1]);
    result = 0;
done:
    if (args_mem && tgpuFree(context, args_mem) != TGPU_SUCCESS) result = -1;
    if (odd_mem && tgpuFree(context, odd_mem) != TGPU_SUCCESS) result = -1;
    if (even_mem && tgpuFree(context, even_mem) != TGPU_SUCCESS) result = -1;
    if (context && tgpuContextDestroy(context) != TGPU_SUCCESS) result = -1;
    return result;
}
