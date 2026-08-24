#include <timeros/gpu_runtime.h>
#include <timeros/gpu_kernels.h>
#include <timeros/syscall.h>
#include <timeros/string.h>

#define VECTOR_COUNT 32U

typedef struct {
    u32 a;
    u32 b;
    u32 c;
} VecAddArgs;

static int run_umd_test(void)
{
    TgpuDeviceProperties properties;
    TgpuContext context;
    TgpuStream stream;
    TgpuEvent event;
    TgpuMemory a_memory;
    TgpuMemory b_memory;
    TgpuMemory c_memory;
    TgpuMemory args_memory;
    u64 a_pointer;
    u64 b_pointer;
    u64 c_pointer;
    u64 args_pointer;
    u32 a[VECTOR_COUNT];
    u32 b[VECTOR_COUNT];
    u32 c[VECTOR_COUNT];
    const u32 grid[3] = { 1, 1, 1 };
    const u32 block[3] = { VECTOR_COUNT, 1, 1 };
    VecAddArgs args;
    int query;

    if (sys_gpu(TGPU_OP_DEVICE_GET, (void *)0x200000,
                sizeof(properties)) != TGPU_ERROR_INVALID ||
        tgpuInit() != TGPU_SUCCESS ||
        tgpuGetDeviceProperties(&properties) != TGPU_SUCCESS ||
        properties.abi_version == 0 ||
        !properties.async_engine ||
        tgpuContextCreate(&context) != TGPU_SUCCESS ||
        tgpuStreamCreate(context, &stream) != TGPU_SUCCESS ||
        tgpuEventCreate(context, &event) != TGPU_SUCCESS ||
        tgpuMalloc(context, &a_memory, &a_pointer, sizeof(a)) !=
            TGPU_SUCCESS ||
        tgpuMalloc(context, &b_memory, &b_pointer, sizeof(b)) !=
            TGPU_SUCCESS ||
        tgpuMalloc(context, &c_memory, &c_pointer, sizeof(c)) !=
            TGPU_SUCCESS ||
        tgpuMalloc(context, &args_memory, &args_pointer, sizeof(args)) !=
            TGPU_SUCCESS ||
        a_pointer > 0xffffffffULL || b_pointer > 0xffffffffULL ||
        c_pointer > 0xffffffffULL || args_pointer > 0xffffffffULL) {
        return -1;
    }

    for (u32 index = 0; index < VECTOR_COUNT; index++) {
        a[index] = index;
        b[index] = VECTOR_COUNT - index;
        c[index] = 0;
    }
    args.a = (u32)a_pointer;
    args.b = (u32)b_pointer;
    args.c = (u32)c_pointer;
    if (tgpuMemcpy(context, a_memory, 0, a, sizeof(a),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, b_memory, 0, b, sizeof(b),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, c_memory, 0, c, sizeof(c),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuMemcpy(context, args_memory, 0, &args, sizeof(args),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
        tgpuLaunchKernel(context, stream, GPU_KERNEL_VEC_ADD,
                         args_memory, 0, grid, block, 0) != TGPU_SUCCESS ||
        tgpuEventRecord(context, event, stream) != TGPU_SUCCESS) {
        return -2;
    }

    query = tgpuEventQuery(context, event);
    if (query != TGPU_SUCCESS && query != TGPU_ERROR_NOT_READY) {
        return -3;
    }
    if (tgpuEventSynchronize(context, event) != TGPU_SUCCESS ||
        tgpuMemcpy(context, c_memory, 0, c, sizeof(c),
                   TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS) {
        return -4;
    }
    for (u32 index = 0; index < VECTOR_COUNT; index++) {
        if (c[index] != VECTOR_COUNT) {
            return -5;
        }
    }

    if (tgpuEventDestroy(context, event) != TGPU_SUCCESS ||
        tgpuEventQuery(context, event) != TGPU_ERROR_INVALID ||
        tgpuStreamDestroy(context, stream) != TGPU_SUCCESS ||
        tgpuStreamQuery(context, stream) != TGPU_ERROR_INVALID ||
        tgpuFree(context, args_memory) != TGPU_SUCCESS ||
        tgpuFree(context, args_memory) != TGPU_ERROR_INVALID ||
        tgpuFree(context, c_memory) != TGPU_SUCCESS ||
        tgpuFree(context, b_memory) != TGPU_SUCCESS ||
        tgpuFree(context, a_memory) != TGPU_SUCCESS ||
        tgpuContextDestroy(context) != TGPU_SUCCESS) {
        return -6;
    }
    printf("GPU UMD PASS abi=%d vram=%lx stream=%x event_query=%d "
           "elements=%d value=%d\n",
           properties.abi_version, properties.vram_size, stream, query,
           VECTOR_COUNT, c[0]);
    return 0;
}

int main(void)
{
    int status = run_umd_test();

    if (status != 0) {
        printf("GPU UMD FAIL status=%d\n", status);
    }
    while (1) {
        sys_yield();
    }
    return status;
}
