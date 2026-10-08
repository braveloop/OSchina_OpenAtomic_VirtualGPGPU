/* Historical user-level observation fixture, not an S16 implementation. */
#include "tutorial.h"
#include <rvos/tgpu_runtime_api.h>

int tutorial_lesson_16(void)
{
    void *weights = 0, *sincos = 0;
    size_t weights_size = 0, sincos_size = 0;
    int devices = 0, result = -1;

    if (tgpuGetDeviceCount(&devices) != tgpuSuccess || devices != 6 ||
        tgpuSetDevice(0) != tgpuSuccess ||
        tgpuImportPreloaded(tgpuPreloadedWeights, &weights,
                            &weights_size) != tgpuSuccess ||
        tgpuImportPreloaded(tgpuPreloadedSincos, &sincos,
                            &sincos_size) != tgpuSuccess ||
        weights_size != 783136768ULL || sincos_size != 524288ULL)
        goto done;
    /* Imported objects are read-only. Full token/hidden/KV validation is the
     * separate final target running the project's original Qwen user task. */
    result = 0;
done:
    if (sincos && tgpuFree(sincos) != tgpuSuccess)
        result = -1;
    if (weights && tgpuFree(weights) != tgpuSuccess)
        result = -1;
    return result;
}
