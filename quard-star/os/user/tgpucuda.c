#include <rvos/tgpu_runtime_api.h>
#include <rvos/gpu_kernels.h>
#include <rvos/syscall.h>
#include <rvos/stdio.h>
#include <rvos/string.h>

#define CUDA_FACADE_ELEMENTS 32U
#define CUDA_FACADE_2D_WIDTH 13U
#define CUDA_FACADE_2D_HEIGHT 4U
#define CUDA_FACADE_HOST_PITCH 19U
#define CUDA_FACADE_DEVICE_PITCH 23U

typedef struct {
    u32 a;
    u32 b;
    u32 c;
} TgpuFacadeVecAddArgs;

static int run_cuda_facade_test(void)
{
    tgpuDeviceProp properties;
    tgpuStream_t stream0;
    tgpuStream_t stream1;
    tgpuEvent_t dependency;
    tgpuEvent_t timing_start;
    tgpuEvent_t timing_stop;
    tgpuEvent_t untimed;
    TgpuContext context;
    TgpuVaReservation reservation;
    TgpuMemory vm_memory;
    TgpuVmBindOp operation;
    TgpuVmFence map_fence;
    TgpuVmFence unmap_fence;
    TgpuDeviceSynchronizeRequest sync_info;
    TgpuFacadeVecAddArgs args0;
    TgpuFacadeVecAddArgs args1;
    void *a_device;
    void *b_device;
    void *c0_device;
    void *c1_device;
    void *args0_device;
    void *args1_device;
    void *image_device;
    u8 *pinned_source;
    u8 registered_destination[
        CUDA_FACADE_HOST_PITCH * CUDA_FACADE_2D_HEIGHT];
    u8 pageable_source[
        CUDA_FACADE_HOST_PITCH * CUDA_FACADE_2D_HEIGHT];
    u8 pageable_destination[
        CUDA_FACADE_HOST_PITCH * CUDA_FACADE_2D_HEIGHT];
    u32 a[CUDA_FACADE_ELEMENTS];
    u32 b[CUDA_FACADE_ELEMENTS];
    u32 c0[CUDA_FACADE_ELEMENTS];
    u32 c1[CUDA_FACADE_ELEMENTS];
    u64 vm_address = 0;
    const size_t bytes = sizeof(a);
    const size_t page = 64U * 1024U;
    int device_count;
    int device;
    int async_query;
    u32 stream_flags;
    int stream_priority;
    int least_priority;
    int greatest_priority;
    float elapsed_ms = 0;
    u32 elapsed_bits = 0;
    bool pinned_freed_early = false;
    bool registered_unregistered_early = false;

    if (tgpuGetDeviceCount(&device_count) != tgpuSuccess ||
        device_count != 1) {
        return -101;
    }
    if (tgpuSetDevice(0) != tgpuSuccess) {
        return -102;
    }
    if (tgpuGetDevice(&device) != tgpuSuccess || device != 0) {
        return -103;
    }
    if (tgpuGetDeviceProperties(&properties, 0) != tgpuSuccess ||
        !(properties.capabilities & TGPU_CAP_DEVICE_SYNC) ||
        !(properties.capabilities & TGPU_CAP_ASYNC_MEMCPY) ||
        !(properties.capabilities & TGPU_CAP_STREAM_CONFIG) ||
        !(properties.capabilities & TGPU_CAP_STREAM_WAIT_EVENT) ||
        !(properties.capabilities & TGPU_CAP_STREAM_DEFERRED_DESTROY) ||
        !(properties.capabilities & TGPU_CAP_MEMCPY_2D_ASYNC) ||
        !(properties.capabilities & TGPU_CAP_HOST_PINNED) ||
        !(properties.capabilities & TGPU_CAP_EVENT_MARKER) ||
        !(properties.capabilities & TGPU_CAP_EVENT_TIMING)) {
        return -104;
    }
    if (tgpuGetCurrentContext(&context) != tgpuSuccess) {
        return -105;
    }
    if (tgpuStreamCreate(&stream0) != tgpuSuccess) {
        return -106;
    }
    if (tgpuStreamCreateWithPriority(&stream1, tgpuStreamNonBlocking,
                                     -100) != tgpuSuccess) {
        return -107;
    }
    if (tgpuDeviceGetStreamPriorityRange(&least_priority,
                                         &greatest_priority) != tgpuSuccess ||
        least_priority != TGPU_STREAM_PRIORITY_LEAST ||
        greatest_priority != TGPU_STREAM_PRIORITY_GREATEST ||
        tgpuStreamGetFlags(stream1, &stream_flags) != tgpuSuccess ||
        stream_flags != tgpuStreamNonBlocking ||
        tgpuStreamGetPriority(stream1, &stream_priority) != tgpuSuccess ||
        stream_priority != greatest_priority ||
        tgpuEventCreate(&dependency) != tgpuSuccess ||
        tgpuEventCreateWithFlags(&timing_start,
                                 tgpuEventBlockingSync) != tgpuSuccess ||
        tgpuEventCreate(&timing_stop) != tgpuSuccess ||
        tgpuEventCreateWithFlags(&untimed,
                                 tgpuEventDisableTiming) != tgpuSuccess) {
        return -108;
    }

    if (tgpuMalloc(&a_device, bytes) != tgpuSuccess ||
        tgpuMalloc(&b_device, bytes) != tgpuSuccess ||
        tgpuMalloc(&c0_device, bytes) != tgpuSuccess ||
        tgpuMalloc(&c1_device, bytes) != tgpuSuccess ||
        tgpuMalloc(&args0_device, sizeof(args0)) != tgpuSuccess ||
        tgpuMalloc(&args1_device, sizeof(args1)) != tgpuSuccess ||
        tgpuMalloc(&image_device,
                   CUDA_FACADE_DEVICE_PITCH * CUDA_FACADE_2D_HEIGHT) !=
            tgpuSuccess ||
        tgpuMallocHost(&pinned_source,
                       CUDA_FACADE_HOST_PITCH * CUDA_FACADE_2D_HEIGHT) !=
            tgpuSuccess) {
        return -2;
    }

    for (u32 index = 0;
         index < CUDA_FACADE_HOST_PITCH * CUDA_FACADE_2D_HEIGHT;
         index++) {
        pinned_source[index] = 0xa5U;
        registered_destination[index] = 0xccU;
        pageable_source[index] = 0xb5U;
        pageable_destination[index] = 0xddU;
    }
    for (u32 row = 0; row < CUDA_FACADE_2D_HEIGHT; row++) {
        for (u32 column = 0; column < CUDA_FACADE_2D_WIDTH; column++) {
            pinned_source[row * CUDA_FACADE_HOST_PITCH + column] =
                (u8)(row * 32U + column + 1U);
            pageable_source[row * CUDA_FACADE_HOST_PITCH + column] =
                (u8)(row * 32U + column + 101U);
        }
    }
    if (tgpuHostRegister(registered_destination,
                         sizeof(registered_destination),
                         tgpuHostRegisterDefault) != tgpuSuccess) {
        return -141;
    }
    if (tgpuMemcpy2DAsync(image_device, CUDA_FACADE_DEVICE_PITCH,
                          pinned_source, CUDA_FACADE_HOST_PITCH,
                          CUDA_FACADE_2D_WIDTH, CUDA_FACADE_2D_HEIGHT,
                          tgpuMemcpyHostToDevice, stream0) != tgpuSuccess) {
        return -142;
    }
    if (tgpuMemcpy2DAsync(registered_destination,
                          CUDA_FACADE_HOST_PITCH,
                          image_device, CUDA_FACADE_DEVICE_PITCH,
                          CUDA_FACADE_2D_WIDTH, CUDA_FACADE_2D_HEIGHT,
                          tgpuMemcpyDeviceToHost, stream0) != tgpuSuccess) {
        return -143;
    }
    tgpuError_t early_status = tgpuFreeHost(pinned_source);
    if (early_status != tgpuSuccess &&
        early_status != tgpuErrorResourceBusy) {
        return -144;
    }
    pinned_freed_early = early_status == tgpuSuccess;
    early_status = tgpuHostUnregister(registered_destination);
    if (early_status != tgpuSuccess &&
        early_status != tgpuErrorResourceBusy) {
        return -145;
    }
    registered_unregistered_early = early_status == tgpuSuccess;
    (void)tgpuGetLastError();

    for (u32 index = 0; index < CUDA_FACADE_ELEMENTS; index++) {
        a[index] = index;
        b[index] = CUDA_FACADE_ELEMENTS - index;
        c0[index] = 0;
        c1[index] = 0;
    }
    args0 = (TgpuFacadeVecAddArgs) {
        .a = (u32)(u64)a_device,
        .b = (u32)(u64)b_device,
        .c = (u32)(u64)c0_device,
    };
    args1 = (TgpuFacadeVecAddArgs) {
        .a = (u32)(u64)a_device,
        .b = (u32)(u64)b_device,
        .c = (u32)(u64)c1_device,
    };

    if (tgpuMemcpy(a_device, a, bytes, tgpuMemcpyHostToDevice) !=
            tgpuSuccess ||
        tgpuMemcpy(b_device, b, bytes, tgpuMemcpyHostToDevice) !=
            tgpuSuccess ||
        tgpuMemcpy(c0_device, c0, bytes, tgpuMemcpyHostToDevice) !=
            tgpuSuccess ||
        tgpuMemcpy(c1_device, c1, bytes, tgpuMemcpyHostToDevice) !=
            tgpuSuccess ||
        tgpuEventRecord(timing_start, stream0) != tgpuSuccess ||
        tgpuMemcpyAsync(args0_device, &args0, sizeof(args0),
                        tgpuMemcpyHostToDevice, stream0) != tgpuSuccess ||
        tgpuMemcpyAsync(args1_device, &args1, sizeof(args1),
                        tgpuMemcpyHostToDevice, stream1) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, args0_device,
                             TGPU_GRID(1, 1, 1),
                             TGPU_BLOCK(CUDA_FACADE_ELEMENTS, 1, 1),
                             0, stream0) != tgpuSuccess ||
        tgpuEventRecord(dependency, stream0) != tgpuSuccess ||
        tgpuEventRecord(timing_stop, stream0) != tgpuSuccess ||
        tgpuStreamWaitEvent(stream1, dependency, 1) !=
            tgpuErrorInvalidValue) {
        return -3;
    }
    (void)tgpuGetLastError();
    if (tgpuStreamWaitEvent(stream1, dependency, 0) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, args1_device,
                             TGPU_GRID(1, 1, 1),
                             TGPU_BLOCK(CUDA_FACADE_ELEMENTS, 1, 1),
                             0, stream1) != tgpuSuccess) {
        return -3;
    }

    if (tgpuMemcpyAsync(c0, c0_device, bytes,
                        tgpuMemcpyDeviceToHost, stream0) !=
            tgpuSuccess ||
        tgpuMemcpyAsync(c1, c1_device, bytes,
                        tgpuMemcpyDeviceToHost, stream1) !=
            tgpuSuccess) {
        return -4;
    }
    async_query = tgpuStreamQuery(stream0);
    if ((async_query != tgpuSuccess &&
         async_query != tgpuErrorNotReady) ||
        tgpuEventSynchronize(timing_stop) != tgpuSuccess ||
        tgpuEventElapsedTime(&elapsed_ms, timing_start, timing_stop) !=
            tgpuSuccess) {
        return -12;
    }
    memcpy(&elapsed_bits, &elapsed_ms, sizeof(elapsed_bits));
    if (!elapsed_bits ||
        tgpuEventRecord(untimed, stream0) != tgpuSuccess ||
        tgpuEventSynchronize(untimed) != tgpuSuccess ||
        tgpuEventElapsedTime(&elapsed_ms, timing_start, untimed) !=
            tgpuErrorInvalidValue ||
        tgpuStreamSynchronize(stream0) != tgpuSuccess) {
        return -19;
    }
    (void)tgpuGetLastError();
    for (u32 index = 0; index < CUDA_FACADE_ELEMENTS; index++) {
        if (c0[index] != CUDA_FACADE_ELEMENTS) {
            return -5;
        }
    }
    for (u32 row = 0; row < CUDA_FACADE_2D_HEIGHT; row++) {
        for (u32 column = 0; column < CUDA_FACADE_HOST_PITCH; column++) {
            u8 expected = column < CUDA_FACADE_2D_WIDTH
                ? (u8)(row * 32U + column + 1U) : 0xccU;

            if (registered_destination[
                    row * CUDA_FACADE_HOST_PITCH + column] != expected) {
                return -15;
            }
        }
    }
    if ((!pinned_freed_early &&
         tgpuFreeHost(pinned_source) != tgpuSuccess) ||
        (!registered_unregistered_early &&
         tgpuHostUnregister(registered_destination) != tgpuSuccess)) {
        return -16;
    }
    if (tgpuMemcpy2DAsync(image_device, CUDA_FACADE_DEVICE_PITCH,
                          pageable_source, CUDA_FACADE_HOST_PITCH,
                          CUDA_FACADE_2D_WIDTH, CUDA_FACADE_2D_HEIGHT,
                          tgpuMemcpyHostToDevice, stream0) != tgpuSuccess ||
        tgpuMemcpy2DAsync(pageable_destination,
                          CUDA_FACADE_HOST_PITCH,
                          image_device, CUDA_FACADE_DEVICE_PITCH,
                          CUDA_FACADE_2D_WIDTH, CUDA_FACADE_2D_HEIGHT,
                          tgpuMemcpyDeviceToHost, stream0) != tgpuSuccess ||
        tgpuStreamSynchronize(stream0) != tgpuSuccess) {
        return -17;
    }
    for (u32 row = 0; row < CUDA_FACADE_2D_HEIGHT; row++) {
        for (u32 column = 0; column < CUDA_FACADE_HOST_PITCH; column++) {
            u8 expected = column < CUDA_FACADE_2D_WIDTH
                ? (u8)(row * 32U + column + 101U) : 0xddU;

            if (pageable_destination[
                    row * CUDA_FACADE_HOST_PITCH + column] != expected) {
                return -18;
            }
        }
    }
    /* Destroy must invalidate the handle without waiting for c1 D2H. */
    if (tgpuStreamDestroy(stream1) != tgpuSuccess ||
        tgpuStreamQuery(stream1) != tgpuErrorInvalidValue ||
        tgpuDeviceSynchronize() != tgpuSuccess) {
        return -12;
    }
    for (u32 index = 0; index < CUDA_FACADE_ELEMENTS; index++) {
        if (c1[index] != CUDA_FACADE_ELEMENTS) {
            return -5;
        }
    }

    if (tgpuVaReserve(context, &reservation, &vm_address,
                      page, page, 0) != TGPU_SUCCESS ||
        tgpuMemCreate(context, &vm_memory, page) != TGPU_SUCCESS) {
        return -6;
    }
    operation = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_MAP,
        .memory = vm_memory,
        .permissions = TGPU_VM_READ | TGPU_VM_WRITE,
        .va = vm_address,
        .size = page,
    };
    if (tgpuVmBind(context, &operation, 1, TGPU_VM_BIND_ASYNC,
                   0, &map_fence) != TGPU_SUCCESS ||
        tgpuDeviceSynchronize() != tgpuSuccess ||
        tgpuVmBindQuery(context, map_fence) != TGPU_SUCCESS) {
        return -7;
    }

    sync_info = (TgpuDeviceSynchronizeRequest) {
        .version = TGPU_UAPI_VERSION,
        .context = context,
    };
    if (sys_gpu(TGPU_OP_DEVICE_SYNCHRONIZE, &sync_info,
        sizeof(sync_info)) != TGPU_SUCCESS ||
        sync_info.stream_fence_count != 1 ||
        sync_info.vm_fence != map_fence ||
        !sync_info.reset_generation ||
        sys_gpu(TGPU_OP_DEVICE_SYNCHRONIZE, &sync_info,
                sizeof(sync_info) - 1) != TGPU_ERROR_INVALID) {
        return -8;
    }

    operation = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_UNMAP,
        .va = vm_address,
        .size = page,
    };
    if (tgpuVmBind(context, &operation, 1, TGPU_VM_BIND_ASYNC,
                   map_fence, &unmap_fence) != TGPU_SUCCESS ||
        tgpuDeviceSynchronize() != tgpuSuccess ||
        tgpuVmBindQuery(context, unmap_fence) != TGPU_SUCCESS ||
        tgpuMemDestroy(context, vm_memory) != TGPU_SUCCESS ||
        tgpuVaFree(context, reservation) != TGPU_SUCCESS) {
        return -9;
    }

    if (tgpuMemcpyAsync(c0_device, c0, bytes,
                        tgpuMemcpyHostToDevice,
                        (tgpuStream_t)0xffffffffU) !=
            tgpuErrorInvalidValue) {
        return -13;
    }
    (void)tgpuGetLastError();

    if (tgpuEventDestroy(untimed) != tgpuSuccess ||
        tgpuEventDestroy(timing_stop) != tgpuSuccess ||
        tgpuEventDestroy(timing_start) != tgpuSuccess ||
        tgpuEventDestroy(dependency) != tgpuSuccess ||
        tgpuStreamDestroy(stream0) != tgpuSuccess ||
        tgpuFree(image_device) != tgpuSuccess ||
        tgpuFree(args1_device) != tgpuSuccess ||
        tgpuFree(args0_device) != tgpuSuccess ||
        tgpuFree(c1_device) != tgpuSuccess ||
        tgpuFree(c0_device) != tgpuSuccess ||
        tgpuFree(b_device) != tgpuSuccess ||
        tgpuFree(a_device) != tgpuSuccess) {
        return -10;
    }

    if (tgpuSetDevice(1) != tgpuErrorInvalidValue ||
        tgpuPeekAtLastError() != tgpuErrorInvalidValue ||
        tgpuGetLastError() != tgpuErrorInvalidValue ||
        tgpuPeekAtLastError() != tgpuSuccess) {
        return -11;
    }

    printf("TGPU CUDA FACADE PASS uapi=%d streams=%d vm_fence=%lx "
           "generation=%d async_bytes=%d async_query=%d 2d=%dx%d "
           "grid=%dx%dx%d block=%dx%dx%d event_ms_bits=%x value=%d\n",
           TGPU_UAPI_VERSION, sync_info.stream_fence_count,
           sync_info.vm_fence, sync_info.reset_generation,
           (int)(2 * sizeof(args0) + 2 * bytes), async_query,
           CUDA_FACADE_2D_WIDTH, CUDA_FACADE_2D_HEIGHT,
           1, 1, 1, CUDA_FACADE_ELEMENTS, 1, 1, elapsed_bits, c0[0]);
    return 0;
}

int main(void)
{
    int status = run_cuda_facade_test();

    if (status != 0) {
        printf("TGPU CUDA FACADE FAIL status=%d error=%s\n",
               status, tgpuGetErrorName(tgpuPeekAtLastError()));
    }
    while (1) {
        sys_yield();
    }
    return status;
}
