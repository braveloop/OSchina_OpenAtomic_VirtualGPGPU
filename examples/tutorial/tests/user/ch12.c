/* Historical user-level observation fixture, not an S12 implementation. */
#include "tutorial.h"
#include <rvos/tgpu_runtime_api.h>

typedef struct { u32 a, b, c; } TutorialReplayArgs;

int tutorial_lesson_12(void)
{
    u32 *a = 0, *b = 0, *c = 0;
    void *device_args = 0;
    tgpuStream_t stream = 0;
    TutorialReplayArgs args;
    TgpuManagedRequest first = { 0 }, second = { 0 };
    int result = -1;

    if (tgpuSetDevice(0) != tgpuSuccess ||
        tgpuMallocManaged(&a, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMallocManaged(&b, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMallocManaged(&c, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMalloc(&device_args, sizeof(args)) != tgpuSuccess ||
        tgpuStreamCreate(&stream) != tgpuSuccess)
        goto done;
    for (u32 index = 0; index < 32; index++) {
        a[index] = index;
        b[index] = 32 - index;
        c[index] = 0;
    }
    args = (TutorialReplayArgs) {
        .a = (u32)(u64)a, .b = (u32)(u64)b, .c = (u32)(u64)c,
    };
    if (tgpuMemcpy(device_args, &args, sizeof(args),
                   tgpuMemcpyHostToDevice) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, device_args,
                             TGPU_GRID(1, 1, 1), TGPU_BLOCK(32, 1, 1),
                             0, stream) != tgpuSuccess ||
        tgpuStreamSynchronize(stream) != tgpuSuccess ||
        tgpuRuntimeManagedGetInfo(c, &first) != tgpuSuccess ||
        !first.gpu_faults || !first.resumes || first.poisoned_blocks)
        goto done;
    for (u32 index = 0; index < 32; index++)
        if (c[index] != 32)
            goto done;
    a[0] = 100;
    c[0] = 0;
    if (tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, device_args,
                             TGPU_GRID(1, 1, 1), TGPU_BLOCK(32, 1, 1),
                             0, stream) != tgpuSuccess ||
        tgpuStreamSynchronize(stream) != tgpuSuccess || c[0] != 132 ||
        tgpuRuntimeManagedGetInfo(c, &second) != tgpuSuccess ||
        second.gpu_faults < first.gpu_faults ||
        second.resumes < first.resumes || second.poisoned_blocks)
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
