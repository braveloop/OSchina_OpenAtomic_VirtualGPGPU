/* Historical user-level observation fixture, not an S11 implementation. */
#include "tutorial.h"
#include <rvos/tgpu_runtime_api.h>

typedef struct { u32 a, b, c; } TutorialManagedArgs;

int tutorial_lesson_11(void)
{
    u32 *a = 0, *b = 0, *c = 0;
    void *device_args = 0;
    tgpuStream_t stream = 0;
    TutorialManagedArgs args;
    TgpuManagedRequest before = { 0 }, after = { 0 };
    int result = -1;

    if (tgpuSetDevice(0) != tgpuSuccess ||
        tgpuMallocManaged(&a, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMallocManaged(&b, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMallocManaged(&c, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMalloc(&device_args, sizeof(args)) != tgpuSuccess ||
        tgpuStreamCreate(&stream) != tgpuSuccess)
        goto done;
    for (u32 index = 0; index < 32; index++) {
        a[index] = index + 1;
        b[index] = 100 - index;
        c[index] = 0;
    }
    args = (TutorialManagedArgs) {
        .a = (u32)(u64)a, .b = (u32)(u64)b, .c = (u32)(u64)c,
    };
    if (tgpuMemcpy(device_args, &args, sizeof(args),
                   tgpuMemcpyHostToDevice) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, device_args,
                             TGPU_GRID(1, 1, 1), TGPU_BLOCK(32, 1, 1),
                             0, stream) != tgpuSuccess ||
        tgpuStreamSynchronize(stream) != tgpuSuccess ||
        tgpuRuntimeManagedGetInfo(c, &before) != tgpuSuccess ||
        !before.gpu_faults || !before.h2d_migrations ||
        before.poisoned_blocks)
        goto done;
    for (u32 index = 0; index < 32; index++)
        if (c[index] != 101)
            goto done;
    if (tgpuRuntimeManagedGetInfo(c, &after) != tgpuSuccess ||
        !after.cpu_faults || !after.d2h_migrations ||
        after.gpu_resident_blocks || after.poisoned_blocks)
        goto done;
    result = 0;
done:
    if (stream && tgpuStreamSynchronize(stream) != tgpuSuccess)
        result = -1;
    if (stream && tgpuStreamDestroy(stream) != tgpuSuccess)
        result = -1;
    if (device_args && tgpuFree(device_args) != tgpuSuccess)
        result = -1;
    if (c && tgpuFree(c) != tgpuSuccess)
        result = -1;
    if (b && tgpuFree(b) != tgpuSuccess)
        result = -1;
    if (a && tgpuFree(a) != tgpuSuccess)
        result = -1;
    return result;
}
