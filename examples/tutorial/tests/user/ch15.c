/* Historical user-level observation fixture, not an S15 implementation. */
#include "tutorial.h"
#include <rvos/gpu_runtime.h>

#define TUTORIAL_TRANSPORT_BYTES 65537U
static u8 transport_input[TUTORIAL_TRANSPORT_BYTES];
static u8 transport_output[TUTORIAL_TRANSPORT_BYTES];

static int wait_transport(TgpuTransport *transport, u64 expected)
{
    u64 completed = 0;
    for (u32 attempt = 0; attempt < 1000000U; attempt++) {
        int status = tgpuTransportCompletion(transport, &completed);
        if (status == TGPU_ERROR_NOT_READY)
            continue;
        return status == TGPU_SUCCESS && completed == expected &&
               transport->state == TGPU_TRANSPORT_COMPLETE &&
               transport->completed_bytes == expected &&
               transport->terminal_status == TGPU_SUCCESS ? 0 : -1;
    }
    return -1;
}

int tutorial_lesson_15(void)
{
    TgpuDeviceProperties properties;
    TgpuContext source = 0, target = 0;
    TgpuMemory source_memory = 0, target_memory = 0;
    u64 source_va = 0, target_va = 0;
    TgpuTransport transfer = { 0 };
    int result = -1;

    if (tgpuInit() != TGPU_SUCCESS ||
        tgpuGetDeviceProperties(&properties) != TGPU_SUCCESS ||
        properties.device_count != 6 ||
        tgpuContextCreateOnDevice(&source, 0) != TGPU_SUCCESS ||
        tgpuContextCreateOnDevice(&target, 5) != TGPU_SUCCESS ||
        tgpuMalloc(source, &source_memory, &source_va,
                   TUTORIAL_TRANSPORT_BYTES) != TGPU_SUCCESS ||
        tgpuMalloc(target, &target_memory, &target_va,
                   TUTORIAL_TRANSPORT_BYTES) != TGPU_SUCCESS)
        goto done;
    for (u32 index = 0; index < TUTORIAL_TRANSPORT_BYTES; index++) {
        transport_input[index] = (u8)(index * 13U + 7U);
        transport_output[index] = 0;
    }
    if (tgpuMemcpy(source, source_memory, 0, transport_input,
                   TUTORIAL_TRANSPORT_BYTES,
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuTransportConnect(&transfer, source, target) != TGPU_SUCCESS ||
        tgpuTransportRegisterWindow(&transfer, source_memory, source_va,
                                    target_memory, target_va, 4) != TGPU_SUCCESS ||
        tgpuTransportPost(&transfer, 1501, 0, 0) != TGPU_SUCCESS ||
        wait_transport(&transfer, 4) != 0 ||
        tgpuMemcpy(target, target_memory, 0, transport_output, 4,
                   TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS)
        goto done;
    for (u32 index = 0; index < 4; index++)
        if (transport_output[index] != transport_input[index])
            goto done;
    if (tgpuTransportRegisterWindow(&transfer, source_memory, source_va,
                                    target_memory, target_va,
                                    TUTORIAL_TRANSPORT_BYTES) != TGPU_SUCCESS ||
        tgpuTransportPost(&transfer, 1502, 0, 0) != TGPU_SUCCESS ||
        wait_transport(&transfer, TUTORIAL_TRANSPORT_BYTES) != 0 ||
        tgpuMemcpy(target, target_memory, 0, transport_output,
                   TUTORIAL_TRANSPORT_BYTES,
                   TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS)
        goto done;
    for (u32 index = 0; index < TUTORIAL_TRANSPORT_BYTES; index++)
        if (transport_output[index] != transport_input[index])
            goto done;
    result = 0;
done:
    if (transfer.state == TGPU_TRANSPORT_SOURCE_PENDING ||
        transfer.state == TGPU_TRANSPORT_TARGET_PENDING)
        if (tgpuTransportAbort(&transfer) != TGPU_SUCCESS)
            result = -1;
    if (target_memory && tgpuFree(target, target_memory) != TGPU_SUCCESS)
        result = -1;
    if (source_memory && tgpuFree(source, source_memory) != TGPU_SUCCESS)
        result = -1;
    if (target && tgpuContextDestroy(target) != TGPU_SUCCESS)
        result = -1;
    if (source && tgpuContextDestroy(source) != TGPU_SUCCESS)
        result = -1;
    return result;
}
