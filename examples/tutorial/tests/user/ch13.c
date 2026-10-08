/* Historical user-level observation fixture, not an S13 implementation. */
#include "tutorial.h"
#include <rvos/tgpu_runtime_api.h>

typedef struct { u32 a, b, c; } TutorialEventArgs;

int tutorial_lesson_13(void)
{
    u32 a[32], b[32], output[32];
    TutorialEventArgs args;
    void *a_device = 0, *b_device = 0, *c_device = 0, *args_device = 0;
    tgpuStream_t producer = 0, consumer = 0;
    tgpuEvent_t ready = 0;
    int query, result = -1;

    if (tgpuSetDevice(0) != tgpuSuccess ||
        tgpuStreamCreate(&producer) != tgpuSuccess ||
        tgpuStreamCreate(&consumer) != tgpuSuccess ||
        tgpuEventCreate(&ready) != tgpuSuccess ||
        tgpuMalloc(&a_device, sizeof(a)) != tgpuSuccess ||
        tgpuMalloc(&b_device, sizeof(b)) != tgpuSuccess ||
        tgpuMalloc(&c_device, sizeof(output)) != tgpuSuccess ||
        tgpuMalloc(&args_device, sizeof(args)) != tgpuSuccess)
        goto done;
    for (u32 index = 0; index < 32; index++) {
        a[index] = index;
        b[index] = 32 - index;
        output[index] = 0xdeadbeefU;
    }
    args = (TutorialEventArgs) {
        .a = (u32)(u64)a_device, .b = (u32)(u64)b_device,
        .c = (u32)(u64)c_device,
    };
    if (tgpuMemcpyAsync(a_device, a, sizeof(a), tgpuMemcpyHostToDevice,
                        producer) != tgpuSuccess ||
        tgpuMemcpyAsync(b_device, b, sizeof(b), tgpuMemcpyHostToDevice,
                        producer) != tgpuSuccess ||
        tgpuMemcpyAsync(args_device, &args, sizeof(args),
                        tgpuMemcpyHostToDevice, producer) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, args_device,
                             TGPU_GRID(1, 1, 1), TGPU_BLOCK(32, 1, 1),
                             0, producer) != tgpuSuccess ||
        tgpuEventRecord(ready, producer) != tgpuSuccess)
        goto done;
    query = tgpuEventQuery(ready);
    if ((query != tgpuSuccess && query != tgpuErrorNotReady) ||
        tgpuStreamWaitEvent(consumer, ready, 0) != tgpuSuccess ||
        tgpuMemcpyAsync(output, c_device, sizeof(output),
                        tgpuMemcpyDeviceToHost, consumer) != tgpuSuccess ||
        tgpuStreamSynchronize(consumer) != tgpuSuccess ||
        tgpuEventQuery(ready) != tgpuSuccess)
        goto done;
    for (u32 index = 0; index < 32; index++)
        if (output[index] != 32)
            goto done;
    result = 0;
done:
    if (producer && tgpuStreamSynchronize(producer) != tgpuSuccess)
        result = -1;
    if (consumer && tgpuStreamSynchronize(consumer) != tgpuSuccess)
        result = -1;
    if (ready && tgpuEventDestroy(ready) != tgpuSuccess)
        result = -1;
    if (producer && tgpuStreamDestroy(producer) != tgpuSuccess)
        result = -1;
    if (consumer && tgpuStreamDestroy(consumer) != tgpuSuccess)
        result = -1;
    if (args_device && tgpuFree(args_device) != tgpuSuccess)
        result = -1;
    if (c_device && tgpuFree(c_device) != tgpuSuccess)
        result = -1;
    if (b_device && tgpuFree(b_device) != tgpuSuccess)
        result = -1;
    if (a_device && tgpuFree(a_device) != tgpuSuccess)
        result = -1;
    return result;
}
