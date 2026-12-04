#include <rvos/tgpu_runtime_api.h>
#include <rvos/gpu_kernels.h>
#include <rvos/gpgpu_abi.h>
#include <rvos/syscall.h>
#include <rvos/stdio.h>
#include <rvos/string.h>

#define CUDA_FACADE_ELEMENTS 32U
#define CUDA_FACADE_2D_WIDTH 13U
#define CUDA_FACADE_2D_HEIGHT 4U
#define CUDA_FACADE_HOST_PITCH 19U
#define CUDA_FACADE_DEVICE_PITCH 23U
#define TGPU_GRAPH_BENCH_ROUNDS 8U
#define TGPU_GRAPH_BENCH_NODES 12U
#define TGPU_TEST_MAX_DEVICES 6
#define TGPU_OVERLAP_COPY_BYTES (8U * 1024U * 1024U)
#define TGPU_OVERLAP_GRID_BLOCKS 32768U
#define TGPU_FAST_OVERLAP_INNER 1024U
#define TGPU_FAST_OVERLAP_COLUMNS 2048U
#define TGPU_FAST_OVERLAP_ROWS 32U
#define TGPU_FAST_OVERLAP_WEIGHT_BYTES \
    (TGPU_FAST_OVERLAP_INNER * TGPU_FAST_OVERLAP_COLUMNS * sizeof(u32))

typedef struct {
    u32 a;
    u32 b;
    u32 c;
} TgpuFacadeVecAddArgs;

static int run_context_test(void)
{
    TgpuContext current = 1;
    TgpuContext a = 0;
    TgpuContext b = 0;
    TgpuContext popped = 0;
    TgpuContext primary0 = 0;
    TgpuContext primary1 = 0;
    TgpuContextInfoRequest info;
    TgpuPrimaryContextRequest state;
    void *regular_a = NULL;
    void *regular_b = NULL;
    void *regular_c = NULL;
    void *regular_args = NULL;
    tgpuStream_t regular_stream = 0;
    tgpuEvent_t regular_event = 0;
    u32 host_a[4] = { 1, 2, 3, 4 };
    u32 host_b[4] = { 10, 20, 30, 40 };
    u32 host_c[4] = { 0 };
    TgpuFacadeVecAddArgs regular_launch;
    void *stale_primary_memory = NULL;
    void *fresh_primary_memory = NULL;
    u32 primary_epoch;

    if (tgpuContextGetCurrent(&current) != TGPU_SUCCESS || current != 0 ||
        tgpuContextCreateOnDevice(&a, 0) != TGPU_SUCCESS ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS || current != a ||
        tgpuContextCreateOnDevice(&b, 0) != TGPU_SUCCESS ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS || current != b ||
        tgpuContextPopCurrent(&popped) != TGPU_SUCCESS || popped != b ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS || current != a ||
        tgpuContextPushCurrent(b) != TGPU_SUCCESS ||
        tgpuContextSetCurrent(a) != TGPU_SUCCESS ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS || current != a ||
        tgpuContextGetInfo(a, &info) != TGPU_SUCCESS ||
        info.device != 0 || info.kind != TGPU_CONTEXT_KIND_REGULAR ||
        !info.resources_active || !info.resource_epoch ||
        tgpuMalloc(&regular_a, sizeof(host_a)) != tgpuSuccess ||
        tgpuMalloc(&regular_b, sizeof(host_b)) != tgpuSuccess ||
        tgpuMalloc(&regular_c, sizeof(host_c)) != tgpuSuccess ||
        tgpuMalloc(&regular_args, sizeof(regular_launch)) != tgpuSuccess ||
        tgpuStreamCreate(&regular_stream) != tgpuSuccess ||
        tgpuEventCreate(&regular_event) != tgpuSuccess) {
        return -1;
    }
    regular_launch = (TgpuFacadeVecAddArgs) {
        .a = (u32)(u64)regular_a,
        .b = (u32)(u64)regular_b,
        .c = (u32)(u64)regular_c,
    };
    if (tgpuMemcpyAsync(regular_a, host_a, sizeof(host_a),
                        tgpuMemcpyHostToDevice, regular_stream) !=
            tgpuSuccess ||
        tgpuMemcpyAsync(regular_b, host_b, sizeof(host_b),
                        tgpuMemcpyHostToDevice, regular_stream) !=
            tgpuSuccess ||
        tgpuMemcpyAsync(regular_args, &regular_launch,
                        sizeof(regular_launch), tgpuMemcpyHostToDevice,
                        regular_stream) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, regular_args,
                             TGPU_GRID(1, 1, 1), TGPU_BLOCK(4, 1, 1),
                             0, regular_stream) != tgpuSuccess ||
        tgpuEventRecord(regular_event, regular_stream) != tgpuSuccess ||
        tgpuEventSynchronize(regular_event) != tgpuSuccess ||
        tgpuMemcpy(host_c, regular_c, sizeof(host_c),
                   tgpuMemcpyDeviceToHost) != tgpuSuccess ||
        host_c[0] != 11 || host_c[1] != 22 ||
        host_c[2] != 33 || host_c[3] != 44 ||
        tgpuEventDestroy(regular_event) != tgpuSuccess ||
        tgpuStreamDestroy(regular_stream) != tgpuSuccess ||
        tgpuFree(regular_args) != tgpuSuccess ||
        tgpuFree(regular_c) != tgpuSuccess ||
        tgpuFree(regular_b) != tgpuSuccess ||
        tgpuFree(regular_a) != tgpuSuccess) {
        return -1;
    }
    for (u32 depth = 2; depth < TGPU_CONTEXT_STACK_DEPTH; depth++) {
        if (tgpuContextPushCurrent(a) != TGPU_SUCCESS) {
            return -1;
        }
    }
    if (tgpuContextPushCurrent(a) != TGPU_ERROR_BUSY ||
        tgpuContextDestroy(b) != TGPU_SUCCESS ||
        tgpuContextDestroy(a) != TGPU_SUCCESS ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS || current != 0 ||
        tgpuDevicePrimaryContextRetain(&primary0, 0) != TGPU_SUCCESS ||
        tgpuDevicePrimaryContextRetain(&primary1, 0) != TGPU_SUCCESS ||
        primary0 != primary1 ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS || current != 0 ||
        tgpuDevicePrimaryContextGetState(0, &state) != TGPU_SUCCESS ||
        state.context != primary0 || state.retain_count != 2 ||
        !state.active || !state.resource_epoch) {
        return -1;
    }
    primary_epoch = state.resource_epoch;
    if (tgpuDevicePrimaryContextRelease(0) != TGPU_SUCCESS ||
        tgpuDevicePrimaryContextGetState(0, &state) != TGPU_SUCCESS ||
        state.context != primary0 || state.retain_count != 1 ||
        !state.active || state.resource_epoch != primary_epoch ||
        tgpuDevicePrimaryContextRelease(0) != TGPU_SUCCESS ||
        tgpuDevicePrimaryContextGetState(0, &state) != TGPU_SUCCESS ||
        state.retain_count != 0 || state.active ||
        state.resource_epoch == primary_epoch) {
        return -1;
    }
    primary_epoch = state.resource_epoch;
    if (tgpuContextSetCurrent(primary0) != TGPU_SUCCESS ||
        tgpuMalloc(&stale_primary_memory, sizeof(u32)) != tgpuSuccess ||
        tgpuContextGetInfo(primary0, &info) != TGPU_SUCCESS ||
        info.resource_epoch != primary_epoch || !info.resources_active ||
        tgpuDevicePrimaryContextGetState(0, &state) != TGPU_SUCCESS ||
        state.context != primary0 || state.retain_count != 1 ||
        !state.active) {
        return -1;
    }
    primary_epoch = info.resource_epoch;
    if (tgpuDevicePrimaryContextReset(0) != TGPU_SUCCESS ||
        tgpuContextGetInfo(primary0, &info) != TGPU_SUCCESS ||
        info.resource_epoch == primary_epoch || !info.resources_active ||
        tgpuFree(stale_primary_memory) != tgpuErrorInvalidValue ||
        tgpuMalloc(&fresh_primary_memory, sizeof(u32)) != tgpuSuccess ||
        tgpuFree(fresh_primary_memory) != tgpuSuccess) {
        return -2;
    }
    primary_epoch = info.resource_epoch;
    if (tgpuDevicePrimaryContextRelease(0) != TGPU_SUCCESS ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS ||
        current != primary0 ||
        tgpuContextGetInfo(primary0, &info) != TGPU_SUCCESS ||
        info.resources_active || info.resource_epoch == primary_epoch ||
        tgpuContextSetCurrent(0) != TGPU_SUCCESS ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS || current != 0 ||
        (primary_epoch = info.resource_epoch) == 0 ||
        tgpuSetDevice(0) != tgpuSuccess ||
        tgpuContextGetCurrent(&current) != TGPU_SUCCESS ||
        current != primary0 ||
        tgpuContextGetInfo(primary0, &info) != TGPU_SUCCESS ||
        !info.resources_active || info.resource_epoch != primary_epoch) {
        return -2;
    }
    printf("TGPU CONTEXT PASS cold=0 regular=stack-set-push-pop "
           "runtime=adopts-driver-current-revives-primary "
           "primary=same-handle-no-push-release-no-pop-reset epoch=%d\n",
           info.resource_epoch);
    return 0;
}

static int run_dual_engine_workload(void)
{
    tgpuStream_t compute_stream = 0;
    tgpuStream_t copy_stream = 0;
    void *a_device = NULL;
    void *b_device = NULL;
    void *c_device = NULL;
    void *args_device = NULL;
    void *copy_device = NULL;
    void *fast_input_device = NULL;
    void *fast_weight_device = NULL;
    void *fast_bias_device = NULL;
    void *fast_output_device = NULL;
    void *fast_args_device = NULL;
    u8 *copy_source = NULL;
    u8 *copy_result = NULL;
    u32 *fast_input = NULL;
    u32 *fast_weight = NULL;
    u32 *fast_bias = NULL;
    u32 *fast_output = NULL;
    u32 a[32];
    u32 b[32];
    u32 c[32] = { 0 };
    TgpuFacadeVecAddArgs arguments;
    u32 fast_args[8];

    if (tgpuSetDevice(0) != tgpuSuccess ||
        tgpuStreamCreateWithFlags(&compute_stream,
                                  tgpuStreamNonBlocking) != tgpuSuccess ||
        tgpuStreamCreateWithFlags(&copy_stream,
                                  tgpuStreamNonBlocking) != tgpuSuccess ||
        tgpuMalloc(&a_device, sizeof(a)) != tgpuSuccess ||
        tgpuMalloc(&b_device, sizeof(b)) != tgpuSuccess ||
        tgpuMalloc(&c_device, sizeof(c)) != tgpuSuccess ||
        tgpuMalloc(&args_device, sizeof(arguments)) != tgpuSuccess ||
        tgpuMalloc(&copy_device, TGPU_OVERLAP_COPY_BYTES) != tgpuSuccess ||
        tgpuMallocHost(&copy_source, TGPU_OVERLAP_COPY_BYTES) != tgpuSuccess ||
        tgpuMallocHost(&copy_result, TGPU_OVERLAP_COPY_BYTES) != tgpuSuccess) {
        printf("TGPU OVERLAP ALLOC DIAG a=%p b=%p c=%p args=%p copy=%p "
               "source=%p result=%p\n", a_device, b_device, c_device,
               args_device, copy_device, copy_source, copy_result);
        return -1;
    }
    for (u32 index = 0; index < 32; index++) {
        a[index] = index + 1U;
        b[index] = 100U - index;
    }
    memset(copy_source, 0x6d, TGPU_OVERLAP_COPY_BYTES);
    memset(copy_result, 0, TGPU_OVERLAP_COPY_BYTES);
    arguments = (TgpuFacadeVecAddArgs) {
        .a = (u32)(u64)a_device,
        .b = (u32)(u64)b_device,
        .c = (u32)(u64)c_device,
    };
    if (tgpuMemcpy(a_device, a, sizeof(a), tgpuMemcpyHostToDevice) !=
            tgpuSuccess ||
        tgpuMemcpy(b_device, b, sizeof(b), tgpuMemcpyHostToDevice) !=
            tgpuSuccess ||
        tgpuMemcpy(args_device, &arguments, sizeof(arguments),
                   tgpuMemcpyHostToDevice) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, args_device,
                             TGPU_GRID(TGPU_OVERLAP_GRID_BLOCKS, 1, 1),
                             TGPU_BLOCK(32, 1, 1), 0,
                             compute_stream) != tgpuSuccess ||
        tgpuMemcpyAsync(copy_device, copy_source, TGPU_OVERLAP_COPY_BYTES,
                        tgpuMemcpyHostToDevice, copy_stream) != tgpuSuccess ||
        tgpuStreamSynchronize(copy_stream) != tgpuSuccess ||
        tgpuStreamSynchronize(compute_stream) != tgpuSuccess ||
        tgpuMemcpyAsync(copy_result, copy_device, TGPU_OVERLAP_COPY_BYTES,
                        tgpuMemcpyDeviceToHost, copy_stream) != tgpuSuccess ||
        tgpuStreamSynchronize(copy_stream) != tgpuSuccess ||
        tgpuMemcpy(c, c_device, sizeof(c), tgpuMemcpyDeviceToHost) !=
            tgpuSuccess) {
        return -2;
    }
    for (u32 index = 0; index < 32; index++) {
        if (c[index] != 101U) {
            return -3;
        }
    }
    for (u32 offset = 0; offset < TGPU_OVERLAP_COPY_BYTES;
         offset += 64U * 1024U) {
        if (copy_result[offset] != 0x6dU) {
            return -4;
        }
    }
    if (copy_result[TGPU_OVERLAP_COPY_BYTES - 1] != 0x6dU) {
        return -4;
    }
    if (tgpuFree(args_device) != tgpuSuccess ||
        tgpuFree(c_device) != tgpuSuccess ||
        tgpuFree(b_device) != tgpuSuccess ||
        tgpuFree(a_device) != tgpuSuccess ||
        tgpuMalloc(&fast_input_device,
                   TGPU_FAST_OVERLAP_ROWS * TGPU_FAST_OVERLAP_INNER *
                       sizeof(u32)) != tgpuSuccess ||
        tgpuMalloc(&fast_weight_device,
                   TGPU_FAST_OVERLAP_WEIGHT_BYTES) != tgpuSuccess ||
        tgpuMalloc(&fast_bias_device,
                   TGPU_FAST_OVERLAP_COLUMNS * sizeof(u32)) != tgpuSuccess ||
        tgpuMalloc(&fast_output_device,
                   TGPU_FAST_OVERLAP_ROWS * TGPU_FAST_OVERLAP_COLUMNS *
                       sizeof(u32)) != tgpuSuccess ||
        tgpuMalloc(&fast_args_device, sizeof(fast_args)) != tgpuSuccess ||
        tgpuMallocHost(&fast_input,
                       TGPU_FAST_OVERLAP_ROWS * TGPU_FAST_OVERLAP_INNER *
                           sizeof(u32)) != tgpuSuccess ||
        tgpuMallocHost(&fast_bias,
                       TGPU_FAST_OVERLAP_COLUMNS * sizeof(u32)) != tgpuSuccess ||
        tgpuMallocHost(&fast_output,
                       TGPU_FAST_OVERLAP_ROWS * TGPU_FAST_OVERLAP_COLUMNS *
                           sizeof(u32)) != tgpuSuccess) {
        return -5;
    }

    /* Reuse the completed Copy readback staging allocation for the zero
     * weights.  Keeping a third 8 MiB physically-contiguous host allocation
     * alive is unnecessary and can exhaust the guest's bounded DMA pool. */
    fast_weight = (u32 *)copy_result;
    memset(fast_input, 0, TGPU_FAST_OVERLAP_ROWS *
                           TGPU_FAST_OVERLAP_INNER * sizeof(u32));
    memset(fast_weight, 0, TGPU_FAST_OVERLAP_WEIGHT_BYTES);
    memset(fast_output, 0, TGPU_FAST_OVERLAP_ROWS *
                            TGPU_FAST_OVERLAP_COLUMNS * sizeof(u32));
    for (u32 column = 0; column < TGPU_FAST_OVERLAP_COLUMNS; column++) {
        fast_bias[column] = 0x3f800000U;
    }
    fast_args[0] = (u32)(u64)fast_input_device;
    fast_args[1] = (u32)(u64)fast_weight_device;
    fast_args[2] = (u32)(u64)fast_output_device;
    fast_args[3] = TGPU_FAST_OVERLAP_ROWS;
    fast_args[4] = TGPU_FAST_OVERLAP_INNER;
    fast_args[5] = TGPU_FAST_OVERLAP_COLUMNS;
    fast_args[6] = (u32)(u64)fast_bias_device;
    fast_args[7] = GPGPU_FAST_ROLE_O_PROJ;
    memset(copy_source, 0x4f, TGPU_OVERLAP_COPY_BYTES);
    memset(copy_result, 0, TGPU_OVERLAP_COPY_BYTES);
    if (tgpuMemcpy(fast_input_device, fast_input,
                   TGPU_FAST_OVERLAP_ROWS * TGPU_FAST_OVERLAP_INNER *
                       sizeof(u32),
                   tgpuMemcpyHostToDevice) != tgpuSuccess ||
        tgpuMemcpy(fast_weight_device, fast_weight,
                   TGPU_FAST_OVERLAP_WEIGHT_BYTES,
                   tgpuMemcpyHostToDevice) != tgpuSuccess ||
        tgpuMemcpy(fast_bias_device, fast_bias,
                   TGPU_FAST_OVERLAP_COLUMNS * sizeof(u32),
                   tgpuMemcpyHostToDevice) != tgpuSuccess ||
        tgpuMemcpy(fast_args_device, fast_args, sizeof(fast_args),
                   tgpuMemcpyHostToDevice) != tgpuSuccess) {
        return -6;
    }
    /* Multiple rows reuse the same 8 MiB weight matrix and keep Compute
     * active across the guest syscall gap before independent Copy arrives. */
    if (tgpuLaunchKernelById(
            GPU_KERNEL_GEMM, fast_args_device,
            TGPU_GRID(TGPU_FAST_OVERLAP_COLUMNS / 32U,
                      TGPU_FAST_OVERLAP_ROWS, 1),
            TGPU_BLOCK(32, 1, 1),
            GPGPU_FAST_KERNEL_MAGIC | GPGPU_FAST_GEMM_BIAS,
            compute_stream) != tgpuSuccess ||
        tgpuMemcpyAsync(copy_device, copy_source,
                        TGPU_OVERLAP_COPY_BYTES,
                        tgpuMemcpyHostToDevice, copy_stream) != tgpuSuccess) {
        return -6;
    }
    if (tgpuStreamSynchronize(copy_stream) != tgpuSuccess ||
        tgpuStreamSynchronize(compute_stream) != tgpuSuccess ||
        tgpuMemcpy(fast_output, fast_output_device,
                   TGPU_FAST_OVERLAP_ROWS * TGPU_FAST_OVERLAP_COLUMNS *
                       sizeof(u32),
                   tgpuMemcpyDeviceToHost) != tgpuSuccess ||
        tgpuMemcpyAsync(copy_result, copy_device, TGPU_OVERLAP_COPY_BYTES,
                        tgpuMemcpyDeviceToHost, copy_stream) != tgpuSuccess ||
        tgpuStreamSynchronize(copy_stream) != tgpuSuccess) {
        return -6;
    }
    for (u32 column = 0; column < TGPU_FAST_OVERLAP_ROWS *
                              TGPU_FAST_OVERLAP_COLUMNS; column++) {
        if (fast_output[column] != 0x3f800000U) {
            return -7;
        }
    }
    for (u32 offset = 0; offset < TGPU_OVERLAP_COPY_BYTES;
         offset += 64U * 1024U) {
        if (copy_result[offset] != 0x4fU) {
            return -8;
        }
    }
    if (copy_result[TGPU_OVERLAP_COPY_BYTES - 1] != 0x4fU ||
        tgpuFreeHost(fast_output) != tgpuSuccess ||
        tgpuFreeHost(fast_bias) != tgpuSuccess ||
        tgpuFreeHost(fast_input) != tgpuSuccess ||
        tgpuFreeHost(copy_result) != tgpuSuccess ||
        tgpuFreeHost(copy_source) != tgpuSuccess ||
        tgpuFree(fast_args_device) != tgpuSuccess ||
        tgpuFree(fast_output_device) != tgpuSuccess ||
        tgpuFree(fast_bias_device) != tgpuSuccess ||
        tgpuFree(fast_weight_device) != tgpuSuccess ||
        tgpuFree(fast_input_device) != tgpuSuccess ||
        tgpuFree(copy_device) != tgpuSuccess ||
        tgpuStreamDestroy(copy_stream) != tgpuSuccess ||
        tgpuStreamDestroy(compute_stream) != tgpuSuccess) {
        return -9;
    }
    printf("TGPU DUAL ENGINE WORKLOAD PASS rv32_grid=%d copy_bytes=%d "
           "values=verified\n", TGPU_OVERLAP_GRID_BLOCKS,
           TGPU_OVERLAP_COPY_BYTES);
    printf("TGPU HOST FAST WORKLOAD PASS rows=%d inner=%d columns=%d "
           "copy_bytes=%d values=verified\n", TGPU_FAST_OVERLAP_ROWS,
           TGPU_FAST_OVERLAP_INNER, TGPU_FAST_OVERLAP_COLUMNS,
           TGPU_OVERLAP_COPY_BYTES);
    return 0;
}

static int run_multigpu_test(int device_count)
{
    void *pointers[TGPU_TEST_MAX_DEVICES] = { 0 };
    void *targets[TGPU_TEST_MAX_DEVICES] = { 0 };
    void *managed[2] = { 0 };
    u32 *pinned[2] = { 0 };
    u32 inputs[TGPU_TEST_MAX_DEVICES] = { 0 };
    u32 outputs[TGPU_TEST_MAX_DEVICES] = { 0 };
    tgpuDeviceProp properties;
    tgpuMemPoolProps pool_properties = { 0 };
    tgpuMemPool_t pools[2] = { 0 };
    tgpuStream_t streams[2] = { 0 };
    tgpuGraph_t graphs[2] = { 0 };
    TgpuManagedRequest managed_info;
    u64 pool_threshold = 0;

    if (device_count == 1) {
        if (tgpuSetDevice(1) != tgpuErrorInvalidValue ||
            tgpuPeekAtLastError() != tgpuErrorInvalidValue ||
            tgpuGetLastError() != tgpuErrorInvalidValue ||
            tgpuPeekAtLastError() != tgpuSuccess) {
            return -1;
        }
        return 0;
    }
    if (device_count < 2 || device_count > TGPU_TEST_MAX_DEVICES) {
        return -2;
    }
    for (int device = 0; device < device_count; device++) {
        tgpuError_t status = tgpuGetDeviceProperties(&properties, device);
        u32 expected_bdf = ((u32)device + 1U) << 8;
        u64 expected_bar2 = ((u64)device + 4ULL) << 32;
        u32 expected_irq = 14U + (((u32)device + 1U) % 4U);

        inputs[device] = 101U * ((u32)device + 1U);

        if (status != tgpuSuccess ||
            properties.device_count != (u32)device_count ||
            properties.device != (u32)device ||
            properties.vram_size != 0x100000000ULL ||
            properties.pci_bdf != expected_bdf ||
            properties.bar2 != expected_bar2 ||
            properties.plic_irq != expected_irq) {
            printf("TGPU MULTIGPU PROPERTIES FAIL device=%d status=%d "
                   "count=%d ordinal=%d vram=%lx bdf=%x bar2=%lx irq=%d\n",
                   device, status, properties.device_count,
                   properties.device, properties.vram_size,
                   properties.pci_bdf, properties.bar2,
                   properties.plic_irq);
            return -3 - device;
        }
        status = tgpuSetDevice(device);
        if (status != tgpuSuccess) {
            printf("TGPU MULTIGPU SET FAIL device=%d status=%d\n",
                   device, status);
            return -3 - device;
        }
        status = tgpuMalloc(&pointers[device], sizeof(inputs[device]));
        if (status != tgpuSuccess) {
            printf("TGPU MULTIGPU MALLOC FAIL device=%d status=%d\n",
                   device, status);
            return -3 - device;
        }
        status = tgpuMalloc(&targets[device], sizeof(inputs[device]));
        if (status != tgpuSuccess) {
            return -19 - device;
        }
        status = tgpuMemcpyAsync(pointers[device], &inputs[device],
                                 sizeof(inputs[device]),
                                 tgpuMemcpyHostToDevice,
                                 TGPU_STREAM_DEFAULT);
        if (status != tgpuSuccess) {
            printf("TGPU MULTIGPU H2D FAIL device=%d status=%d\n",
                   device, status);
            return -3 - device;
        }
        status = tgpuMemcpyAsync(targets[device], pointers[device],
                                 sizeof(inputs[device]),
                                 tgpuMemcpyDeviceToDevice,
                                 TGPU_STREAM_DEFAULT);
        if (status != tgpuSuccess ||
            tgpuMemcpyAsync(pointers[device], pointers[device],
                            sizeof(inputs[device]),
                            tgpuMemcpyDeviceToDevice,
                            TGPU_STREAM_DEFAULT) != tgpuErrorInvalidValue) {
            printf("TGPU MULTIGPU D2D FAIL device=%d status=%d\n",
                   device, status);
            return -20 - device;
        }
    }
    for (int device = 1; device < device_count; device++) {
        if (pointers[device] != pointers[0]) {
            return -6;
        }
    }
    for (int device = device_count - 1; device >= 0; device--) {
        if (tgpuSetDevice(device) != tgpuSuccess ||
            tgpuDeviceSynchronize() != tgpuSuccess ||
            tgpuMemcpy(&outputs[device], pointers[device],
                       sizeof(outputs[device]), tgpuMemcpyDeviceToHost) !=
                tgpuSuccess || outputs[device] != inputs[device]) {
            return -7 - device;
        }
        outputs[device] = 0;
        if (tgpuMemcpy(&outputs[device], targets[device],
                       sizeof(outputs[device]), tgpuMemcpyDeviceToHost) !=
                tgpuSuccess || outputs[device] != inputs[device]) {
            return -21 - device;
        }
    }
    if (tgpuSetDevice(0) != tgpuSuccess) {
        return -10;
    }
    {
        TgpuTransport transport = { 0 };
        TgpuContext source_context = 0;
        TgpuContext target_context = 0;
        u64 completed = 0;
        int transfer_status = TGPU_ERROR_NOT_READY;

        if (tgpuGetCurrentContext(&source_context) != tgpuSuccess ||
            tgpuSetDevice(1) != tgpuSuccess ||
            tgpuGetCurrentContext(&target_context) != tgpuSuccess ||
            tgpuRuntimeTransportWindow(&transport, source_context,
                pointers[0], source_context, targets[1], sizeof(u32)) !=
                tgpuErrorInvalidValue ||
            transport.state != TGPU_TRANSPORT_DISCONNECTED ||
            tgpuRuntimeTransportWindow(&transport, source_context,
                pointers[0], target_context, targets[1], 2 * sizeof(u32)) !=
                tgpuErrorInvalidValue ||
            transport.state != TGPU_TRANSPORT_DISCONNECTED ||
            tgpuRuntimeTransportWindow(&transport, source_context,
                pointers[0], target_context, targets[1], sizeof(u32)) !=
                tgpuSuccess ||
            transport.state != TGPU_TRANSPORT_WINDOW_READY ||
            tgpuRuntimeTransportWindow(&transport, source_context,
                pointers[0], target_context, targets[1], sizeof(u32)) !=
                tgpuErrorResourceBusy ||
            transport.state != TGPU_TRANSPORT_WINDOW_READY ||
            tgpuTransportPost(&transport, 1, 0, 0) != TGPU_SUCCESS) {
            return -22;
        }
        TgpuTransportState pending = transport.state;
        u64 request_id = transport.request_id;
        if (tgpuRuntimeTransportWindow(&transport, source_context,
                pointers[0], target_context, targets[1], sizeof(u32)) !=
                tgpuErrorResourceBusy || transport.state != pending ||
            transport.request_id != request_id) {
            (void)tgpuTransportAbort(&transport);
            return -23;
        }
        for (u32 attempt = 0; attempt < 1000000U; attempt++) {
            transfer_status = tgpuTransportCompletion(&transport, &completed);
            if (transfer_status != TGPU_ERROR_NOT_READY) break;
        }
        if (transfer_status != TGPU_SUCCESS || completed != sizeof(u32) ||
            tgpuRuntimeTransportWindow(&transport, source_context,
                pointers[0], target_context, targets[1], sizeof(u32)) !=
                tgpuSuccess ||
            transport.state != TGPU_TRANSPORT_WINDOW_READY ||
            tgpuSetDevice(0) != tgpuSuccess) {
            return -24;
        }
        printf("TGPU RUNTIME TRANSPORT PASS active-preserved=1 "
               "bounds-context=1 complete-reused=1\n");
    }
    pool_properties.allocType = tgpuMemAllocationTypePinned;
    pool_properties.handleTypes = tgpuMemHandleTypeNone;
    pool_properties.location.type = tgpuMemLocationTypeDevice;
    for (int device = 0; device < 2; device++) {
        tgpuError_t status;

        pool_properties.location.id = device;
        status = tgpuSetDevice(device);
        if (status == tgpuSuccess) {
            status = tgpuMallocManaged(&managed[device],
                                       GPGPU_VM_PAGE_SIZE);
        }
        if (status == tgpuSuccess) {
            status = tgpuMallocHost((void **)&pinned[device], sizeof(u32));
        }
        if (status == tgpuSuccess) {
            status = tgpuMemPoolCreate(&pools[device], &pool_properties);
        }
        if (status == tgpuSuccess) {
            status = tgpuStreamCreate(&streams[device]);
        }
        if (status == tgpuSuccess) {
            status = tgpuStreamBeginCapture(streams[device],
                                            tgpuStreamCaptureModeGlobal);
        }
        if (status == tgpuSuccess) {
            *pinned[device] = inputs[device];
            status = tgpuMemcpyAsync(pointers[device], pinned[device],
                                     sizeof(inputs[device]),
                                     tgpuMemcpyHostToDevice,
                                     streams[device]);
        }
        if (status == tgpuSuccess) {
            status = tgpuStreamEndCapture(streams[device],
                                          &graphs[device]);
        }
        if (status != tgpuSuccess) {
            printf("TGPU MULTIGPU ISOLATION SETUP FAIL device=%d status=%d "
                   "managed=%lx pinned=%lx pool=%x stream=%x graph=%x\n",
                   device, status, (u64)managed[device],
                   (u64)pinned[device], pools[device], streams[device],
                   graphs[device]);
            return -15 - device;
        }
    }
    memset(&managed_info, 0, sizeof(managed_info));
    if (managed[0] == managed[1] || pinned[0] == pinned[1] ||
        pools[0] == pools[1] || streams[0] == streams[1] ||
        graphs[0] == graphs[1] ||
        tgpuRuntimeManagedGetInfo(managed[0], &managed_info) !=
            tgpuErrorInvalidValue ||
        tgpuMemPoolGetAttribute(pools[0],
            tgpuMemPoolAttrReleaseThreshold, &pool_threshold) !=
            tgpuErrorInvalidValue ||
        tgpuGraphDestroy(graphs[0]) != tgpuErrorInvalidValue ||
        tgpuStreamDestroy(streams[0]) != tgpuErrorInvalidValue ||
        tgpuFreeHost(pinned[0]) != tgpuErrorInvalidValue ||
        tgpuGraphDestroy(graphs[1]) != tgpuSuccess ||
        tgpuStreamDestroy(streams[1]) != tgpuSuccess ||
        tgpuMemPoolDestroy(pools[1]) != tgpuSuccess ||
        tgpuFreeHost(pinned[1]) != tgpuSuccess ||
        tgpuFree(managed[1]) != tgpuSuccess ||
        tgpuSetDevice(0) != tgpuSuccess) {
        return -17;
    }
    memset(&managed_info, 0, sizeof(managed_info));
    if (tgpuRuntimeManagedGetInfo(managed[0], &managed_info) != tgpuSuccess ||
        tgpuGraphDestroy(graphs[0]) != tgpuSuccess ||
        tgpuStreamDestroy(streams[0]) != tgpuSuccess ||
        tgpuMemPoolDestroy(pools[0]) != tgpuSuccess ||
        tgpuFreeHost(pinned[0]) != tgpuSuccess ||
        tgpuFree(managed[0]) != tgpuSuccess) {
        return -18;
    }
    for (int device = 0; device < device_count; device++) {
        if (tgpuSetDevice(device) != tgpuSuccess ||
            tgpuFree(targets[device]) != tgpuSuccess ||
            tgpuFree(pointers[device]) != tgpuSuccess) {
            return -11 - device;
        }
    }
    if (tgpuSetDevice(0) != tgpuSuccess) {
        return -14;
    }
    printf("TGPU MULTIGPU PASS count=%d switch=all-reverse-0 gpuva=%lx "
           "values=verified inflight=%d "
           "isolation=memory-fence-irq-managed-pool-graph\n",
           device_count, (u64)pointers[0], device_count);
    return 0;
}

static int run_cuda_facade_test(void)
{
    tgpuDeviceProp properties;
    tgpuStream_t stream0;
    tgpuStream_t stream1;
    tgpuEvent_t dependency;
    tgpuEvent_t timing_start;
    tgpuEvent_t timing_stop;
    tgpuEvent_t untimed;
    tgpuGraph_t graph;
    tgpuGraphExec_t graph_exec;
    tgpuGraph_t benchmark_graph;
    tgpuGraphExec_t benchmark_exec;
    tgpuMemPool_t default_pool;
    tgpuMemPool_t current_pool;
    tgpuMemPool_t custom_pool;
    tgpuMemPoolProps pool_properties;
    TgpuContext context;
    TgpuVaReservation reservation;
    TgpuMemory vm_memory;
    TgpuMemory managed_probe_memory;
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
    void *managed_args_device;
    u32 *managed_a;
    u32 *managed_b;
    u32 *managed_c;
    u32 *managed_c_base;
    u8 *pinned_source;
    TgpuFacadeVecAddArgs *graph_args;
    u32 *graph_output;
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
    u64 managed_probe_address = 0;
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
    u64 ordinary_submit_us = 0;
    u64 graph_submit_us = 0;
    TgpuManagedRequest managed_info;
    TgpuManagedRequest managed_lease_info;
    void *pool_pointer0;
    void *pool_pointer1;
    void *pool_pointer2;
    void *pool_graph_args;
    void *pool_imported;
    size_t pool_imported_size;
    u64 pool_reserved;
    u64 pool_reserved_high;
    u64 pool_used;
    u64 pool_used_high;
    u64 pool_threshold;
    u64 pool_attribute64;
    int pool_attribute;
    struct {
        int value;
        u32 canary;
    } pool_boolean;

    if (tgpuGetDeviceCount(&device_count) != tgpuSuccess ||
        device_count < 1 || device_count > TGPU_TEST_MAX_DEVICES) {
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
        !(properties.capabilities & TGPU_CAP_EVENT_TIMING) ||
        !(properties.capabilities & TGPU_CAP_GRAPH) ||
        !(properties.capabilities & TGPU_CAP_PRELOAD_IMPORT) ||
        !(properties.capabilities & TGPU_CAP_MANAGED_MEMORY) ||
        !(properties.capabilities & TGPU_CAP_MEMORY_POOLS)) {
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
        tgpuMalloc(&managed_args_device, sizeof(TgpuFacadeVecAddArgs)) !=
            tgpuSuccess ||
        tgpuMallocManaged(&managed_a, bytes) != tgpuSuccess ||
        tgpuMallocManaged(&managed_b, bytes) != tgpuSuccess ||
        tgpuMallocManaged(&managed_c_base, 2 * page) != tgpuSuccess ||
        tgpuMallocHost(&pinned_source,
                       CUDA_FACADE_HOST_PITCH * CUDA_FACADE_2D_HEIGHT) !=
            tgpuSuccess ||
        tgpuMallocHost(&graph_args, sizeof(*graph_args)) != tgpuSuccess ||
        tgpuMallocHost(&graph_output,
                       CUDA_FACADE_ELEMENTS * sizeof(*graph_output)) !=
            tgpuSuccess) {
        return -2;
    }
    managed_c = (u32 *)((u8 *)managed_c_base + page);
    if (tgpuManagedAlloc(context, &managed_probe_memory,
                         &managed_probe_address, page) != TGPU_SUCCESS) {
        return -175;
    }
    operation = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_MAP,
        .memory = managed_probe_memory,
        .permissions = TGPU_VM_READ | TGPU_VM_WRITE,
        .va = managed_probe_address,
        .size = page,
    };
    {
        TgpuVmFence rejected_fence = 0;
        TgpuMemoryRequest free_request = {
            .version = TGPU_UAPI_VERSION,
            .context = context,
            .memory = managed_probe_memory,
        };
        int bind_status = tgpuVmBind(context, &operation, 1, 0, 0,
                                     &rejected_fence);
        int free_status = sys_gpu(TGPU_OP_MEMORY_FREE, &free_request,
                                  sizeof(free_request));

        if (bind_status != TGPU_ERROR_NOT_SUPPORTED ||
            free_status != TGPU_SUCCESS) {
            return -176;
        }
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
        graph_output[index] = 0xdeadbeefU;
        managed_a[index] = index;
        managed_b[index] = CUDA_FACADE_ELEMENTS - index;
        managed_c[index] = 0;
    }
    managed_c_base[0] = 0x5a5a5a5aU;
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
    *graph_args = args1;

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
    {
        TgpuFacadeVecAddArgs managed_args = {
            .a = (u32)(u64)managed_a,
            .b = (u32)(u64)managed_b,
            .c = (u32)(u64)managed_c,
        };

        if (tgpuMemcpy(managed_args_device, &managed_args,
                       sizeof(managed_args), tgpuMemcpyHostToDevice) !=
                tgpuSuccess ||
            tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, managed_args_device,
                                 TGPU_GRID(1, 1, 1),
                                 TGPU_BLOCK(CUDA_FACADE_ELEMENTS, 1, 1),
                                 0, stream0) != tgpuSuccess ||
            tgpuStreamSynchronize(stream0) != tgpuSuccess) {
            return -170;
        }
        if (tgpuRuntimeManagedGetInfo(managed_c_base,
                                      &managed_lease_info) != tgpuSuccess ||
            managed_lease_info.h2d_migrations != 1 ||
            managed_lease_info.d2h_migrations != 0 ||
            managed_lease_info.cpu_faults != 0 ||
            managed_c_base[0] != 0x5a5a5a5aU ||
            tgpuRuntimeManagedGetInfo(managed_c_base,
                                      &managed_lease_info) != tgpuSuccess ||
            managed_lease_info.d2h_migrations != 0 ||
            managed_lease_info.cpu_faults != 1) {
            return -174;
        }
        for (u32 index = 0; index < CUDA_FACADE_ELEMENTS; index++) {
            if (managed_c[index] != CUDA_FACADE_ELEMENTS) {
                return -171;
            }
        }
        if (tgpuRuntimeManagedGetInfo(managed_c_base, &managed_info) !=
                tgpuSuccess ||
            !managed_info.gpu_faults || !managed_info.cpu_faults ||
            !managed_info.h2d_migrations || !managed_info.d2h_migrations ||
            !managed_info.resumes || managed_info.poisoned_blocks) {
            return -172;
        }
        managed_a[0] = 100;
        managed_c[0] = 0;
        if (tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, managed_args_device,
                                 TGPU_GRID(1, 1, 1),
                                 TGPU_BLOCK(CUDA_FACADE_ELEMENTS, 1, 1),
                                 0, stream0) != tgpuSuccess ||
            tgpuStreamSynchronize(stream0) != tgpuSuccess ||
            managed_c[0] != 132 ||
            tgpuRuntimeManagedGetInfo(managed_c_base, &managed_info) !=
                tgpuSuccess || managed_info.gpu_faults < 2 ||
            managed_info.cpu_faults < 2 ||
            tgpuMemcpy(managed_c, c0, bytes, tgpuMemcpyHostToDevice) !=
                tgpuErrorInvalidValue ||
            tgpuHostRegister(managed_c, bytes, tgpuHostRegisterDefault) !=
                tgpuErrorNotSupported ||
            tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, managed_args_device,
                                 TGPU_GRID(1, 1, 1), TGPU_BLOCK(1, 1, 1),
                                 GPGPU_FAST_KERNEL_MAGIC, stream0) !=
                tgpuErrorNotSupported) {
            return -173;
        }
        (void)tgpuGetLastError();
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
    /* Capture builds A->B and A->C->D across two streams.  No operation is
     * submitted until graph launch; graph_exec remains valid after the graph
     * template is destroyed and can be launched repeatedly. */
    if (tgpuStreamBeginCapture(stream0,
                               tgpuStreamCaptureModeGlobal) != tgpuSuccess ||
        tgpuMemcpyAsync(args1_device, graph_args, sizeof(*graph_args),
                        tgpuMemcpyHostToDevice, stream0) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, args0_device,
                             TGPU_GRID(1, 1, 1),
                             TGPU_BLOCK(CUDA_FACADE_ELEMENTS, 1, 1),
                             0, stream0) != tgpuSuccess ||
        tgpuEventRecord(dependency, stream0) != tgpuSuccess ||
        tgpuStreamWaitEvent(stream1, dependency, 0) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, args1_device,
                             TGPU_GRID(1, 1, 1),
                             TGPU_BLOCK(CUDA_FACADE_ELEMENTS, 1, 1),
                             0, stream1) != tgpuSuccess ||
        tgpuEventRecord(timing_stop, stream1) != tgpuSuccess ||
        tgpuStreamWaitEvent(stream0, timing_stop, 0) != tgpuSuccess ||
        tgpuMemcpyAsync(graph_output, c1_device,
                        CUDA_FACADE_ELEMENTS * sizeof(*graph_output),
                        tgpuMemcpyDeviceToHost, stream0) != tgpuSuccess ||
        tgpuStreamEndCapture(stream0, &graph) != tgpuSuccess) {
        return -151;
    }
    if (graph_output[0] != 0xdeadbeefU ||
        tgpuGraphInstantiate(&graph_exec, graph, NULL, NULL, 0) !=
            tgpuSuccess ||
        tgpuGraphDestroy(graph) != tgpuSuccess ||
        tgpuGraphLaunch(graph_exec, stream0) != tgpuSuccess ||
        tgpuGraphLaunch(graph_exec, stream0) != tgpuSuccess ||
        tgpuStreamSynchronize(stream0) != tgpuSuccess) {
        return -152;
    }
    for (u32 index = 0; index < CUDA_FACADE_ELEMENTS; index++) {
        if (graph_output[index] != CUDA_FACADE_ELEMENTS) {
            return -153;
        }
    }
    if (tgpuFree(managed_a) != tgpuErrorResourceBusy ||
        tgpuGraphExecDestroy(graph_exec) != tgpuSuccess ||
        tgpuGraphLaunch(graph_exec, stream0) != tgpuErrorInvalidValue ||
        tgpuFreeHost(graph_output) != tgpuSuccess ||
        tgpuFreeHost(graph_args) != tgpuSuccess) {
        return -154;
    }
    (void)tgpuGetLastError();
    /* A secondary capture stream must rejoin the origin.  Also preserve the
     * first capture error instead of replacing it with a generic empty-graph
     * error when an unsupported pageable host copy is the first operation. */
    graph = 0;
    if (tgpuStreamBeginCapture(stream0,
                               tgpuStreamCaptureModeGlobal) != tgpuSuccess ||
        tgpuEventRecord(dependency, stream0) != tgpuSuccess ||
        tgpuStreamWaitEvent(stream1, dependency, 0) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, args1_device,
                             TGPU_GRID(1, 1, 1),
                             TGPU_BLOCK(CUDA_FACADE_ELEMENTS, 1, 1),
                             0, stream1) != tgpuSuccess ||
        tgpuStreamEndCapture(stream0, &graph) != tgpuErrorInvalidValue ||
        graph != 0) {
        return -155;
    }
    graph = 0;
    if (tgpuStreamBeginCapture(stream0,
                               tgpuStreamCaptureModeGlobal) != tgpuSuccess ||
        tgpuMemcpyAsync(args1_device, &args1, sizeof(args1),
                        tgpuMemcpyHostToDevice, stream0) !=
            tgpuErrorNotSupported ||
        tgpuStreamEndCapture(stream0, &graph) != tgpuErrorNotSupported ||
        graph != 0 ||
        tgpuStreamBeginCapture(tgpuStreamDefault,
                               tgpuStreamCaptureModeGlobal) !=
            tgpuErrorInvalidValue) {
        return -156;
    }
    /* Use identical EVENT_RECORD descriptors to isolate recurring host-side
     * submission cost.  Synchronize outside each measured window so both
     * paths execute the same device work, while the timer covers only twelve
     * ordinary API submissions versus one GraphLaunch API submission. */
    benchmark_graph = 0;
    if (tgpuStreamBeginCapture(stream0,
                               tgpuStreamCaptureModeGlobal) != tgpuSuccess) {
        return -157;
    }
    for (u32 node = 0; node < TGPU_GRAPH_BENCH_NODES; node++) {
        if (tgpuEventRecord(dependency, stream0) != tgpuSuccess) {
            return -158;
        }
    }
    if (tgpuStreamEndCapture(stream0, &benchmark_graph) != tgpuSuccess ||
        tgpuGraphInstantiate(&benchmark_exec, benchmark_graph,
                             NULL, NULL, 0) != tgpuSuccess ||
        tgpuGraphDestroy(benchmark_graph) != tgpuSuccess) {
        return -159;
    }
    for (u32 round = 0; round < TGPU_GRAPH_BENCH_ROUNDS; round++) {
        u64 start;

        if (tgpuStreamSynchronize(stream0) != tgpuSuccess) {
            return -160;
        }
        start = sys_gettime();
        for (u32 node = 0; node < TGPU_GRAPH_BENCH_NODES; node++) {
            if (tgpuEventRecord(dependency, stream0) != tgpuSuccess) {
                return -161;
            }
        }
        ordinary_submit_us += sys_gettime() - start;
    }
    if (tgpuStreamSynchronize(stream0) != tgpuSuccess) {
        return -162;
    }
    for (u32 round = 0; round < TGPU_GRAPH_BENCH_ROUNDS; round++) {
        u64 start;

        start = sys_gettime();
        if (tgpuGraphLaunch(benchmark_exec, stream0) != tgpuSuccess) {
            return -163;
        }
        graph_submit_us += sys_gettime() - start;
        if (tgpuStreamSynchronize(stream0) != tgpuSuccess) {
            return -164;
        }
    }
    if (tgpuGraphExecDestroy(benchmark_exec) != tgpuSuccess ||
        !ordinary_submit_us || !graph_submit_us) {
        return -165;
    }
    /* CUDA 12.6-style stream-ordered allocator coverage.  One pool block is
     * one permanently mapped 64 KiB BO; pointer equality therefore proves
     * reuse without a VM_BIND/PTE rebuild. */
    memset(&pool_properties, 0, sizeof(pool_properties));
    pool_properties.allocType = tgpuMemAllocationTypePinned;
    pool_properties.handleTypes = tgpuMemHandleTypeNone;
    pool_properties.location.type = tgpuMemLocationTypeDevice;
    pool_properties.location.id = 0;
    pool_threshold = ~(u64)0;
    if (tgpuDeviceGetDefaultMemPool(&default_pool, 0) != tgpuSuccess ||
        tgpuDeviceGetMemPool(&current_pool, 0) != tgpuSuccess ||
        current_pool != default_pool ||
        tgpuMemPoolDestroy(default_pool) != tgpuErrorInvalidValue ||
        tgpuMemPoolCreate(&custom_pool, &pool_properties) != tgpuSuccess ||
        tgpuDeviceSetMemPool(0, custom_pool) != tgpuSuccess ||
        tgpuDeviceGetMemPool(&current_pool, 0) != tgpuSuccess ||
        current_pool != custom_pool ||
        tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolAttrReleaseThreshold, &pool_threshold) !=
            tgpuSuccess) {
        return -180;
    }
    pool_attribute = -1;
    pool_boolean.value = 1;
    pool_boolean.canary = 0xfeedfaceU;
    pool_attribute64 = (1ULL << 40) | 0x1234ULL;
    if (tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolReuseFollowEventDependencies,
            &pool_boolean.value) != tgpuSuccess ||
        pool_boolean.canary != 0xfeedfaceU ||
        tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolAttrReleaseThreshold,
            &pool_attribute64) != tgpuSuccess) {
        return -190;
    }
    pool_boolean.value = -1;
    if (tgpuMemPoolGetAttribute(custom_pool,
            tgpuMemPoolReuseFollowEventDependencies,
            &pool_boolean.value) != tgpuSuccess ||
        pool_boolean.value != 1 ||
        pool_boolean.canary != 0xfeedfaceU ||
        tgpuMemPoolGetAttribute(custom_pool,
            tgpuMemPoolAttrReleaseThreshold,
            &pool_threshold) != tgpuSuccess ||
        pool_threshold != pool_attribute64 ||
        tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolAttrReservedMemCurrent, (const void *)1) !=
            tgpuErrorInvalidValue ||
        tgpuMemPoolSetAttribute(custom_pool, (tgpuMemPoolAttr)0x7fffffff,
            (const void *)1) != tgpuErrorInvalidValue) {
        return -191;
    }
    pool_attribute64 = 0x1122334455667788ULL;
    if (tgpuMemPoolGetAttribute(custom_pool,
            (tgpuMemPoolAttr)0x7fffffff, &pool_attribute64) !=
            tgpuErrorInvalidValue ||
        pool_attribute64 != 0x1122334455667788ULL ||
        tgpuMemPoolGetAttribute((tgpuMemPool_t)0xffffffffU,
            tgpuMemPoolAttrReleaseThreshold, &pool_attribute64) !=
            tgpuErrorInvalidValue ||
        pool_attribute64 != 0x1122334455667788ULL) {
        return -192;
    }
    pool_threshold = ~(u64)0;
    pool_pointer0 = (void *)1;
    if (tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolAttrReleaseThreshold, &pool_threshold) !=
            tgpuSuccess ||
        tgpuMallocAsync(&pool_pointer0, 0, stream0) != tgpuSuccess ||
        pool_pointer0 != NULL ||
        tgpuFreeAsync(NULL, stream0) != tgpuSuccess) {
        return -193;
    }
    pool_pointer0 = (void *)1;
    if (tgpuMallocAsync(&pool_pointer0, 0,
                        (tgpuStream_t)0xffffffffU) !=
            tgpuErrorInvalidValue || pool_pointer0 != NULL) {
        return -194;
    }
    pool_pointer0 = (void *)1;
    if (
        tgpuMallocFromPoolAsync(&pool_pointer0, 0, 0, stream0) !=
            tgpuErrorInvalidValue || pool_pointer0 != NULL ||
        tgpuMallocFromPoolAsync(&pool_pointer0, 0, custom_pool,
                                stream0) != tgpuSuccess ||
        pool_pointer0 != NULL ||
        tgpuFreeAsync(NULL, (tgpuStream_t)0xffffffffU) !=
            tgpuErrorInvalidValue) {
        return -194;
    }
    if (tgpuFreeAsync(managed_a, stream0) != tgpuErrorNotSupported ||
        tgpuImportPreloaded(tgpuPreloadedSincos, &pool_imported,
                            &pool_imported_size) != tgpuSuccess ||
        !pool_imported_size ||
        tgpuFreeAsync(pool_imported, stream0) != tgpuErrorNotSupported ||
        tgpuFree(pool_imported) != tgpuSuccess) {
        return -195;
    }
    if (tgpuMallocAsync(&pool_pointer0, 4096, stream0) != tgpuSuccess ||
        tgpuFreeAsync(pool_pointer0, stream0) != tgpuSuccess ||
        tgpuMallocAsync(&pool_pointer1, 2048, stream0) != tgpuSuccess ||
        pool_pointer1 != pool_pointer0 ||
        tgpuMemPoolGetAttribute(custom_pool,
            tgpuMemPoolAttrReservedMemCurrent, &pool_reserved) !=
            tgpuSuccess || pool_reserved != page ||
        tgpuMemPoolGetAttribute(custom_pool,
            tgpuMemPoolAttrUsedMemCurrent, &pool_used) != tgpuSuccess ||
        pool_used != page) {
        return -181;
    }
    if (tgpuFreeAsync(pool_pointer1, stream0) != tgpuSuccess ||
        tgpuEventRecord(dependency, stream0) != tgpuSuccess ||
        tgpuStreamWaitEvent(stream1, dependency, 0) != tgpuSuccess ||
        tgpuMallocFromPoolAsync(&pool_pointer2, 1024, custom_pool,
                                stream1) != tgpuSuccess ||
        pool_pointer2 != pool_pointer0 ||
        tgpuFreeAsync(pool_pointer2, stream1) != tgpuSuccess) {
        return -182;
    }
    pool_threshold = 0;
    if (tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolAttrReleaseThreshold, &pool_threshold) !=
            tgpuSuccess ||
        tgpuStreamSynchronize(stream1) != tgpuSuccess ||
        tgpuMemPoolGetAttribute(custom_pool,
            tgpuMemPoolAttrReservedMemCurrent, &pool_reserved) !=
            tgpuSuccess || pool_reserved) {
        return -183;
    }
    pool_threshold = ~(u64)0;
    pool_attribute = 0;
    if (tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolAttrReleaseThreshold, &pool_threshold) !=
            tgpuSuccess ||
        tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolReuseFollowEventDependencies,
            &pool_attribute) != tgpuSuccess ||
        tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolReuseAllowOpportunistic,
            &pool_attribute) != tgpuSuccess ||
        tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolReuseAllowInternalDependencies,
            &pool_attribute) != tgpuSuccess ||
        tgpuMallocFromPoolAsync(&pool_pointer0, 4096, custom_pool,
                                stream0) != tgpuSuccess ||
        tgpuFreeAsync(pool_pointer0, stream0) != tgpuSuccess ||
        tgpuMallocFromPoolAsync(&pool_pointer1, 4096, custom_pool,
                                stream1) != tgpuSuccess ||
        pool_pointer1 == pool_pointer0 ||
        tgpuFreeAsync(pool_pointer1, stream1) != tgpuSuccess ||
        tgpuStreamSynchronize(stream0) != tgpuSuccess ||
        tgpuStreamSynchronize(stream1) != tgpuSuccess ||
        tgpuMallocFromPoolAsync(&pool_pointer2, 4096, custom_pool,
                                stream1) != tgpuSuccess ||
        (pool_pointer2 != pool_pointer0 &&
         pool_pointer2 != pool_pointer1) ||
        tgpuFreeAsync(pool_pointer2, stream1) != tgpuSuccess ||
        tgpuStreamSynchronize(stream1) != tgpuSuccess) {
        return -184;
    }
    if (tgpuMemPoolGetAttribute(custom_pool,
            tgpuMemPoolAttrReservedMemHigh, &pool_reserved_high) !=
            tgpuSuccess || pool_reserved_high < 2 * page ||
        tgpuMemPoolGetAttribute(custom_pool,
            tgpuMemPoolAttrUsedMemHigh, &pool_used_high) != tgpuSuccess ||
        pool_used_high < page) {
        return -185;
    }
    pool_threshold = 0;
    if (tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolAttrReservedMemHigh, &pool_threshold) !=
            tgpuSuccess ||
        tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolAttrUsedMemHigh, &pool_threshold) != tgpuSuccess ||
        tgpuMemPoolSetAttribute(custom_pool,
            tgpuMemPoolAttrReleaseThreshold, &pool_threshold) !=
            tgpuSuccess || tgpuDeviceSynchronize() != tgpuSuccess ||
        tgpuMemPoolGetAttribute(custom_pool,
            tgpuMemPoolAttrReservedMemCurrent, &pool_reserved) !=
            tgpuSuccess || pool_reserved ||
        tgpuMemPoolGetAttribute(custom_pool,
            tgpuMemPoolAttrUsedMemCurrent, &pool_used) != tgpuSuccess ||
        pool_used) {
        return -186;
    }
    /* Pool memory is ordinary graph input once allocated; the GraphExec owns
     * a reference and FreeAsync must remain busy until that reference drops. */
    if (tgpuMallocFromPoolAsync(&pool_graph_args, sizeof(args0),
                                custom_pool, stream0) != tgpuSuccess ||
        tgpuMemcpy(pool_graph_args, &args0, sizeof(args0),
                   tgpuMemcpyHostToDevice) != tgpuSuccess ||
        tgpuStreamBeginCapture(stream0,
            tgpuStreamCaptureModeGlobal) != tgpuSuccess ||
        tgpuLaunchKernelById(GPU_KERNEL_VEC_ADD, pool_graph_args,
            TGPU_GRID(1, 1, 1), TGPU_BLOCK(32, 1, 1), 0,
            stream0) != tgpuSuccess ||
        tgpuStreamEndCapture(stream0, &graph) != tgpuSuccess ||
        tgpuGraphInstantiate(&graph_exec, graph, NULL, NULL, 0) !=
            tgpuSuccess || tgpuGraphDestroy(graph) != tgpuSuccess ||
        tgpuFreeAsync(pool_graph_args, stream0) !=
            tgpuErrorResourceBusy ||
        tgpuGraphExecDestroy(graph_exec) != tgpuSuccess ||
        tgpuFreeAsync(pool_graph_args, stream0) != tgpuSuccess ||
        tgpuStreamSynchronize(stream0) != tgpuSuccess) {
        return -187;
    }
    graph = 0;
    pool_pointer0 = (void *)1;
    if (tgpuStreamBeginCapture(stream0,
            tgpuStreamCaptureModeGlobal) != tgpuSuccess ||
        tgpuMallocAsync(&pool_pointer0, 0, stream0) !=
            tgpuErrorNotSupported || pool_pointer0 != NULL ||
        tgpuStreamEndCapture(stream0, &graph) !=
            tgpuErrorNotSupported || graph != 0) {
        return -188;
    }
    graph = 0;
    if (tgpuStreamBeginCapture(stream0,
            tgpuStreamCaptureModeGlobal) != tgpuSuccess ||
        tgpuFreeAsync(NULL, stream0) != tgpuErrorNotSupported ||
        tgpuStreamEndCapture(stream0, &graph) !=
            tgpuErrorNotSupported || graph != 0) {
        return -196;
    }
    if (tgpuMallocFromPoolAsync(&pool_pointer0, 4096, custom_pool,
                                stream0) != tgpuSuccess ||
        tgpuMemPoolDestroy(custom_pool) != tgpuSuccess ||
        tgpuMemPoolGetAttribute(custom_pool,
            tgpuMemPoolAttrUsedMemCurrent, &pool_used) !=
            tgpuErrorInvalidValue ||
        tgpuDeviceGetMemPool(&current_pool, 0) != tgpuSuccess ||
        current_pool != default_pool ||
        tgpuFreeAsync(pool_pointer0, stream0) != tgpuSuccess ||
        tgpuStreamSynchronize(stream0) != tgpuSuccess) {
        return -189;
    }
    printf("TGPU MEMPOOL PASS default=%x custom=%x same_stream=1 "
           "event_reuse=1 policy_split=1 reserved_high=%ld "
           "used_high=%ld capture_reject=1 graph_busy=1 zero_noop=1 "
           "attr_validation=1 unsupported_free=1\n",
           default_pool, custom_pool, (long)pool_reserved_high,
           (long)pool_used_high);
    (void)tgpuGetLastError();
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
        tgpuFree(managed_args_device) != tgpuSuccess ||
        tgpuFree(managed_c_base) != tgpuSuccess ||
        tgpuFree(managed_b) != tgpuSuccess ||
        tgpuFree(managed_a) != tgpuSuccess ||
        tgpuFree(args1_device) != tgpuSuccess ||
        tgpuFree(args0_device) != tgpuSuccess ||
        tgpuFree(c1_device) != tgpuSuccess ||
        tgpuFree(c0_device) != tgpuSuccess ||
        tgpuFree(b_device) != tgpuSuccess ||
        tgpuFree(a_device) != tgpuSuccess) {
        return -10;
    }

    int multigpu_status = run_multigpu_test(device_count);
    if (multigpu_status != 0) {
        printf("TGPU MULTIGPU FAIL status=%d device_count=%d\n",
               multigpu_status, device_count);
        return -11;
    }

    printf("TGPU CUDA FACADE PASS uapi=%d streams=%d vm_fence=%lx "
           "generation=%d async_bytes=%d async_query=%d 2d=%dx%d "
           "grid=%dx%dx%d block=%dx%dx%d event_ms_bits=%x graph=6x2 "
           "value=%d managed_faults=%ld/%ld migrations=%ld/%ld\n",
           TGPU_UAPI_VERSION, sync_info.stream_fence_count,
           sync_info.vm_fence, sync_info.reset_generation,
           (int)(2 * sizeof(args0) + 2 * bytes), async_query,
           CUDA_FACADE_2D_WIDTH, CUDA_FACADE_2D_HEIGHT,
           1, 1, 1, CUDA_FACADE_ELEMENTS, 1, 1, elapsed_bits, c0[0],
           (long)managed_info.gpu_faults,
           (long)managed_info.cpu_faults,
           (long)managed_info.h2d_migrations,
           (long)managed_info.d2h_migrations);
    printf("TGPU GRAPH PERF rounds=%d nodes=%d ordinary_submit_us=%ld "
           "graph_submit_us=%ld submit_speedup_milli=%ld\n",
           TGPU_GRAPH_BENCH_ROUNDS, TGPU_GRAPH_BENCH_NODES,
           (long)ordinary_submit_us, (long)graph_submit_us,
           (long)(ordinary_submit_us * 1000ULL / graph_submit_us));
    return 0;
}

int main(void)
{
    int status = run_context_test();

    if (status == 0) {
        status = run_dual_engine_workload();
    }
    if (status == 0) {
        status = run_cuda_facade_test();
    }

    if (status != 0) {
        printf("TGPU CUDA FACADE FAIL status=%d error=%s\n",
               status, tgpuGetErrorName(tgpuPeekAtLastError()));
    }
    sys_boot_gate_complete(BOOT_GATE_CUDA, status == 0);
    sys_exit(status);
}
