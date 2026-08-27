#include <rvos/tgpu_runtime_api.h>
#include <rvos/gpu_kernels.h>
#include <rvos/syscall.h>
#include <rvos/stdio.h>

#define CUDA_FACADE_ELEMENTS 32U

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
        !(properties.capabilities & TGPU_CAP_ASYNC_MEMCPY)) {
        return -104;
    }
    if (tgpuGetCurrentContext(&context) != tgpuSuccess) {
        return -105;
    }
    if (tgpuStreamCreate(&stream0) != tgpuSuccess) {
        return -106;
    }
    if (tgpuStreamCreate(&stream1) != tgpuSuccess) {
        return -107;
    }

    if (tgpuMalloc(&a_device, bytes) != tgpuSuccess ||
        tgpuMalloc(&b_device, bytes) != tgpuSuccess ||
        tgpuMalloc(&c0_device, bytes) != tgpuSuccess ||
        tgpuMalloc(&c1_device, bytes) != tgpuSuccess ||
        tgpuMalloc(&args0_device, sizeof(args0)) != tgpuSuccess ||
        tgpuMalloc(&args1_device, sizeof(args1)) != tgpuSuccess) {
        return -2;
    }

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
        tgpuMemcpyAsync(args0_device, &args0, sizeof(args0),
                        tgpuMemcpyHostToDevice, stream0) != tgpuSuccess ||
        tgpuMemcpyAsync(args1_device, &args1, sizeof(args1),
                        tgpuMemcpyHostToDevice, stream1) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, args0_device,
                             TGPU_GRID(1, 1, 1),
                             TGPU_BLOCK(CUDA_FACADE_ELEMENTS, 1, 1),
                             0, stream0) != tgpuSuccess ||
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
        tgpuDeviceSynchronize() != tgpuSuccess) {
        return -12;
    }
    for (u32 index = 0; index < CUDA_FACADE_ELEMENTS; index++) {
        if (c0[index] != CUDA_FACADE_ELEMENTS ||
            c1[index] != CUDA_FACADE_ELEMENTS) {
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
        sync_info.stream_fence_count != 2 ||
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

    if (tgpuStreamDestroy(stream1) != tgpuSuccess ||
        tgpuStreamDestroy(stream0) != tgpuSuccess ||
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
           "generation=%d async_bytes=%d async_query=%d "
           "grid=%dx%dx%d block=%dx%dx%d value=%d\n",
           TGPU_UAPI_VERSION, sync_info.stream_fence_count,
           sync_info.vm_fence, sync_info.reset_generation,
           (int)(2 * sizeof(args0) + 2 * bytes), async_query,
           1, 1, 1, CUDA_FACADE_ELEMENTS, 1, 1, c0[0]);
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
