#include <rvos/gpu_runtime.h>
#include <rvos/gpu_kernels.h>
#include <rvos/syscall.h>
#include <rvos/string.h>

#define VECTOR_COUNT 32U
#define TRANSPORT_BOUNDARY_BYTES (65536U + 1U)
static u8 transport_source_data[TRANSPORT_BOUNDARY_BYTES];
static u8 transport_target_data[TRANSPORT_BOUNDARY_BYTES];

static int transport_data_equal(void)
{
    for (u32 index = 0; index < TRANSPORT_BOUNDARY_BYTES; index++) {
        if (transport_source_data[index] != transport_target_data[index]) {
            return 0;
        }
    }
    return 1;
}

static int transport_wait(TgpuTransport *transport, u64 expected)
{
    u64 completed = 0;
    int status = TGPU_ERROR_NOT_READY;

    for (u32 attempt = 0; attempt < 1000000U; attempt++) {
        status = tgpuTransportCompletion(transport, &completed);
        if (status != TGPU_ERROR_NOT_READY) {
            break;
        }
    }
    return status == TGPU_SUCCESS && completed == expected ? 0 : -1;
}

typedef struct {
    u32 a;
    u32 b;
    u32 c;
} VecAddArgs;

static int run_vm_bind_test(TgpuContext context)
{
    const u64 page = 64ULL * 1024;
    TgpuVaReservation reservation, overlap, reused;
    TgpuMemory memory;
    TgpuVmFence fence1, fence2, fence3, fence4, fence5;
    TgpuVmStats stats;
    TgpuVmBindOp operations[2];
    const u32 grid[3] = { 1, 1, 1 };
    const u32 block[3] = { 1, 1, 1 };
    u64 address = 0;
    u64 fixed;

    if (tgpuVaReserve(context, &reservation, &address, 4 * page, page, 0) !=
            TGPU_SUCCESS ||
        tgpuMemCreate(context, &memory, 4 * page) != TGPU_SUCCESS) {
        return -10;
    }
    fixed = address;
    if (tgpuVaReserve(context, &overlap, &fixed, page, page,
                      TGPU_VA_FIXED) != TGPU_ERROR_BUSY) {
        return -11;
    }
    fixed = page;
    if (tgpuVaReserve(context, &overlap, &fixed, page, page,
                      TGPU_VA_FIXED) != TGPU_ERROR_INVALID) {
        return -19;
    }

    memset(operations, 0, sizeof(operations));
    operations[0] = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_MAP,
        .memory = memory,
        .permissions = TGPU_VM_READ | TGPU_VM_WRITE,
        .va = address,
        .size = 4 * page,
    };
    operations[1] = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_PROTECT,
        .permissions = TGPU_VM_READ,
        .va = address + page,
        .size = 2 * page,
    };
    if (tgpuVmBind(context, operations, 2, TGPU_VM_BIND_ASYNC, 0,
                   &fence1) != TGPU_SUCCESS ||
        tgpuVmBindWait(context, fence1) != TGPU_SUCCESS ||
        tgpuVmGetStats(context, &stats) != TGPU_SUCCESS ||
        stats.vma_count != 3 || stats.bo_count != 1 ||
        stats.page_table_publishes != 1 || stats.range_invalidates != 1) {
        return -12;
    }

    operations[0] = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_MAP,
        .memory = memory,
        .permissions = TGPU_VM_READ,
        .va = address + 4 * page,
        .size = page,
    };
    if (tgpuVmBind(context, operations, 1, TGPU_VM_BIND_ASYNC, fence1,
                   &fence2) != TGPU_ERROR_INVALID ||
        tgpuVmGetStats(context, &stats) != TGPU_SUCCESS ||
        stats.bind_submitted != 1 || stats.page_table_publishes != 1 ||
        stats.range_invalidates != 1) {
        return -20;
    }

    /* Operation 2 conflicts.  Operation 1 only mutates the shadow tree, so
     * rejection must leave both metadata and PTE publication counters intact. */
    operations[0] = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_PROTECT,
        .permissions = TGPU_VM_READ,
        .va = address,
        .size = page,
    };
    operations[1] = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_MAP,
        .memory = memory,
        .permissions = TGPU_VM_READ,
        .va = address,
        .size = page,
    };
    if (tgpuVmBind(context, operations, 2, TGPU_VM_BIND_ASYNC, fence1,
                   &fence2) != TGPU_ERROR_BUSY ||
        tgpuVmGetStats(context, &stats) != TGPU_SUCCESS ||
        stats.bind_submitted != 1 || stats.page_table_publishes != 1) {
        return -13;
    }

    operations[0] = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_UNMAP,
        .va = address + page,
        .size = 2 * page,
    };
    if (tgpuVmBind(context, operations, 1, TGPU_VM_BIND_ASYNC, fence1,
                   &fence2) != TGPU_SUCCESS ||
        tgpuVmBindWait(context, fence2) != TGPU_SUCCESS ||
        tgpuMemDestroy(context, memory) != TGPU_ERROR_BUSY) {
        return -14;
    }

    operations[0] = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_MAP,
        .memory = memory,
        .permissions = TGPU_VM_READ | TGPU_VM_WRITE,
        .va = address + page,
        .size = 2 * page,
        .memory_offset = page,
    };
    if (tgpuVmBind(context, operations, 1, TGPU_VM_BIND_ASYNC, fence2,
                   &fence3) != TGPU_SUCCESS ||
        tgpuVmBindWait(context, fence3) != TGPU_SUCCESS ||
        tgpuVmGetStats(context, &stats) != TGPU_SUCCESS ||
        stats.vma_count != 1) {
        return -15;
    }

    operations[0] = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_PROTECT,
        .permissions = TGPU_VM_READ,
        .va = address + 2 * page,
        .size = page,
    };
    if (tgpuVmBind(context, operations, 1, TGPU_VM_BIND_ASYNC, fence3,
                   &fence4) != TGPU_SUCCESS ||
        /* The launch UAPI has no input-fence field.  It must therefore
         * reject execution until userspace explicitly consumes fence4. */
        tgpuLaunchKernel(context, TGPU_STREAM_DEFAULT,
                         GPU_KERNEL_VEC_ADD, memory, 0,
                         grid, block, 0) != TGPU_ERROR_NOT_READY ||
        tgpuVmBindWait(context, fence4) != TGPU_SUCCESS) {
        return -16;
    }

    operations[0] = (TgpuVmBindOp) {
        .opcode = TGPU_VM_BIND_UNMAP,
        .va = address,
        .size = 4 * page,
    };
    if (tgpuVmBind(context, operations, 1, TGPU_VM_BIND_ASYNC, fence4,
                   &fence5) != TGPU_SUCCESS ||
        tgpuVmBindWait(context, fence5) != TGPU_SUCCESS ||
        tgpuMemDestroy(context, memory) != TGPU_SUCCESS ||
        tgpuMemDestroy(context, memory) != TGPU_ERROR_INVALID ||
        tgpuVaFree(context, reservation) != TGPU_SUCCESS ||
        tgpuVaFree(context, reservation) != TGPU_ERROR_INVALID) {
        return -17;
    }

    fixed = address;
    if (tgpuVaReserve(context, &reused, &fixed, page, page,
                      TGPU_VA_FIXED) != TGPU_SUCCESS || fixed != address ||
        tgpuVaFree(context, reused) != TGPU_SUCCESS ||
        tgpuVmGetStats(context, &stats) != TGPU_SUCCESS ||
        stats.vma_count || stats.bo_count || stats.pending_binds ||
        stats.bind_submitted != 5 || stats.bind_completed != 5 ||
        stats.page_table_publishes != 5 || stats.range_invalidates != 5) {
        return -18;
    }
    printf("GPU VM_BIND PASS batches=%lx publishes=%lx range_inv=%lx "
           "pt_pages=%d reuse=%lx\n", stats.bind_completed,
           stats.page_table_publishes, stats.range_invalidates,
           stats.page_table_pages, address);
    return 0;
}

static int run_umd_test(void)
{
    TgpuDeviceProperties properties;
    TgpuContext context;
    TgpuStream stream;
    TgpuStream waiting_stream;
    TgpuEvent event;
    TgpuEvent timing_start;
    TgpuMemory a_memory;
    TgpuMemory b_memory;
    TgpuMemory c_memory;
    TgpuMemory args_memory;
    TgpuMemory pool_memory;
    TgpuMemory reused_pool_memory;
    TgpuMemPool default_pool;
    TgpuMemPool current_pool;
    TgpuMemPool custom_pool;
    u64 a_pointer;
    u64 b_pointer;
    u64 c_pointer;
    u64 args_pointer;
    u64 pool_pointer;
    u64 reused_pool_pointer;
    TgpuMemory zero_memory;
    u64 zero_pointer;
    u32 a[VECTOR_COUNT];
    u32 b[VECTOR_COUNT];
    u32 c[VECTOR_COUNT];
    u32 pool_boundary_probe[2] = { 0x12345678U, 0x9abcdef0U };
    const u32 grid[3] = { 1, 1, 1 };
    const u32 block[3] = { VECTOR_COUNT, 1, 1 };
    VecAddArgs args;
    int query;
    u32 stream_flags;
    int stream_priority;
    int least_priority;
    int greatest_priority;
    u64 elapsed_ns;

    if (sys_gpu(TGPU_OP_DEVICE_GET, (void *)0x200000,
                sizeof(properties)) != TGPU_ERROR_INVALID ||
        tgpuInit() != TGPU_SUCCESS ||
        tgpuGetDeviceProperties(&properties) != TGPU_SUCCESS ||
        properties.abi_version == 0 ||
        !properties.async_engine ||
        !(properties.capabilities & TGPU_CAP_ASYNC_VM_BIND) ||
        !(properties.capabilities & TGPU_CAP_STREAM_CONFIG) ||
        !(properties.capabilities & TGPU_CAP_STREAM_WAIT_EVENT) ||
        !(properties.capabilities & TGPU_CAP_STREAM_DEFERRED_DESTROY) ||
        !(properties.capabilities & TGPU_CAP_EVENT_MARKER) ||
        !(properties.capabilities & TGPU_CAP_EVENT_TIMING) ||
        !(properties.capabilities & TGPU_CAP_MEMORY_POOLS) ||
        tgpuContextCreate(&context) != TGPU_SUCCESS) {
        return -1;
    }
    if (run_vm_bind_test(context) != 0 ||
        tgpuStreamCreateWithPriority(context, &stream,
                                     TGPU_STREAM_NON_BLOCKING,
                                     -99) != TGPU_SUCCESS ||
        tgpuStreamCreateWithFlags(context, &waiting_stream, 0) !=
            TGPU_SUCCESS ||
        tgpuStreamGetPriorityRange(context, &least_priority,
                                   &greatest_priority) != TGPU_SUCCESS ||
        least_priority != TGPU_STREAM_PRIORITY_LEAST ||
        greatest_priority != TGPU_STREAM_PRIORITY_GREATEST ||
        tgpuStreamGetFlags(context, stream, &stream_flags) != TGPU_SUCCESS ||
        stream_flags != TGPU_STREAM_NON_BLOCKING ||
        tgpuStreamGetPriority(context, stream, &stream_priority) !=
            TGPU_SUCCESS ||
        stream_priority != greatest_priority ||
        tgpuEventCreate(context, &event) != TGPU_SUCCESS ||
        tgpuEventCreateWithFlags(context, &timing_start,
                                 TGPU_EVENT_BLOCKING_SYNC) != TGPU_SUCCESS ||
        tgpuDeviceGetDefaultMemPoolRaw(context, 0, &default_pool) !=
            TGPU_SUCCESS ||
        tgpuDeviceGetMemPoolRaw(context, 0, &current_pool) != TGPU_SUCCESS ||
        current_pool != default_pool ||
        tgpuMemPoolCreateRaw(context, &custom_pool,
                             TGPU_MEM_ALLOCATION_TYPE_PINNED,
                             TGPU_MEM_HANDLE_TYPE_NONE,
                             TGPU_MEM_LOCATION_TYPE_DEVICE, 0) !=
            TGPU_SUCCESS ||
        tgpuDeviceSetMemPoolRaw(context, 0, custom_pool) != TGPU_SUCCESS ||
        tgpuMemoryAllocAsync(context, &pool_memory, &pool_pointer,
                             4096, stream, 0) != TGPU_SUCCESS ||
        tgpuMemcpy(context, pool_memory, 4092, pool_boundary_probe,
                   sizeof(pool_boundary_probe),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_ERROR_INVALID ||
        tgpuMemoryFreeAsync(context, pool_memory, pool_pointer, stream) !=
            TGPU_SUCCESS ||
        tgpuMemoryAllocAsync(context, &reused_pool_memory,
                             &reused_pool_pointer, 4096, stream, 0) !=
            TGPU_SUCCESS ||
        reused_pool_pointer != pool_pointer ||
        tgpuMemcpy(context, reused_pool_memory, 4092, pool_boundary_probe,
                   sizeof(pool_boundary_probe),
                   TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_ERROR_INVALID ||
        tgpuMemoryFreeAsync(context, reused_pool_memory,
                            reused_pool_pointer, stream) != TGPU_SUCCESS ||
        tgpuStreamSynchronize(context, stream) != TGPU_SUCCESS ||
        tgpuMemPoolDestroyRaw(context, custom_pool) != TGPU_SUCCESS ||
        tgpuDeviceGetMemPoolRaw(context, 0, &current_pool) != TGPU_SUCCESS ||
        current_pool != default_pool ||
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
    zero_memory = 0xfeedU;
    zero_pointer = 0xfeedfaceULL;
    if (tgpuMemoryAllocAsync(context, &zero_memory, &zero_pointer, 0,
                             stream, 0) != TGPU_SUCCESS ||
        zero_memory || zero_pointer ||
        tgpuMemoryFreeAsync(context, 0, 0, stream) != TGPU_SUCCESS) {
        return -21;
    }
    zero_memory = 0xfeedU;
    zero_pointer = 0xfeedfaceULL;
    if (tgpuMemoryAllocAsync(context, &zero_memory, &zero_pointer, 0,
                             stream, custom_pool) != TGPU_ERROR_INVALID ||
        zero_memory != 0xfeedU || zero_pointer != 0xfeedfaceULL ||
        tgpuMemoryAllocAsync(context, &zero_memory, &zero_pointer, 0,
                             0xffffffffU, 0) != TGPU_ERROR_INVALID ||
        zero_memory != 0xfeedU || zero_pointer != 0xfeedfaceULL ||
        tgpuMemoryFreeAsync(context, 0, 0, 0xffffffffU) !=
            TGPU_ERROR_INVALID ||
        tgpuMemoryFreeAsync(context, 1, 0, stream) != TGPU_ERROR_INVALID ||
        tgpuMemoryFreeAsync(context, 0, 1, stream) != TGPU_ERROR_INVALID) {
        return -22;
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
        tgpuEventRecord(context, timing_start, stream) != TGPU_SUCCESS ||
        tgpuLaunchKernel(context, stream, GPU_KERNEL_VEC_ADD,
                         args_memory, 0, grid, block, 0) != TGPU_SUCCESS ||
        tgpuEventRecord(context, event, stream) != TGPU_SUCCESS ||
        tgpuStreamWaitEvent(context, waiting_stream, event, 1) !=
            TGPU_ERROR_INVALID ||
        tgpuStreamWaitEvent(context, waiting_stream, event, 0) !=
            TGPU_SUCCESS ||
        tgpuStreamDestroy(context, waiting_stream) != TGPU_SUCCESS ||
        tgpuStreamQuery(context, waiting_stream) != TGPU_ERROR_INVALID) {
        return -2;
    }

    query = tgpuEventQuery(context, event);
    if (query != TGPU_SUCCESS && query != TGPU_ERROR_NOT_READY) {
        return -3;
    }
    if (tgpuEventSynchronize(context, event) != TGPU_SUCCESS ||
        tgpuEventElapsedTimeNs(context, &elapsed_ns,
                               timing_start, event) != TGPU_SUCCESS ||
        !elapsed_ns ||
        tgpuMemcpy(context, c_memory, 0, c, sizeof(c),
                   TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS) {
        return -4;
    }
    for (u32 index = 0; index < VECTOR_COUNT; index++) {
        if (c[index] != VECTOR_COUNT) {
            return -5;
        }
    }

    if (tgpuEventDestroy(context, timing_start) != TGPU_SUCCESS ||
        tgpuEventDestroy(context, event) != TGPU_SUCCESS ||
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

static int run_transport_reset_case(u32 source_device, u32 target_device,
                                    u32 reset_source)
{
    TgpuContext source, target;
    TgpuMemory source_memory, target_memory;
    TgpuTransport transport = { 0 };
    u64 source_va, target_va, completed = 0;
    u32 value = 0xa5a55a5aU;
#define RESET_EXPECT(call, expected, phase) do { \
    int result = (call); \
    if (result != (expected)) { \
        printf("TGPU TRANSPORT RESET STEP FAIL phase=%s status=%d " \
               "source=%d target=%d direction=%d\n", \
               phase, result, source_device, target_device, reset_source); \
        return -1; \
    } \
} while (0)
    RESET_EXPECT(tgpuDevicePrimaryContextRetain(&source, source_device),
                 TGPU_SUCCESS, "retain-source");
    RESET_EXPECT(tgpuDevicePrimaryContextRetain(&target, target_device),
                 TGPU_SUCCESS, "retain-target");
    RESET_EXPECT(tgpuMalloc(source, &source_memory, &source_va,
                            sizeof(value)), TGPU_SUCCESS, "malloc-source");
    RESET_EXPECT(tgpuMalloc(target, &target_memory, &target_va,
                            sizeof(value)), TGPU_SUCCESS, "malloc-target");
    RESET_EXPECT(tgpuMemcpy(source, source_memory, 0, &value, sizeof(value),
                            TGPU_MEMCPY_HOST_TO_DEVICE),
                 TGPU_SUCCESS, "source-h2d");
    RESET_EXPECT(tgpuTransportConnect(&transport, source, target),
                 TGPU_SUCCESS, "connect");
    RESET_EXPECT(tgpuTransportRegisterWindow(&transport, source_memory,
                                             source_va, target_memory,
                                             target_va, sizeof(value)),
                 TGPU_SUCCESS, "register-window");
    RESET_EXPECT(tgpuTransportPost(&transport, 5000 + reset_source, 0, 0),
                 TGPU_SUCCESS, "post");
    if (reset_source && transport_wait(&transport, sizeof(value)) != 0) {
        return -1;
    }
    RESET_EXPECT(tgpuDevicePrimaryContextReset(reset_source ? source_device :
                                                              target_device),
                 TGPU_SUCCESS, "reset");
    if (reset_source) {
        RESET_EXPECT(tgpuTransportPost(&transport, 5100, 0, 0),
                     TGPU_ERROR_STALE, "reuse-stale");
        RESET_EXPECT(tgpuTransportCompletion(&transport, &completed),
                     TGPU_SUCCESS, "old-completion");
        if (transport.state != TGPU_TRANSPORT_COMPLETE ||
            transport.request_id != 5001 || completed != sizeof(value)) {
            return -1;
        }
    } else {
        RESET_EXPECT(tgpuTransportCompletion(&transport, &completed),
                     TGPU_ERROR_STALE, "completion-stale");
        if (completed != 0) {
            return -1;
        }
    }
    RESET_EXPECT(tgpuFree(reset_source ? target : source,
                          reset_source ? target_memory : source_memory),
                 TGPU_SUCCESS, "free-survivor");
    RESET_EXPECT(tgpuDevicePrimaryContextRelease(target_device),
                 TGPU_SUCCESS, "release-target");
    RESET_EXPECT(tgpuDevicePrimaryContextRelease(source_device),
                 TGPU_SUCCESS, "release-source");
#undef RESET_EXPECT
    return 0;
}

static int run_transport_fault_case(u32 device_count)
{
    TgpuContext source, target;
    TgpuMemory source_memory, target_memory, args_memory;
    TgpuTransport transport = { 0 };
    VecAddArgs args = { .a = 0x7f000000U, .b = 0x7f000000U,
                        .c = 0x7f000000U };
    const u32 grid[3] = { 1, 1, 1 };
    const u32 block[3] = { 1, 1, 1 };
    u64 source_va, target_va, args_va, completed = 0;
    u32 original = 0x5a5aa5a5U;
    u32 received = 0;
    u32 attempts = 0;
    int status = TGPU_ERROR_NOT_READY;

#define FAULT_EXPECT(call, phase) do { \
    int call_status = (call); \
    if (call_status != TGPU_SUCCESS) { \
        printf("TGPU TRANSPORT FAULT FAIL phase=%s status=%d expected=%d " \
               "source=%u target=%u\n", phase, call_status, TGPU_SUCCESS, \
               device_count - 1, device_count - 2); \
        return -1; \
    } \
} while (0)
    FAULT_EXPECT(tgpuContextCreateOnDevice(&source, device_count - 1),
                 "source-context");
    FAULT_EXPECT(tgpuContextCreateOnDevice(&target, device_count - 2),
                 "target-context");
    FAULT_EXPECT(tgpuMalloc(source, &source_memory, &source_va,
                            sizeof(original)), "source-malloc");
    FAULT_EXPECT(tgpuMalloc(target, &target_memory, &target_va,
                            sizeof(original)), "target-malloc");
    FAULT_EXPECT(tgpuMalloc(source, &args_memory, &args_va, sizeof(args)),
                 "args-malloc");
    FAULT_EXPECT(tgpuMemcpy(source, source_memory, 0, &original,
                            sizeof(original), TGPU_MEMCPY_HOST_TO_DEVICE),
                 "source-h2d");
    FAULT_EXPECT(tgpuMemcpy(target, target_memory, 0, &original,
                            sizeof(original), TGPU_MEMCPY_HOST_TO_DEVICE),
                 "target-h2d");
    FAULT_EXPECT(tgpuMemcpy(source, args_memory, 0, &args, sizeof(args),
                            TGPU_MEMCPY_HOST_TO_DEVICE), "args-h2d");
    FAULT_EXPECT(tgpuLaunchKernel(source, 0, GPU_KERNEL_VEC_ADD, args_memory,
                                  0, grid, block, 0), "fault-launch");
    FAULT_EXPECT(tgpuTransportConnect(&transport, source, target), "connect");
    FAULT_EXPECT(tgpuTransportRegisterWindow(&transport, source_memory,
                                              source_va, target_memory,
                                              target_va, sizeof(original)),
                 "register");
    FAULT_EXPECT(tgpuTransportPost(&transport, 6000, 0, 0), "post");
#undef FAULT_EXPECT
    for (u32 attempt = 0; attempt < 1000000U; attempt++) {
        status = tgpuTransportCompletion(&transport, &completed);
        attempts = attempt + 1;
        if (status != TGPU_ERROR_NOT_READY) {
            break;
        }
    }
    if (status != TGPU_ERROR_EXECUTION || completed != 0) {
        printf("TGPU TRANSPORT FAULT FAIL phase=completion status=%d "
               "expected=%d completed=%llu attempts=%u state=%u\n",
               status, TGPU_ERROR_EXECUTION, (unsigned long long)completed,
               attempts, transport.state);
        return -2;
    }
    status = tgpuMemcpy(target, target_memory, 0, &received, sizeof(received),
                        TGPU_MEMCPY_DEVICE_TO_HOST);
    if (status != TGPU_SUCCESS) {
        printf("TGPU TRANSPORT FAULT FAIL phase=target-d2h status=%d "
               "expected=%d\n", status, TGPU_SUCCESS);
        return -2;
    }
    if (received != original) {
        printf("TGPU TRANSPORT FAULT FAIL phase=target-canary "
               "received=%x expected=%x\n", received, original);
        return -2;
    }
    status = tgpuFree(target, target_memory);
    if (status != TGPU_SUCCESS) {
        printf("TGPU TRANSPORT FAULT FAIL phase=target-free status=%d "
               "expected=%d\n", status, TGPU_SUCCESS);
        return -2;
    }
    status = tgpuContextDestroy(target);
    if (status != TGPU_SUCCESS) {
        printf("TGPU TRANSPORT FAULT FAIL phase=target-destroy status=%d "
               "expected=%d\n", status, TGPU_SUCCESS);
        return -2;
    }
    (void)tgpuContextDestroy(source);
    return 0;
}

static int run_host_staged_test(void)
{
    TgpuDeviceProperties properties = { 0 };
    TgpuContext contexts[6] = { 0 };
    TgpuMemory source_memory[6] = { 0 };
    TgpuMemory target_memory[6] = { 0 };
    u64 source_va[6] = { 0 };
    u64 target_va[6] = { 0 };
    u32 values[6];
    u32 received;
    u32 capabilities;
    unsigned pairs = 0;

    if (tgpuGetDeviceProperties(&properties) != TGPU_SUCCESS ||
        properties.device_count < 1 || properties.device_count > 6) {
        return -1;
    }
    if (properties.device_count == 1) {
        return 0;
    }
    for (u32 device = 0; device < properties.device_count; device++) {
        values[device] = 0x12340000U + device;
        if (tgpuContextCreateOnDevice(&contexts[device], device) !=
                TGPU_SUCCESS ||
            tgpuMalloc(contexts[device], &source_memory[device],
                       &source_va[device], sizeof(u32)) != TGPU_SUCCESS ||
            tgpuMalloc(contexts[device], &target_memory[device],
                       &target_va[device], sizeof(u32)) != TGPU_SUCCESS ||
            tgpuMemcpy(contexts[device], source_memory[device], 0,
                       &values[device], sizeof(u32),
                       TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS) {
            return -2 - (int)device;
        }
    }
    for (u32 source = 0; source < properties.device_count; source++) {
        for (u32 target = 0; target < properties.device_count; target++) {
            TgpuTransport transport;

            if (source == target) {
                continue;
            }
            if (tgpuTransportCapability(contexts[source],
                                        contexts[target],
                                        &capabilities) != TGPU_SUCCESS ||
                capabilities != TGPU_CAP_HOST_STAGED ||
                tgpuTransportConnect(&transport, contexts[source],
                                     contexts[target]) != TGPU_SUCCESS) {
                return -20 - (int)(source * 6 + target);
            }
            /* Check the range while CONNECTED, before state validation can
             * hide the KMD's GPUVA bounds check. */
            if (tgpuTransportRegisterWindow(
                    &transport, source_memory[source],
                    source_va[source] + 65534U,
                    target_memory[target], target_va[target],
                    sizeof(u32)) != TGPU_ERROR_INVALID ||
                tgpuTransportRegisterWindow(
                    &transport, source_memory[source], source_va[source],
                    target_memory[target], target_va[target],
                    sizeof(u32)) != TGPU_SUCCESS) {
                return -20 - (int)(source * 6 + target);
            }
            if (tgpuTransportPost(&transport, 0, 0, 0) !=
                    TGPU_ERROR_INVALID) {
                return -60 - (int)(source * 6 + target);
            }
            for (u32 round = 0; round < 3; round++) {
                values[source] = 0x12340000U + source + round * 0x100U;
                if (tgpuMemcpy(contexts[source], source_memory[source], 0,
                               &values[source], sizeof(u32),
                               TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS ||
                    tgpuTransportPost(&transport,
                                      1 + source * 18 + target * 3 + round,
                                      0, 0) != TGPU_SUCCESS ||
                    tgpuTransportPost(&transport, 9000, 0, 0) !=
                        TGPU_ERROR_INVALID ||
                    transport_wait(&transport, sizeof(u32)) != 0 ||
                    tgpuMemcpy(contexts[target], target_memory[target], 0,
                               &received, sizeof(received),
                               TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS ||
                    received != values[source]) {
                    return -100 - (int)(source * 6 + target);
                }
            }
            {
                u64 old_id = transport.request_id;

                if (tgpuTransportPost(&transport, 9700, (TgpuStream)-1,
                                      0) == TGPU_SUCCESS ||
                    transport.state != TGPU_TRANSPORT_COMPLETE ||
                    transport.request_id != old_id ||
                    transport.completed_bytes != sizeof(u32) ||
                    transport.terminal_status != TGPU_SUCCESS) {
                    return -120 - (int)(source * 6 + target);
                }
            }
            {
                TgpuVmBindOp operation = {
                    .opcode = TGPU_VM_BIND_PROTECT,
                    .permissions = TGPU_VM_READ,
                    .va = target_va[target],
                    .size = 65536U,
                };
                TgpuVmFence fence;

                if (tgpuVmBind(contexts[target], &operation, 1, 0, 0,
                               &fence) != TGPU_SUCCESS ||
                    tgpuTransportPost(&transport, 9500, 0, 0) !=
                        TGPU_ERROR_INVALID ||
                    transport.state != TGPU_TRANSPORT_COMPLETE ||
                    transport.completed_bytes != sizeof(u32) ||
                    transport.terminal_status != TGPU_SUCCESS) {
                    return -130 - (int)(source * 6 + target);
                }
                operation.permissions = TGPU_VM_READ | TGPU_VM_WRITE;
                if (tgpuVmBind(contexts[target], &operation, 1, 0, 0,
                               &fence) != TGPU_SUCCESS ||
                    tgpuTransportPost(&transport, 9600, 0, 0) !=
                        TGPU_SUCCESS ||
                    transport_wait(&transport, sizeof(u32)) != 0) {
                    return -140 - (int)(source * 6 + target);
                }
            }
            pairs++;
        }
    }
    {
        TgpuMemory large_source[6], large_target[6];
        u64 large_source_va[6], large_target_va[6];

        for (u32 device = 0; device < properties.device_count; device++) {
            if (tgpuMalloc(contexts[device], &large_source[device],
                           &large_source_va[device],
                           TRANSPORT_BOUNDARY_BYTES) != TGPU_SUCCESS ||
                tgpuMalloc(contexts[device], &large_target[device],
                           &large_target_va[device],
                           TRANSPORT_BOUNDARY_BYTES) != TGPU_SUCCESS) {
                return -170;
            }
        }
        for (u32 source = 0; source < properties.device_count; source++) {
            for (u32 index = 0; index < TRANSPORT_BOUNDARY_BYTES; index++) {
                transport_source_data[index] = (u8)(index * 13U + source);
            }
            if (tgpuMemcpy(contexts[source], large_source[source], 0,
                           transport_source_data, TRANSPORT_BOUNDARY_BYTES,
                           TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS) {
                return -171;
            }
            for (u32 target = 0; target < properties.device_count; target++) {
                TgpuTransport transport;

                if (source == target) {
                    continue;
                }
                if (tgpuTransportConnect(&transport, contexts[source],
                                         contexts[target]) != TGPU_SUCCESS ||
                    tgpuTransportRegisterWindow(
                        &transport, large_source[source],
                        large_source_va[source], large_target[target],
                        large_target_va[target], TRANSPORT_BOUNDARY_BYTES) !=
                        TGPU_SUCCESS ||
                    tgpuTransportPost(&transport,
                                      1000 + source * 6 + target, 0, 0) !=
                        TGPU_SUCCESS) {
                    return -172;
                }
                for (u32 round = 0; round < 3; round++) {
                    if (round) {
                        for (u32 index = 0; index < TRANSPORT_BOUNDARY_BYTES;
                             index++) {
                            transport_source_data[index] =
                                (u8)(index * 13U + source + round);
                        }
                        if (tgpuMemcpy(contexts[source], large_source[source],
                                       0, transport_source_data,
                                       TRANSPORT_BOUNDARY_BYTES,
                                       TGPU_MEMCPY_HOST_TO_DEVICE) !=
                                TGPU_SUCCESS ||
                            tgpuTransportPost(&transport,
                                1100 + source * 18 + target * 3 + round,
                                0, 0) != TGPU_SUCCESS) {
                            return -173;
                        }
                    }
                    if (transport_wait(&transport,
                                       TRANSPORT_BOUNDARY_BYTES) != 0 ||
                        tgpuMemcpy(contexts[target], large_target[target], 0,
                                   transport_target_data,
                                   TRANSPORT_BOUNDARY_BYTES,
                                   TGPU_MEMCPY_DEVICE_TO_HOST) !=
                            TGPU_SUCCESS || !transport_data_equal()) {
                        return -173;
                    }
                }
                if (tgpuTransportRegisterWindow(&transport,
                        large_source[source], large_source_va[source] + 4,
                        large_target[target], large_target_va[target] + 4,
                        sizeof(u32)) != TGPU_SUCCESS ||
                    tgpuTransportPost(&transport, 1200 + source * 6 + target,
                                      0, 0) != TGPU_SUCCESS ||
                    transport_wait(&transport, sizeof(u32)) != 0) {
                    return -175;
                }
            }
        }
        for (u32 device = 0; device < properties.device_count; device++) {
            if (tgpuFree(contexts[device], large_target[device]) !=
                    TGPU_SUCCESS ||
                tgpuFree(contexts[device], large_source[device]) !=
                    TGPU_SUCCESS) {
                return -174;
            }
        }
    }
    {
        TgpuTransport transfers[5] = { 0 };
        u64 old_id;

        for (u32 index = 0; index < 5; index++) {
            if (tgpuTransportConnect(&transfers[index], contexts[0],
                                     contexts[1]) != TGPU_SUCCESS ||
                tgpuTransportRegisterWindow(
                    &transfers[index], source_memory[0], source_va[0],
                    target_memory[1], target_va[1], sizeof(u32)) !=
                    TGPU_SUCCESS) {
                return -177;
            }
        }
        if (tgpuTransportPost(&transfers[4], 3999, 0, 0) !=
                TGPU_SUCCESS ||
            transport_wait(&transfers[4], sizeof(u32)) != 0) {
            return -177;
        }
        old_id = transfers[4].request_id;
        for (u32 index = 0; index < 4; index++) {
            int post_status = tgpuTransportPost(&transfers[index],
                                                 4000 + index, 0, 0);
            if (post_status != TGPU_SUCCESS) {
                printf("TGPU TRANSPORT POST FAIL slot=%d status=%d\n",
                       index, post_status);
                return -178;
            }
        }
        if (tgpuTransportPost(&transfers[4], 4004, 0, 0) !=
                TGPU_ERROR_BUSY ||
            transfers[4].state != TGPU_TRANSPORT_COMPLETE ||
            transfers[4].request_id != old_id ||
            transfers[4].completed_bytes != sizeof(u32) ||
            transfers[4].terminal_status != TGPU_SUCCESS ||
            tgpuTransportAbort(&transfers[0]) != TGPU_SUCCESS ||
            tgpuTransportPost(&transfers[4], 4004, 0, 0) !=
                TGPU_SUCCESS ||
            transport_wait(&transfers[4], sizeof(u32)) != 0) {
            return -179;
        }
        for (u32 index = 1; index < 5; index++) {
            if (tgpuTransportAbort(&transfers[index]) != TGPU_SUCCESS) {
                return -180;
            }
        }
        if (tgpuTransportPost(&transfers[0], 4005, 0, 0) !=
                TGPU_ERROR_INVALID) {
            return -181;
        }
    }
    {
        TgpuTransport transport;
        u64 completed = 0;
        u32 before;

        if (tgpuMemcpy(contexts[1], target_memory[1], 0, &before,
                       sizeof(before), TGPU_MEMCPY_DEVICE_TO_HOST) !=
                TGPU_SUCCESS ||
            tgpuTransportConnect(&transport, contexts[0], contexts[1]) !=
                TGPU_SUCCESS ||
            tgpuTransportRegisterWindow(
                &transport, source_memory[0], source_va[0],
                target_memory[1], target_va[1], sizeof(u32)) !=
                TGPU_SUCCESS ||
            tgpuTransportPost(&transport, 2000, 0, 0) != TGPU_SUCCESS ||
            tgpuTransportAbort(&transport) != TGPU_SUCCESS ||
            tgpuTransportCompletion(&transport, &completed) !=
                TGPU_ERROR_EXECUTION ||
            completed != 0 ||
            tgpuMemcpy(contexts[1], target_memory[1], 0, &received,
                       sizeof(received), TGPU_MEMCPY_DEVICE_TO_HOST) !=
                TGPU_SUCCESS || received != before) {
            return -172;
        }
    }
    for (u32 source = 0; source < properties.device_count; source++) {
        for (u32 target = 0; target < properties.device_count; target++) {
            TgpuTransport transport;
            TgpuVmFence fence;
            TgpuVmBindOp operation;

            if (source == target) {
                continue;
            }
            if (tgpuTransportConnect(&transport, contexts[source],
                                     contexts[target]) != TGPU_SUCCESS ||
                tgpuTransportRegisterWindow(
                    &transport, source_memory[source], source_va[source],
                    target_memory[target], target_va[target],
                    sizeof(u32)) != TGPU_SUCCESS ||
                tgpuTransportPost(&transport,
                    2900 + source * 6 + target, 0, 0) != TGPU_SUCCESS ||
                transport_wait(&transport, sizeof(u32)) != 0) {
                return -173 - (int)(source * 6 + target);
            }
            operation = (TgpuVmBindOp) {
                .opcode = TGPU_VM_BIND_UNMAP,
                .va = target_va[target],
                .size = 65536U,
            };
            if (tgpuVmBind(contexts[target], &operation, 1, 0, 0,
                           &fence) != TGPU_SUCCESS ||
                tgpuTransportPost(&transport, 3000 + source * 6 + target,
                                  0, 0) != TGPU_ERROR_INVALID ||
                transport.state != TGPU_TRANSPORT_COMPLETE) {
                printf("TGPU TRANSPORT LIFETIME FAIL phase=unmap source=%d "
                       "target=%d\n", source, target);
                return -175 - (int)(source * 6 + target);
            }
            operation = (TgpuVmBindOp) {
                .opcode = TGPU_VM_BIND_MAP,
                .memory = target_memory[target],
                .permissions = TGPU_VM_READ | TGPU_VM_WRITE,
                .va = target_va[target],
                .size = 65536U,
            };
            if (tgpuVmBind(contexts[target], &operation, 1, 0, 0,
                           &fence) != TGPU_SUCCESS ||
                tgpuFree(contexts[target], target_memory[target]) !=
                    TGPU_SUCCESS ||
                tgpuTransportPost(&transport, 3100 + source * 6 + target,
                                  0, 0) != TGPU_ERROR_INVALID ||
                tgpuTransportAbort(&transport) != TGPU_SUCCESS ||
                tgpuMalloc(contexts[target], &target_memory[target],
                           &target_va[target], sizeof(u32)) != TGPU_SUCCESS) {
                printf("TGPU TRANSPORT LIFETIME FAIL phase=free source=%d "
                       "target=%d\n", source, target);
                return -176 - (int)(source * 6 + target);
            }
        }
    }
    for (u32 device = 0; device < properties.device_count; device++) {
        if ((target_memory[device] &&
             tgpuFree(contexts[device], target_memory[device]) !=
                 TGPU_SUCCESS) ||
            tgpuFree(contexts[device], source_memory[device]) !=
                TGPU_SUCCESS ||
            tgpuContextDestroy(contexts[device]) != TGPU_SUCCESS) {
            return -150 - (int)device;
        }
    }
    for (u32 source = 0; source < properties.device_count; source++) {
        for (u32 target = 0; target < properties.device_count; target++) {
            if (source == target) {
                continue;
            }
            for (u32 reset_source = 0; reset_source < 2; reset_source++) {
                if (run_transport_reset_case(source, target,
                                             reset_source) != 0) {
                    printf("TGPU TRANSPORT RESET FAIL source=%d target=%d "
                           "reset_source=%d\n", source, target,
                           reset_source);
                    return -181 - (int)(source * 6 + target);
                }
            }
        }
    }
    {
        int fault_case_status = run_transport_fault_case(properties.device_count);
        if (fault_case_status != 0) {
            printf("TGPU TRANSPORT FAULT FAIL result=%d\n",
                   fault_case_status);
            return -220;
        }
    }
    printf("TGPU HOST STAGED PASS pairs=%d transport=pinned-d2h-h2d "
           "reuse=4b-3x,65537-3x invalid=connected-allpairs "
           "readonly=repost-allpairs unmap=repost-allpairs "
           "free=repost-allpairs cancel=verified pool=busy-retry "
           "reset=pending-and-complete-stale-allpairs "
           "fault=aborted\n",
           pairs);
    return 0;
}

int main(void)
{
    int status = run_umd_test();

    if (status == 0) {
        status = run_host_staged_test();
    }

    if (status != 0) {
        printf("GPU UMD FAIL status=%d\n", status);
    }
    sys_boot_gate_complete(BOOT_GATE_UMD, status == 0);
    sys_exit(status);
}
