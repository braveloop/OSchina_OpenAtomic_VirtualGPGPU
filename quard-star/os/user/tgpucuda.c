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
    tgpuGraph_t graph;
    tgpuGraphExec_t graph_exec;
    tgpuGraph_t benchmark_graph;
    tgpuGraphExec_t benchmark_exec;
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
        !(properties.capabilities & TGPU_CAP_EVENT_TIMING) ||
        !(properties.capabilities & TGPU_CAP_GRAPH) ||
        !(properties.capabilities & TGPU_CAP_PRELOAD_IMPORT) ||
        !(properties.capabilities & TGPU_CAP_MANAGED_MEMORY)) {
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

    if (tgpuSetDevice(1) != tgpuErrorInvalidValue ||
        tgpuPeekAtLastError() != tgpuErrorInvalidValue ||
        tgpuGetLastError() != tgpuErrorInvalidValue ||
        tgpuPeekAtLastError() != tgpuSuccess) {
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
    sys_boot_gate_complete();
    return 0;
}

int main(void)
{
    int status = run_cuda_facade_test();

    if (status != 0) {
        printf("TGPU CUDA FACADE FAIL status=%d error=%s\n",
               status, tgpuGetErrorName(tgpuPeekAtLastError()));
    }
    sys_exit(status);
}
