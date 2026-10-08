/* Historical user-level observation fixture, not an S08 implementation. */
#include "tutorial.h"
#include <rvos/gpu_runtime.h>

int tutorial_lesson_08(void)
{
    TgpuContext a = 0, b = 0, current = 0, popped = 0;
    TgpuContext primary = 0, reactivated = 0;
    TgpuPrimaryContextRequest state;
    TgpuContextInfoRequest info;
    u32 previous_epoch = 0;
    int result = -1, primary_retained = 0;

    if (tgpuInit() != TGPU_SUCCESS ||
        tgpuContextCreateOnDevice(&a, 0) != TGPU_SUCCESS ||
        tgpuContextCreateOnDevice(&b, 0) != TGPU_SUCCESS ||
        tgpuContextSetCurrent(a) != TGPU_SUCCESS ||
        tgpuContextPushCurrent(b) != TGPU_SUCCESS ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS || current != b ||
        tgpuContextPopCurrent(&popped) != TGPU_SUCCESS || popped != b ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS || current != a)
        goto done;
    if (tgpuDevicePrimaryContextRetain(&primary, 0) != TGPU_SUCCESS)
        goto done;
    primary_retained = 1;
    if (tgpuDevicePrimaryContextGetState(0, &state) != TGPU_SUCCESS ||
        state.context != primary || state.retain_count == 0 ||
        !state.active || !state.resource_epoch)
        goto done;
    previous_epoch = state.resource_epoch;
    if (tgpuDevicePrimaryContextRelease(0) != TGPU_SUCCESS)
        goto done;
    primary_retained = 0;
    if (tgpuContextGetInfo(primary, &info) != TGPU_SUCCESS ||
        info.resources_active || info.resource_epoch == previous_epoch ||
        tgpuDevicePrimaryContextRetain(&reactivated, 0) != TGPU_SUCCESS)
        goto done;
    primary_retained = 1;
    if (reactivated != primary ||
        tgpuContextSetCurrent(reactivated) != TGPU_SUCCESS ||
        tgpuContextGetInfo(primary, &info) != TGPU_SUCCESS ||
        !info.resources_active || info.resource_epoch == previous_epoch)
        goto done;
    printf("CH08 CHECK push-pop=%x primary=%x epoch=%d->%d\n",
           popped, primary, previous_epoch, info.resource_epoch);
    result = 0;
done:
    if (tgpuContextSetCurrent(0) != TGPU_SUCCESS) result = -1;
    if (primary_retained && tgpuDevicePrimaryContextRelease(0) != TGPU_SUCCESS)
        result = -1;
    if (a && tgpuContextDestroy(a) != TGPU_SUCCESS) result = -1;
    if (b && tgpuContextDestroy(b) != TGPU_SUCCESS) result = -1;
    return result;
}
