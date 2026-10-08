/* Historical user-level observation fixture, not an S10 implementation. */
#include "tutorial.h"
#include <rvos/tgpu_runtime_api.h>

int tutorial_lesson_10(void)
{
    tgpuMemPoolProps properties = { 0 };
    tgpuMemPool_t pool = 0;
    tgpuStream_t producer = 0, consumer = 0;
    tgpuEvent_t released = 0;
    void *first = 0, *second = 0;
    u32 input = 0x13572468U, output = 0;
    u64 reserved = 0, used = 0, threshold = ~(u64)0;
    int result = -1;

    properties.allocType = tgpuMemAllocationTypePinned;
    properties.handleTypes = tgpuMemHandleTypeNone;
    properties.location.type = tgpuMemLocationTypeDevice;
    properties.location.id = 0;
    if (tgpuSetDevice(0) != tgpuSuccess ||
        tgpuStreamCreate(&producer) != tgpuSuccess ||
        tgpuStreamCreate(&consumer) != tgpuSuccess ||
        tgpuEventCreate(&released) != tgpuSuccess ||
        tgpuMemPoolCreate(&pool, &properties) != tgpuSuccess ||
        tgpuMemPoolSetAttribute(pool, tgpuMemPoolAttrReleaseThreshold,
                                &threshold) != tgpuSuccess ||
        tgpuMallocFromPoolAsync(&first, 4096, pool, producer) != tgpuSuccess)
        goto done;
    if (tgpuMemcpyAsync(first, &input, sizeof(input),
                        tgpuMemcpyHostToDevice, producer) != tgpuSuccess ||
        tgpuFreeAsync(first, producer) != tgpuSuccess)
        goto done;
    first = 0;
    if (tgpuEventRecord(released, producer) != tgpuSuccess ||
        tgpuStreamWaitEvent(consumer, released, 0) != tgpuSuccess ||
        tgpuMallocFromPoolAsync(&second, 2048, pool, consumer) != tgpuSuccess ||
        tgpuMemcpyAsync(second, &input, sizeof(input),
                        tgpuMemcpyHostToDevice, consumer) != tgpuSuccess ||
        tgpuMemcpyAsync(&output, second, sizeof(output),
                        tgpuMemcpyDeviceToHost, consumer) != tgpuSuccess ||
        tgpuStreamSynchronize(consumer) != tgpuSuccess || output != input ||
        tgpuMemPoolGetAttribute(pool, tgpuMemPoolAttrReservedMemCurrent,
                                &reserved) != tgpuSuccess ||
        tgpuMemPoolGetAttribute(pool, tgpuMemPoolAttrUsedMemCurrent,
                                &used) != tgpuSuccess ||
        reserved < 65536 || used < 65536)
        goto done;
    if (tgpuFreeAsync(second, consumer) != tgpuSuccess)
        goto done;
    second = 0;
    threshold = 0;
    if (tgpuMemPoolSetAttribute(pool, tgpuMemPoolAttrReleaseThreshold,
                                &threshold) != tgpuSuccess ||
        tgpuStreamSynchronize(consumer) != tgpuSuccess ||
        tgpuMemPoolGetAttribute(pool, tgpuMemPoolAttrUsedMemCurrent,
                                &used) != tgpuSuccess || used != 0 ||
        tgpuMemPoolGetAttribute(pool, tgpuMemPoolAttrReservedMemCurrent,
                                &reserved) != tgpuSuccess || reserved != 0)
        goto done;
    result = 0;
done:
    if (producer && tgpuStreamSynchronize(producer) != tgpuSuccess)
        result = -1;
    if (consumer && tgpuStreamSynchronize(consumer) != tgpuSuccess)
        result = -1;
    if (first) {
        if (tgpuFreeAsync(first, producer) != tgpuSuccess)
            result = -1;
        else
            first = 0;
    }
    if (second) {
        if (tgpuFreeAsync(second, consumer) != tgpuSuccess)
            result = -1;
        else
            second = 0;
    }
    if (producer && tgpuStreamSynchronize(producer) != tgpuSuccess)
        result = -1;
    if (consumer && tgpuStreamSynchronize(consumer) != tgpuSuccess)
        result = -1;
    if (released && tgpuEventDestroy(released) != tgpuSuccess)
        result = -1;
    if (producer && tgpuStreamDestroy(producer) != tgpuSuccess)
        result = -1;
    if (consumer && tgpuStreamDestroy(consumer) != tgpuSuccess)
        result = -1;
    if (pool && tgpuMemPoolDestroy(pool) != tgpuSuccess)
        result = -1;
    return result;
}
