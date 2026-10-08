/* Historical user-level observation fixture, not an S06 implementation. */
#include "tutorial.h"
#include <rvos/gpu_runtime.h>

int tutorial_lesson_06(void)
{
    TgpuContext owner = 0, stranger = 0;
    TgpuMemory memory = 0;
    u64 va = 0;
    u32 source[4] = {11, 22, 33, 44}, copy[4] = {0};
    int result = -1;

    if (tgpuInit() != TGPU_SUCCESS ||
        tgpuContextCreate(&owner) != TGPU_SUCCESS ||
        tgpuContextCreate(&stranger) != TGPU_SUCCESS ||
        tgpuMalloc(owner, &memory, &va, sizeof(source)) != TGPU_SUCCESS)
        goto done;
    if (tgpuMemcpy(owner, memory, 0, source, sizeof(source),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(owner, memory, 0, copy, sizeof(copy),
                   TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS)
        goto done;
    for (u32 i = 0; i < 4; i++) if (copy[i] != source[i]) goto done;
    if (tgpuMemcpy(owner, memory, sizeof(source) - sizeof(u32), source,
                   2 * sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE) !=
            TGPU_ERROR_INVALID ||
        tgpuMemcpy(stranger, memory, 0, source, sizeof(u32),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_ERROR_INVALID ||
        tgpuFree(stranger, memory) != TGPU_ERROR_INVALID)
        goto done;
    printf("CH06 CHECK copy=4 bounds=INVALID owner=INVALID va=%lx\n", va);
    result = 0;
done:
    if (memory && tgpuFree(owner, memory) != TGPU_SUCCESS) result = -1;
    if (stranger && tgpuContextDestroy(stranger) != TGPU_SUCCESS) result = -1;
    if (owner && tgpuContextDestroy(owner) != TGPU_SUCCESS) result = -1;
    return result;
}
