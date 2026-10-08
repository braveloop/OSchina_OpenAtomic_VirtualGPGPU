/* Historical user-level observation fixture, not an S14 implementation. */
#include "tutorial.h"
#include <rvos/tgpu_runtime_api.h>

typedef struct { u32 a, b, c; } TutorialGraphArgs;

int tutorial_lesson_14(void)
{
    u32 *a = 0, *b = 0, *output = 0;
    void *a_device = 0, *b_device = 0, *c_device = 0, *args_device = 0;
    TutorialGraphArgs args;
    tgpuStream_t stream = 0;
    tgpuGraph_t graph = 0;
    tgpuGraphExec_t executable = 0;
    int result = -1;

    if (tgpuSetDevice(0) != tgpuSuccess ||
        tgpuStreamCreate(&stream) != tgpuSuccess ||
        tgpuMallocHost(&a, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMallocHost(&b, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMallocHost(&output, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMalloc(&a_device, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMalloc(&b_device, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMalloc(&c_device, 32 * sizeof(u32)) != tgpuSuccess ||
        tgpuMalloc(&args_device, sizeof(args)) != tgpuSuccess)
        goto done;
    args = (TutorialGraphArgs) {
        .a = (u32)(u64)a_device, .b = (u32)(u64)b_device,
        .c = (u32)(u64)c_device,
    };
    if (tgpuMemcpy(args_device, &args, sizeof(args),
                   tgpuMemcpyHostToDevice) != tgpuSuccess)
        goto done;
    for (u32 index = 0; index < 32; index++) {
        a[index] = index;
        b[index] = 32 - index;
        output[index] = 0xdeadbeefU;
    }
    if (tgpuStreamBeginCapture(stream, tgpuStreamCaptureModeGlobal) !=
            tgpuSuccess ||
        tgpuMemcpyAsync(a_device, a, 32 * sizeof(u32),
                        tgpuMemcpyHostToDevice, stream) != tgpuSuccess ||
        tgpuMemcpyAsync(b_device, b, 32 * sizeof(u32),
                        tgpuMemcpyHostToDevice, stream) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, args_device,
                             TGPU_GRID(1, 1, 1), TGPU_BLOCK(32, 1, 1),
                             0, stream) != tgpuSuccess ||
        tgpuMemcpyAsync(output, c_device, 32 * sizeof(u32),
                        tgpuMemcpyDeviceToHost, stream) != tgpuSuccess ||
        tgpuStreamEndCapture(stream, &graph) != tgpuSuccess ||
        output[0] != 0xdeadbeefU ||
        tgpuGraphInstantiate(&executable, graph, 0, 0, 0) != tgpuSuccess ||
        tgpuGraphDestroy(graph) != tgpuSuccess)
        goto done;
    graph = 0;
    for (u32 round = 0; round < 2; round++) {
        for (u32 index = 0; index < 32; index++) {
            a[index] = round * 10 + index;
            b[index] = 32 - index;
            output[index] = 0xdeadbeefU;
        }
        if (tgpuGraphLaunch(executable, stream) != tgpuSuccess ||
            tgpuStreamSynchronize(stream) != tgpuSuccess)
            goto done;
        for (u32 index = 0; index < 32; index++)
            if (output[index] != 32 + round * 10)
                goto done;
    }
    {
        tgpuGraphExec_t destroyed = executable;
        if (tgpuGraphExecDestroy(destroyed) != tgpuSuccess)
            goto done;
        executable = 0;
        if (tgpuGraphLaunch(destroyed, stream) != tgpuErrorInvalidValue)
            goto done;
        (void)tgpuGetLastError();
    }
    result = 0;
done:
    if (stream && tgpuStreamSynchronize(stream) != tgpuSuccess)
        result = -1;
    if (executable && tgpuGraphExecDestroy(executable) != tgpuSuccess)
        result = -1;
    if (graph && tgpuGraphDestroy(graph) != tgpuSuccess)
        result = -1;
    if (stream && tgpuStreamDestroy(stream) != tgpuSuccess)
        result = -1;
    if (args_device && tgpuFree(args_device) != tgpuSuccess)
        result = -1;
    if (c_device && tgpuFree(c_device) != tgpuSuccess)
        result = -1;
    if (b_device && tgpuFree(b_device) != tgpuSuccess)
        result = -1;
    if (a_device && tgpuFree(a_device) != tgpuSuccess)
        result = -1;
    if (output && tgpuFreeHost(output) != tgpuSuccess)
        result = -1;
    if (b && tgpuFreeHost(b) != tgpuSuccess)
        result = -1;
    if (a && tgpuFreeHost(a) != tgpuSuccess)
        result = -1;
    return result;
}
