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

#if RVOS_SHARED_HOST_FIXTURE
#define SHARED_CARDS 6U
#define SHARED_ALL_MASK ((1U << SHARED_CARDS) - 1U)
extern u64 syscall(size_t id, reg_t arg1, reg_t arg2, reg_t arg3);
static u8 shared_ordinary[3U * 4096U] __attribute__((aligned(4096)));
static const u32 shared_read_only_word = 0x71ac5e39U;
#define SHARED_CHECK(condition, number) do { \
    if (!(condition)) { \
        printf("GPU_SHARED_HOST_FAIL stage=%d\n", number); \
        return -(number); \
    } \
} while (0)

static u64 shared_hook(u32 action, const void *pointer, u32 mask)
{
    return syscall(__NR_gpu_wait_test, action, (reg_t)pointer, mask);
}

static int shared_snapshot(const void *pointer, u32 *ready,
                           u32 *writers, u32 *published, u32 *held)
{
    u64 value = shared_hook(GPU_WAIT_SHARED_HOST_SNAPSHOT, pointer, 0);
    if ((long long)value < 0) return (int)value;
    *ready = (u32)value & 0xffU;
    *writers = ((u32)value >> 8) & 0xffU;
    *published = ((u32)value >> 16) & 0xffU;
    *held = ((u32)value >> 24) & 0x3fU;
    return TGPU_SUCCESS;
}

static int shared_wait_snapshot(const void *pointer, u32 min_ready,
                                u32 min_writers, u32 *published,
                                u32 *held)
{
    u32 ready = 0, writers = 0;
    for (u32 attempt = 0; attempt < 100000U; attempt++) {
        int status = shared_snapshot(pointer, &ready, &writers,
                                     published, held);
        if (status != TGPU_SUCCESS) return status;
        if (ready >= min_ready && writers >= min_writers) {
            return TGPU_SUCCESS;
        }
        sys_yield();
    }
    return TGPU_ERROR_TIMEOUT;
}

static int run_shared_host_single_fixture(void)
{
    TgpuContext owner = 0, importer = 0;
    TgpuHostMemory allocation = 0, imported = 0;
    TgpuMemory memory = 0;
    TgpuStream stream = 0;
    void *pointer = NULL;
    u32 *host;
    u32 value = 0;
    u64 device_pointer = 0;

    SHARED_CHECK(tgpuContextCreateOnDevice(&owner, 0) == TGPU_SUCCESS, 201);
    SHARED_CHECK(tgpuContextCreateOnDevice(&importer, 0) ==
                 TGPU_SUCCESS, 202);
    SHARED_CHECK(tgpuHostAlloc(owner, &allocation, &pointer, 4096, 0) ==
                 TGPU_SUCCESS, 203);
    host = pointer;
    SHARED_CHECK(tgpuHostRegister(importer, &imported, host, 4096, 0) ==
                 TGPU_SUCCESS, 204);
    SHARED_CHECK(tgpuMalloc(importer, &memory, &device_pointer,
                            sizeof(u32)) == TGPU_SUCCESS, 205);
    SHARED_CHECK(tgpuStreamCreate(importer, &stream) == TGPU_SUCCESS, 206);
    host[0] = 0x12345678U;
    SHARED_CHECK(tgpuMemcpyAsync(importer, memory, 0, host, sizeof(u32),
                 TGPU_MEMCPY_HOST_TO_DEVICE, stream) == TGPU_SUCCESS, 207);
    SHARED_CHECK(tgpuStreamSynchronize(importer, stream) == TGPU_SUCCESS,
                 208);
    SHARED_CHECK(tgpuMemcpy(importer, memory, 0, &value, sizeof(u32),
                 TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_SUCCESS &&
                 value == 0x12345678U, 209);
    SHARED_CHECK(tgpuHostFree(owner, allocation, host) == TGPU_ERROR_BUSY,
                 210);
    SHARED_CHECK(tgpuContextDestroy(owner) == TGPU_SUCCESS, 211);
    host[0] = 0;
    SHARED_CHECK(tgpuMemcpyAsync(importer, memory, 0, host, sizeof(u32),
                 TGPU_MEMCPY_DEVICE_TO_HOST, stream) == TGPU_SUCCESS, 212);
    SHARED_CHECK(tgpuStreamSynchronize(importer, stream) == TGPU_SUCCESS &&
                 host[0] == 0x12345678U, 213);
    SHARED_CHECK(tgpuMemcpyAsync(importer, memory, 0,
                 (void *)&shared_read_only_word, sizeof(u32),
                 TGPU_MEMCPY_HOST_TO_DEVICE, stream) == TGPU_SUCCESS, 218);
    SHARED_CHECK(tgpuStreamSynchronize(importer, stream) == TGPU_SUCCESS,
                 219);
    value = 0;
    SHARED_CHECK(tgpuMemcpy(importer, memory, 0, &value, sizeof(u32),
                 TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_SUCCESS &&
                 value == shared_read_only_word, 220);
    SHARED_CHECK(tgpuMemcpy(importer, memory, 0,
                 (void *)&shared_read_only_word, sizeof(u32),
                 TGPU_MEMCPY_HOST_TO_DEVICE) == TGPU_SUCCESS, 221);
    value = 0;
    SHARED_CHECK(tgpuMemcpy(importer, memory, 0, &value, sizeof(u32),
                 TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_SUCCESS &&
                 value == shared_read_only_word, 222);
    value = 0xa5a55a5aU;
    SHARED_CHECK(tgpuMemcpy(importer, memory, 0, &value, sizeof(u32),
                 TGPU_MEMCPY_HOST_TO_DEVICE) == TGPU_SUCCESS, 223);
    SHARED_CHECK(tgpuMemcpy(importer, memory, 0,
                 (void *)&shared_read_only_word, sizeof(u32),
                 TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_ERROR_INVALID &&
                 shared_read_only_word == 0x71ac5e39U &&
                 tgpuStreamQuery(importer, stream) == TGPU_SUCCESS, 224);
    SHARED_CHECK(tgpuMemcpyAsync(importer, memory, 0,
                 (void *)&shared_read_only_word, sizeof(u32),
                 TGPU_MEMCPY_HOST_TO_DEVICE, stream) == TGPU_SUCCESS &&
                 tgpuStreamSynchronize(importer, stream) == TGPU_SUCCESS,
                 225);
    value = 0;
    SHARED_CHECK(tgpuMemcpy(importer, memory, 0, &value, sizeof(u32),
                 TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_SUCCESS &&
                 value == shared_read_only_word, 226);
    SHARED_CHECK(tgpuHostUnregister(importer, imported, host) ==
                 TGPU_SUCCESS, 214);
    SHARED_CHECK(tgpuStreamDestroy(importer, stream) == TGPU_SUCCESS, 215);
    SHARED_CHECK(tgpuFree(importer, memory) == TGPU_SUCCESS, 216);
    SHARED_CHECK(tgpuContextDestroy(importer) == TGPU_SUCCESS, 217);
    printf("GPU_SHARED_HOST_PASS cards=1 import=ordered owner=detached "
           "rodata=preserved\n");
    return 0;
}

static int run_shared_host_error_fixture(void)
{
    TgpuContext reader = 0, graph_context = 0, submit_context = 0;
    TgpuHostMemory first_host = 0, first_import = 0;
    TgpuHostMemory tail_host = 0, submit_host = 0;
    TgpuMemory read_memory = 0, graph_memory = 0, submit_memory = 0;
    TgpuStream read_stream = 0, graph_stream = 0, submit_stream = 0;
    TgpuGraphExecutable executable = 0;
    TgpuGraphNode nodes[2];
    void *first_pointer = NULL, *tail_pointer = NULL;
    void *submit_pointer = NULL;
    u32 *first, *tail, *submit;
    u32 value, published, held;
    u64 device_pointer;
    int status;

    /* A failed read is the first Graph node's dependency.  The second
     * Graph node writes another host backing and must never reach hardware. */
    SHARED_CHECK(tgpuContextCreateOnDevice(&reader, 3) == TGPU_SUCCESS,
                 120);
    SHARED_CHECK(tgpuContextCreateOnDevice(&graph_context, 4) ==
                 TGPU_SUCCESS, 121);
    SHARED_CHECK(tgpuHostAlloc(reader, &first_host, &first_pointer, 4096,
                 0) == TGPU_SUCCESS, 122);
    first = first_pointer;
    SHARED_CHECK(tgpuHostRegister(graph_context, &first_import, first,
                 4096, 0) == TGPU_SUCCESS, 123);
    SHARED_CHECK(tgpuHostAlloc(graph_context, &tail_host, &tail_pointer,
                 4096, 0) == TGPU_SUCCESS, 124);
    tail = tail_pointer;
    SHARED_CHECK(tgpuMalloc(reader, &read_memory, &device_pointer,
                 sizeof(u32)) == TGPU_SUCCESS, 125);
    SHARED_CHECK(tgpuMalloc(graph_context, &graph_memory,
                 &device_pointer, sizeof(u32)) == TGPU_SUCCESS, 126);
    SHARED_CHECK(tgpuStreamCreate(reader, &read_stream) == TGPU_SUCCESS,
                 127);
    SHARED_CHECK(tgpuStreamCreate(graph_context, &graph_stream) ==
                 TGPU_SUCCESS, 128);
    value = 0xc7d8e9faU;
    SHARED_CHECK(tgpuMemcpy(graph_context, graph_memory, 0, &value,
                 sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE) == TGPU_SUCCESS,
                 129);
    first[0] = 0x76543210U;
    tail[0] = 0x89abcdefU;
    memset(nodes, 0, sizeof(nodes));
    nodes[0].type = TGPU_GRAPH_NODE_MEMCPY;
    nodes[0].payload.memcpy.memory = graph_memory;
    nodes[0].payload.memcpy.kind = TGPU_MEMCPY_DEVICE_TO_HOST;
    nodes[0].payload.memcpy.user_ptr = (u64)first;
    nodes[0].payload.memcpy.size = sizeof(u32);
    nodes[1] = nodes[0];
    nodes[1].payload.memcpy.user_ptr = (u64)tail;
    SHARED_CHECK(tgpuGraphInstantiateNodes(graph_context, nodes, 2,
                 &executable) == TGPU_SUCCESS, 130);
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_FORCE_PREPUB_ERROR,
                                  first, 1U << 3) == TGPU_SUCCESS, 131);
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_HOLD, first,
                                  1U << 3) == TGPU_SUCCESS, 132);
    SHARED_CHECK(tgpuMemcpyAsync(reader, read_memory, 0, first,
                 sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE,
                 read_stream) == TGPU_SUCCESS, 133);
    SHARED_CHECK(tgpuGraphLaunchExecutable(graph_context, graph_stream,
                 executable) == TGPU_SUCCESS, 134);
    SHARED_CHECK(shared_wait_snapshot(first, 1, 1, &published,
                 &held) == TGPU_SUCCESS && published == 0 &&
                 held == (1U << 3), 135);
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_RELEASE, first,
                                  1U << 3) == TGPU_SUCCESS, 136);
    SHARED_CHECK(tgpuStreamSynchronize(reader, read_stream) ==
                 TGPU_ERROR_EXECUTION, 137);
    SHARED_CHECK(tgpuStreamSynchronize(graph_context, graph_stream) ==
                 TGPU_ERROR_EXECUTION, 138);
    SHARED_CHECK(first[0] == 0x76543210U && tail[0] == 0x89abcdefU,
                 139);
    SHARED_CHECK(tgpuGraphDestroyExecutable(graph_context, executable) ==
                 TGPU_SUCCESS, 140);
    SHARED_CHECK(tgpuHostUnregister(graph_context, first_import, first) ==
                 TGPU_SUCCESS, 141);
    SHARED_CHECK(tgpuHostFree(reader, first_host, first) == TGPU_SUCCESS &&
                 tgpuHostFree(graph_context, tail_host, tail) ==
                 TGPU_SUCCESS, 142);
    SHARED_CHECK(tgpuStreamDestroy(reader, read_stream) == TGPU_SUCCESS &&
                 tgpuStreamDestroy(graph_context, graph_stream) ==
                 TGPU_SUCCESS, 143);
    SHARED_CHECK(tgpuFree(reader, read_memory) == TGPU_SUCCESS &&
                 tgpuFree(graph_context, graph_memory) == TGPU_SUCCESS,
                 144);
    status = tgpuContextDestroy(reader);
    SHARED_CHECK(status == TGPU_SUCCESS || status == TGPU_ERROR_EXECUTION,
                 145);
    status = tgpuContextDestroy(graph_context);
    SHARED_CHECK(status == TGPU_SUCCESS || status == TGPU_ERROR_EXECUTION,
                 146);

    /* A software submit error owns no fence.  Its D2H destination remains
     * unchanged, and the accepted queued request reports seqno zero. */
    SHARED_CHECK(tgpuContextCreateOnDevice(&submit_context, 5) ==
                 TGPU_SUCCESS, 147);
    SHARED_CHECK(tgpuHostAlloc(submit_context, &submit_host,
                 &submit_pointer, 4096, 0) == TGPU_SUCCESS, 148);
    submit = submit_pointer;
    SHARED_CHECK(tgpuMalloc(submit_context, &submit_memory,
                 &device_pointer, sizeof(u32)) == TGPU_SUCCESS, 149);
    SHARED_CHECK(tgpuStreamCreate(submit_context, &submit_stream) ==
                 TGPU_SUCCESS, 150);
    value = 0xabcddcbaU;
    submit[0] = 0x5a5aa5a5U;
    SHARED_CHECK(tgpuMemcpy(submit_context, submit_memory, 0, &value,
                 sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE) ==
                 TGPU_SUCCESS, 151);
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_FORCE_SUBMIT_ERROR,
                                  submit, 1U << 5) == TGPU_SUCCESS, 152);
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_HOLD, submit,
                                  1U << 5) == TGPU_SUCCESS, 153);
    {
        TgpuMemcpyAsyncRequest request = {
            .version = TGPU_UAPI_VERSION,
            .context = submit_context,
            .memory = submit_memory,
            .kind = TGPU_MEMCPY_DEVICE_TO_HOST,
            .stream = submit_stream,
            .user_ptr = (u64)submit,
            .size = sizeof(u32),
            .fence_seqno = ~(u64)0,
        };
        SHARED_CHECK(sys_gpu(TGPU_OP_MEMCPY_ASYNC, &request,
                     sizeof(request)) == TGPU_SUCCESS &&
                     request.fence_seqno == 0, 154);
    }
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_RELEASE, submit,
                                  1U << 5) == TGPU_SUCCESS, 155);
    SHARED_CHECK(tgpuStreamSynchronize(submit_context, submit_stream) ==
                 TGPU_ERROR_EXECUTION && submit[0] == 0x5a5aa5a5U,
                 156);
    SHARED_CHECK(tgpuHostFree(submit_context, submit_host, submit) ==
                 TGPU_SUCCESS, 157);
    SHARED_CHECK(tgpuStreamDestroy(submit_context, submit_stream) ==
                 TGPU_SUCCESS, 158);
    SHARED_CHECK(tgpuFree(submit_context, submit_memory) == TGPU_SUCCESS,
                 159);
    status = tgpuContextDestroy(submit_context);
    SHARED_CHECK(status == TGPU_SUCCESS || status == TGPU_ERROR_EXECUTION,
                 160);
    return 0;
}

static int run_shared_host_frontier_fixture(void)
{
    TgpuContext context = 0;
    TgpuMemory memory = 0;
    TgpuStream stream = 0;
    TgpuHostMemory host[16] = { 0 };
    void *pointer[16] = { 0 };
    u64 device_pointer = 0;
    u32 result = 0;

    SHARED_CHECK(tgpuContextCreateOnDevice(&context, 0) ==
                 TGPU_SUCCESS, 170);
    SHARED_CHECK(tgpuMalloc(context, &memory, &device_pointer,
                 sizeof(u32)) == TGPU_SUCCESS, 171);
    SHARED_CHECK(tgpuStreamCreate(context, &stream) == TGPU_SUCCESS, 172);
    for (u32 backing = 0; backing < 16; backing++) {
        SHARED_CHECK(tgpuHostAlloc(context, &host[backing],
                     &pointer[backing], 4096, 0) == TGPU_SUCCESS, 173);
        ((u32 *)pointer[backing])[0] = 0x10002000U + backing;
    }
    for (u32 backing = 0; backing < 16; backing++) {
        SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_HOLD,
                     pointer[backing], 1U) == TGPU_SUCCESS, 174);
        for (u32 reader = 0; reader < 32; reader++) {
            SHARED_CHECK(tgpuMemcpyAsync(context, memory, 0,
                         pointer[backing], sizeof(u32),
                         TGPU_MEMCPY_HOST_TO_DEVICE, stream) ==
                         TGPU_SUCCESS, 175);
        }
        SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_RELEASE,
                     pointer[backing], 1U) == TGPU_SUCCESS, 176);
        SHARED_CHECK(tgpuStreamSynchronize(context, stream) ==
                     TGPU_SUCCESS, 177);
    }
    SHARED_CHECK(tgpuMemcpyAsync(context, memory, 0, pointer[0],
                 sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE, stream) ==
                 TGPU_SUCCESS, 178);
    SHARED_CHECK(tgpuStreamSynchronize(context, stream) == TGPU_SUCCESS,
                 179);
    SHARED_CHECK(tgpuMemcpy(context, memory, 0, &result, sizeof(result),
                 TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_SUCCESS &&
                 result == 0x10002000U, 180);
    for (u32 backing = 0; backing < 16; backing++) {
        SHARED_CHECK(tgpuHostFree(context, host[backing],
                     pointer[backing]) == TGPU_SUCCESS, 181);
    }
    SHARED_CHECK(tgpuStreamDestroy(context, stream) == TGPU_SUCCESS,
                 182);
    SHARED_CHECK(tgpuFree(context, memory) == TGPU_SUCCESS, 183);
    SHARED_CHECK(tgpuContextDestroy(context) == TGPU_SUCCESS, 184);
    return 0;
}

static int run_shared_host_pending_capacity_fixture(void)
{
    TgpuContext context[17] = { 0 };
    TgpuMemory memory[17] = { 0 };
    TgpuHostMemory host[17] = { 0 };
    TgpuStream stream[17] = { 0 };
    void *pointer[17] = { 0 };
    u64 device_pointer = 0;
    u32 value = 0;

    for (u32 index = 0; index < 17; index++) {
        TgpuContext popped = 0;
        u32 device = index % SHARED_CARDS;

        SHARED_CHECK(tgpuContextCreateOnDevice(&context[index], device) ==
                     TGPU_SUCCESS, 190);
        SHARED_CHECK(tgpuContextPopCurrent(&popped) == TGPU_SUCCESS &&
                     popped == context[index], 191);
        SHARED_CHECK(tgpuHostAlloc(context[index], &host[index],
                     &pointer[index], 4096, 0) == TGPU_SUCCESS, 192);
        ((u32 *)pointer[index])[0] = 0x33440000U + index;
        SHARED_CHECK(tgpuMalloc(context[index], &memory[index],
                     &device_pointer, sizeof(u32)) == TGPU_SUCCESS, 193);
        SHARED_CHECK(tgpuStreamCreate(context[index], &stream[index]) ==
                     TGPU_SUCCESS, 194);
        if (index == 16) continue;
        SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_HOLD,
                     pointer[index], 1U << device) == TGPU_SUCCESS, 195);
        for (u32 reader = 0; reader < 32; reader++) {
            SHARED_CHECK(tgpuMemcpyAsync(context[index], memory[index], 0,
                         pointer[index], sizeof(u32),
                         TGPU_MEMCPY_HOST_TO_DEVICE, stream[index]) ==
                         TGPU_SUCCESS, 196);
        }
    }
    /* Context 17 has an empty copy table and a fresh backing, so BUSY here
     * can only come from the global 512-completion capacity. */
    SHARED_CHECK(tgpuMemcpyAsync(context[16], memory[16], 0, pointer[16],
                 sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE, stream[16]) ==
                 TGPU_ERROR_BUSY, 197);
    SHARED_CHECK(tgpuStreamQuery(context[16], stream[16]) == TGPU_SUCCESS &&
                 ((u32 *)pointer[16])[0] == 0x33440010U, 198);
    for (u32 index = 0; index < 16; index++) {
        SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_RELEASE,
                     pointer[index], 1U << (index % SHARED_CARDS)) ==
                     TGPU_SUCCESS, 199);
    }
    for (u32 index = 0; index < 16; index++) {
        SHARED_CHECK(tgpuStreamSynchronize(context[index], stream[index]) ==
                     TGPU_SUCCESS, 200);
    }
    SHARED_CHECK(tgpuMemcpyAsync(context[16], memory[16], 0, pointer[16],
                 sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE, stream[16]) ==
                 TGPU_SUCCESS, 201);
    SHARED_CHECK(tgpuStreamSynchronize(context[16], stream[16]) ==
                 TGPU_SUCCESS, 202);
    SHARED_CHECK(tgpuMemcpy(context[16], memory[16], 0, &value,
                 sizeof(value), TGPU_MEMCPY_DEVICE_TO_HOST) ==
                 TGPU_SUCCESS && value == 0x33440010U, 203);
    for (u32 index = 0; index < 17; index++) {
        SHARED_CHECK(tgpuHostFree(context[index], host[index],
                     pointer[index]) == TGPU_SUCCESS, 204);
        SHARED_CHECK(tgpuStreamDestroy(context[index], stream[index]) ==
                     TGPU_SUCCESS, 205);
        SHARED_CHECK(tgpuFree(context[index], memory[index]) ==
                     TGPU_SUCCESS, 206);
        SHARED_CHECK(tgpuContextDestroy(context[index]) == TGPU_SUCCESS,
                     207);
    }
    return 0;
}

static int run_shared_host_fixture(void)
{
    TgpuContext context[SHARED_CARDS] = { 0 };
    TgpuMemory data[SHARED_CARDS] = { 0 };
    TgpuMemory writer = 0, later = 0, b_memory = 0;
    TgpuHostMemory host[SHARED_CARDS] = { 0 }, b_host = 0;
    TgpuStream stream[SHARED_CARDS] = { 0 }, b_stream = 0;
    TgpuEvent read_event[SHARED_CARDS] = { 0 }, later_event = 0;
    TgpuGraphExecutable reader_graph = 0, writer_graph = 0;
    TgpuGraphNode reader_nodes[2], writer_nodes[2];
    void *host_pointer = NULL, *b_pointer = NULL;
    u32 *a, *b;
    u64 device_pointer;
    u32 ready, writers, published, held, value;
    const u32 first = 0x13579bdfU;
    const u32 second = 0x2468ace0U;
    const u32 replacement = 0xa5c3e719U;

    SHARED_CHECK(tgpuInit() == TGPU_SUCCESS, 1);
    for (u32 card = 0; card < SHARED_CARDS; card++) {
        SHARED_CHECK(tgpuContextCreateOnDevice(&context[card], card) ==
                     TGPU_SUCCESS, 2);
        SHARED_CHECK(tgpuMalloc(context[card], &data[card], &device_pointer,
                                sizeof(u32)) == TGPU_SUCCESS, 3);
        SHARED_CHECK(tgpuStreamCreate(context[card], &stream[card]) ==
                     TGPU_SUCCESS, 4);
        SHARED_CHECK(tgpuEventCreate(context[card], &read_event[card]) ==
                     TGPU_SUCCESS, 5);
    }
    SHARED_CHECK(tgpuHostAlloc(context[0], &host[0], &host_pointer,
                               4096, 0) == TGPU_SUCCESS, 6);
    a = host_pointer;
    for (u32 card = 1; card < SHARED_CARDS; card++) {
        SHARED_CHECK(tgpuHostRegister(context[card], &host[card], a,
                                      4096, 0) == TGPU_SUCCESS, 7);
    }
    SHARED_CHECK(tgpuHostAlloc(context[0], &b_host, &b_pointer,
                               4096, 0) == TGPU_SUCCESS, 8);
    b = b_pointer;
    SHARED_CHECK(tgpuMalloc(context[0], &b_memory, &device_pointer,
                            sizeof(u32)) == TGPU_SUCCESS, 9);
    SHARED_CHECK(tgpuStreamCreate(context[0], &b_stream) == TGPU_SUCCESS, 10);
    SHARED_CHECK(tgpuMalloc(context[1], &writer, &device_pointer,
                            sizeof(u32)) == TGPU_SUCCESS, 11);
    SHARED_CHECK(tgpuMalloc(context[2], &later, &device_pointer,
                            sizeof(u32)) == TGPU_SUCCESS, 12);
    SHARED_CHECK(tgpuEventCreate(context[2], &later_event) == TGPU_SUCCESS, 13);

    /* A held reader on card zero cannot serialize the other five readers. */
    a[0] = first;
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_HOLD, a, 1U) ==
                 TGPU_SUCCESS, 14);
    for (u32 card = 0; card < SHARED_CARDS; card++) {
        SHARED_CHECK(tgpuMemcpyAsync(context[card], data[card], 0, a,
                     sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE,
                     stream[card]) == TGPU_SUCCESS, 15);
        SHARED_CHECK(tgpuEventRecord(context[card], read_event[card],
                                     stream[card]) == TGPU_SUCCESS, 16);
    }
    for (u32 card = 1; card < SHARED_CARDS; card++) {
        SHARED_CHECK(tgpuEventSynchronize(context[card], read_event[card]) ==
                     TGPU_SUCCESS, 17);
    }
    SHARED_CHECK(tgpuEventQuery(context[0], read_event[0]) ==
                 TGPU_ERROR_NOT_READY, 18);
    SHARED_CHECK(tgpuHostFree(context[0], host[0], a) == TGPU_ERROR_BUSY, 19);
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_RELEASE, a, 1U) ==
                 TGPU_SUCCESS, 20);
    SHARED_CHECK(tgpuEventSynchronize(context[0], read_event[0]) ==
                 TGPU_SUCCESS, 21);
    for (u32 card = 0; card < SHARED_CARDS; card++) {
        value = 0;
        SHARED_CHECK(tgpuMemcpy(context[card], data[card], 0, &value,
                     sizeof(value), TGPU_MEMCPY_DEVICE_TO_HOST) ==
                     TGPU_SUCCESS && value == first, 22);
    }

    /* A physical subrange must join the original backing only after this
     * context explicitly imports it; the same pointer otherwise is unsafe. */
    {
        TgpuContext alias_context = 0;
        TgpuMemory alias_memory = 0, wide_memory = 0;
        TgpuHostMemory alias_host = 0, ordinary_host = 0;
        TgpuHostMemory rejected_host = 0;

        SHARED_CHECK(tgpuContextCreateOnDevice(&alias_context, 4) ==
                     TGPU_SUCCESS, 73);
        SHARED_CHECK(tgpuMalloc(alias_context, &alias_memory,
                                &device_pointer, sizeof(u32)) ==
                     TGPU_SUCCESS, 74);
        a[1] = 0x7182c3d4U;
        SHARED_CHECK(tgpuMemcpyAsync(alias_context, alias_memory, 0,
                     a + 1, sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE,
                     TGPU_STREAM_DEFAULT) == TGPU_ERROR_NOT_SUPPORTED, 75);
        SHARED_CHECK(tgpuHostRegister(alias_context, &alias_host, a + 1,
                     sizeof(u32), 0) == TGPU_SUCCESS, 76);
        SHARED_CHECK(tgpuMemcpyAsync(alias_context, alias_memory, 0,
                     a + 1, sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE,
                     TGPU_STREAM_DEFAULT) == TGPU_SUCCESS, 77);
        SHARED_CHECK(tgpuStreamSynchronize(alias_context,
                     TGPU_STREAM_DEFAULT) == TGPU_SUCCESS, 78);
        value = 0;
        SHARED_CHECK(tgpuMemcpy(alias_context, alias_memory, 0, &value,
                     sizeof(u32), TGPU_MEMCPY_DEVICE_TO_HOST) ==
                     TGPU_SUCCESS && value == a[1], 79);
        SHARED_CHECK(tgpuHostUnregister(alias_context, alias_host, a + 1) ==
                     TGPU_SUCCESS, 80);
        SHARED_CHECK(tgpuMalloc(context[0], &wide_memory, &device_pointer,
                     2U * 4096U) == TGPU_SUCCESS, 82);
        for (u32 index = 0; index < 2U * 4096U; index++) {
            shared_ordinary[index] = (u8)(index * 37U + 11U);
        }
        SHARED_CHECK(tgpuHostRegister(context[0], &ordinary_host,
                     shared_ordinary, 2U * 4096U, 0) == TGPU_SUCCESS, 83);
        SHARED_CHECK(tgpuHostRegister(alias_context, &rejected_host,
                     shared_ordinary + 4096U, 2U * 4096U, 0) ==
                     TGPU_ERROR_NOT_SUPPORTED && rejected_host == 0, 84);
        SHARED_CHECK(tgpuMemcpyAsync(context[0], wide_memory, 0,
                     shared_ordinary, 2U * 4096U,
                     TGPU_MEMCPY_HOST_TO_DEVICE, stream[0]) ==
                     TGPU_SUCCESS, 85);
        SHARED_CHECK(tgpuStreamSynchronize(context[0], stream[0]) ==
                     TGPU_SUCCESS, 86);
        SHARED_CHECK(tgpuHostUnregister(context[0], ordinary_host,
                     shared_ordinary) == TGPU_SUCCESS, 87);
        memset(shared_ordinary, 0, 2U * 4096U);
        SHARED_CHECK(tgpuMemcpy(context[0], wide_memory, 0,
                     shared_ordinary, 2U * 4096U,
                     TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_SUCCESS, 88);
        for (u32 index = 0; index < 2U * 4096U; index++) {
            SHARED_CHECK(shared_ordinary[index] ==
                         (u8)(index * 37U + 11U), 89);
        }
        SHARED_CHECK(tgpuFree(context[0], wide_memory) == TGPU_SUCCESS, 90);
        SHARED_CHECK(tgpuFree(alias_context, alias_memory) ==
                     TGPU_SUCCESS && tgpuContextDestroy(alias_context) ==
                     TGPU_SUCCESS, 81);
    }
    {
        TgpuContext reused_context = 0;
        TgpuMemory reused_memory = 0;
        TgpuHostMemory reused_host = 0;

        SHARED_CHECK(tgpuContextCreateOnDevice(&reused_context, 4) ==
                     TGPU_SUCCESS, 91);
        SHARED_CHECK(tgpuMalloc(reused_context, &reused_memory,
                     &device_pointer, sizeof(u32)) == TGPU_SUCCESS, 92);
        SHARED_CHECK(tgpuHostRegister(reused_context, &reused_host, a + 1,
                     sizeof(u32), 0) == TGPU_SUCCESS, 93);
        SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_HOLD, a + 1,
                                      1U << 4) == TGPU_SUCCESS, 94);
        SHARED_CHECK(tgpuMemcpyAsync(reused_context, reused_memory, 0,
                     a + 1, sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE,
                     TGPU_STREAM_DEFAULT) == TGPU_SUCCESS, 95);
        SHARED_CHECK(tgpuStreamQuery(reused_context,
                     TGPU_STREAM_DEFAULT) == TGPU_ERROR_NOT_READY, 96);
        SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_RELEASE, a + 1,
                                      1U << 4) == TGPU_SUCCESS, 97);
        SHARED_CHECK(tgpuStreamSynchronize(reused_context,
                     TGPU_STREAM_DEFAULT) == TGPU_SUCCESS, 98);
        value = 0;
        SHARED_CHECK(tgpuMemcpy(reused_context, reused_memory, 0, &value,
                     sizeof(u32), TGPU_MEMCPY_DEVICE_TO_HOST) ==
                     TGPU_SUCCESS && value == a[1], 99);
        SHARED_CHECK(tgpuHostUnregister(reused_context, reused_host, a + 1) ==
                     TGPU_SUCCESS, 100);
        SHARED_CHECK(tgpuFree(reused_context, reused_memory) ==
                     TGPU_SUCCESS && tgpuContextDestroy(reused_context) ==
                     TGPU_SUCCESS, 101);
    }

    /* The D2H writer waits for all six old reads, and the later read waits
     * for that writer even when its own card is no longer held. */
    a[0] = second;
    value = replacement;
    SHARED_CHECK(tgpuMemcpy(context[1], writer, 0, &value, sizeof(value),
                 TGPU_MEMCPY_HOST_TO_DEVICE) == TGPU_SUCCESS, 23);
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_HOLD, a,
                                  SHARED_ALL_MASK) == TGPU_SUCCESS, 24);
    for (u32 card = 0; card < SHARED_CARDS; card++) {
        SHARED_CHECK(tgpuMemcpyAsync(context[card], data[card], 0, a,
                     sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE,
                     stream[card]) == TGPU_SUCCESS, 25);
        SHARED_CHECK(tgpuEventRecord(context[card], read_event[card],
                                     stream[card]) == TGPU_SUCCESS, 26);
    }
    SHARED_CHECK(tgpuMemcpyAsync(context[1], writer, 0, a, sizeof(u32),
                 TGPU_MEMCPY_DEVICE_TO_HOST, stream[1]) == TGPU_SUCCESS, 27);
    SHARED_CHECK(tgpuMemcpyAsync(context[2], later, 0, a, sizeof(u32),
                 TGPU_MEMCPY_HOST_TO_DEVICE, stream[2]) == TGPU_SUCCESS, 28);
    SHARED_CHECK(tgpuEventRecord(context[2], later_event, stream[2]) ==
                 TGPU_SUCCESS, 29);
    SHARED_CHECK(shared_wait_snapshot(a, SHARED_CARDS, 1, &published,
                                      &held) == TGPU_SUCCESS &&
                 published == 0 && held == SHARED_ALL_MASK, 30);

    /* B uses a distinct backing and stream; it must finish during A's hold. */
    b[0] = 0x55aa33ccU;
    b[1] = 0;
    SHARED_CHECK(tgpuMemcpyAsync(context[0], b_memory, 0, b, sizeof(u32),
                 TGPU_MEMCPY_HOST_TO_DEVICE, b_stream) == TGPU_SUCCESS, 31);
    SHARED_CHECK(tgpuMemcpyAsync(context[0], b_memory, 0, b + 1,
                 sizeof(u32), TGPU_MEMCPY_DEVICE_TO_HOST, b_stream) ==
                 TGPU_SUCCESS, 32);
    SHARED_CHECK(tgpuStreamSynchronize(context[0], b_stream) ==
                 TGPU_SUCCESS && b[1] == b[0], 33);

    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_RELEASE, a,
                                  SHARED_ALL_MASK & ~(1U << 5)) ==
                 TGPU_SUCCESS, 34);
    for (u32 card = 0; card < SHARED_CARDS - 1; card++) {
        SHARED_CHECK(tgpuEventSynchronize(context[card], read_event[card]) ==
                     TGPU_SUCCESS, 35);
    }
    SHARED_CHECK(shared_snapshot(a, &ready, &writers, &published, &held) ==
                 TGPU_SUCCESS && published == 0 && held == (1U << 5) &&
                 a[0] == second, 36);
    SHARED_CHECK(tgpuEventQuery(context[2], later_event) ==
                 TGPU_ERROR_NOT_READY, 37);
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_RELEASE, a,
                                  1U << 5) == TGPU_SUCCESS, 38);
    for (u32 card = 0; card < SHARED_CARDS; card++) {
        SHARED_CHECK(tgpuStreamSynchronize(context[card], stream[card]) ==
                     TGPU_SUCCESS, 39);
    }
    SHARED_CHECK(a[0] == replacement, 40);
    for (u32 card = 0; card < SHARED_CARDS; card++) {
        value = 0;
        SHARED_CHECK(tgpuMemcpy(context[card], data[card], 0, &value,
                     sizeof(value), TGPU_MEMCPY_DEVICE_TO_HOST) ==
                     TGPU_SUCCESS && value == second, 41);
    }
    value = 0;
    SHARED_CHECK(tgpuMemcpy(context[2], later, 0, &value, sizeof(value),
                 TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_SUCCESS &&
                 value == replacement, 42);

    /* Thirty-two held copies exhaust the per-context slots.  A rejected
     * thirty-third request has no fence or host mutation and reuse succeeds. */
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_HOLD, a, 1U) ==
                 TGPU_SUCCESS, 43);
    for (u32 index = 0; index < 32; index++) {
        SHARED_CHECK(tgpuMemcpyAsync(context[0], data[0], 0, a,
                     sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE,
                     stream[0]) == TGPU_SUCCESS, 44);
    }
    {
        TgpuMemcpyAsyncRequest request = {
            .version = TGPU_UAPI_VERSION,
            .context = context[0],
            .memory = data[0],
            .kind = TGPU_MEMCPY_HOST_TO_DEVICE,
            .stream = stream[0],
            .user_ptr = (u64)a,
            .size = sizeof(u32),
            .fence_seqno = ~(u64)0,
        };
        u32 canary = a[0];
        SHARED_CHECK(sys_gpu(TGPU_OP_MEMCPY_ASYNC, &request,
                             sizeof(request)) == TGPU_ERROR_BUSY &&
                     request.fence_seqno == ~(u64)0 && a[0] == canary, 45);
    }
    SHARED_CHECK(tgpuStreamQuery(context[0], stream[0]) ==
                 TGPU_ERROR_NOT_READY, 46);
    SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_RELEASE, a, 1U) ==
                 TGPU_SUCCESS, 47);
    SHARED_CHECK(tgpuStreamSynchronize(context[0], stream[0]) ==
                 TGPU_SUCCESS, 48);
    SHARED_CHECK(tgpuMemcpyAsync(context[0], data[0], 0, a, sizeof(u32),
                 TGPU_MEMCPY_HOST_TO_DEVICE, stream[0]) == TGPU_SUCCESS &&
                 tgpuStreamSynchronize(context[0], stream[0]) ==
                 TGPU_SUCCESS, 49);
    {
        TgpuStream old_stream = stream[0];

        SHARED_CHECK(tgpuStreamDestroy(context[0], old_stream) ==
                     TGPU_SUCCESS, 102);
        SHARED_CHECK(tgpuStreamCreate(context[0], &stream[0]) ==
                     TGPU_SUCCESS && stream[0] != old_stream, 103);
        SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_HOLD, a, 1U) ==
                     TGPU_SUCCESS, 104);
        SHARED_CHECK(tgpuMemcpyAsync(context[0], data[0], 0, a,
                     sizeof(u32), TGPU_MEMCPY_HOST_TO_DEVICE,
                     stream[0]) == TGPU_SUCCESS, 105);
        SHARED_CHECK(tgpuStreamQuery(context[0], stream[0]) ==
                     TGPU_ERROR_NOT_READY, 106);
        SHARED_CHECK((int)shared_hook(GPU_WAIT_SHARED_HOST_RELEASE, a, 1U) ==
                     TGPU_SUCCESS, 107);
        SHARED_CHECK(tgpuStreamSynchronize(context[0], stream[0]) ==
                     TGPU_SUCCESS, 108);
    }

    /* Instantiate reader first, writer second, then launch in the opposite
     * order.  Executables must retain the imported backing until destroyed. */
    memset(reader_nodes, 0, sizeof(reader_nodes));
    memset(writer_nodes, 0, sizeof(writer_nodes));
    reader_nodes[0].type = TGPU_GRAPH_NODE_MEMCPY;
    reader_nodes[0].payload.memcpy.memory = later;
    reader_nodes[0].payload.memcpy.kind = TGPU_MEMCPY_HOST_TO_DEVICE;
    reader_nodes[0].payload.memcpy.user_ptr = (u64)a;
    reader_nodes[0].payload.memcpy.size = sizeof(u32);
    reader_nodes[1] = reader_nodes[0];
    reader_nodes[1].payload.memcpy.memory = data[2];
    writer_nodes[0].type = TGPU_GRAPH_NODE_MEMCPY;
    writer_nodes[0].payload.memcpy.memory = writer;
    writer_nodes[0].payload.memcpy.kind = TGPU_MEMCPY_DEVICE_TO_HOST;
    writer_nodes[0].payload.memcpy.user_ptr = (u64)a;
    writer_nodes[0].payload.memcpy.size = sizeof(u32);
    writer_nodes[1] = reader_nodes[0];
    writer_nodes[1].payload.memcpy.memory = data[1];
    SHARED_CHECK(tgpuGraphInstantiateNodes(context[2], reader_nodes, 2,
                 &reader_graph) == TGPU_SUCCESS, 50);
    SHARED_CHECK(tgpuGraphInstantiateNodes(context[1], writer_nodes, 2,
                 &writer_graph) == TGPU_SUCCESS, 51);
    SHARED_CHECK(tgpuHostFree(context[0], host[0], a) == TGPU_ERROR_BUSY, 52);
    SHARED_CHECK(tgpuHostUnregister(context[1], host[1], a) ==
                 TGPU_ERROR_BUSY &&
                 tgpuHostUnregister(context[2], host[2], a) ==
                 TGPU_ERROR_BUSY, 114);
    a[0] = second;
    SHARED_CHECK(tgpuMemcpy(context[0], data[0], 0, a, sizeof(u32),
                 TGPU_MEMCPY_HOST_TO_DEVICE) == TGPU_SUCCESS, 54);
    value = 0;
    SHARED_CHECK(tgpuMemcpy(context[0], data[0], 0, &value, sizeof(u32),
                 TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_SUCCESS &&
                 value == second, 58);
    SHARED_CHECK(tgpuHostFree(context[0], b_host, b) == TGPU_SUCCESS, 63);
    SHARED_CHECK(tgpuStreamDestroy(context[0], b_stream) == TGPU_SUCCESS,
                 65);
    SHARED_CHECK(tgpuFree(context[0], b_memory) == TGPU_SUCCESS, 66);
    SHARED_CHECK(tgpuEventDestroy(context[0], read_event[0]) ==
                 TGPU_SUCCESS, 111);
    SHARED_CHECK(tgpuStreamDestroy(context[0], stream[0]) ==
                 TGPU_SUCCESS, 112);
    SHARED_CHECK(tgpuFree(context[0], data[0]) == TGPU_SUCCESS, 113);
    SHARED_CHECK(tgpuContextDestroy(context[0]) == TGPU_SUCCESS, 53);
    SHARED_CHECK(tgpuGraphLaunchExecutable(context[1], stream[1],
                 writer_graph) == TGPU_SUCCESS, 55);
    SHARED_CHECK(tgpuGraphLaunchExecutable(context[2], stream[2],
                 reader_graph) == TGPU_SUCCESS, 56);
    SHARED_CHECK(tgpuStreamSynchronize(context[1], stream[1]) ==
                 TGPU_SUCCESS && tgpuStreamSynchronize(context[2],
                 stream[2]) == TGPU_SUCCESS, 57);
    value = 0;
    SHARED_CHECK(a[0] == replacement && tgpuMemcpy(context[2], later, 0,
                 &value, sizeof(u32), TGPU_MEMCPY_DEVICE_TO_HOST) ==
                 TGPU_SUCCESS && value == replacement, 59);
    value = 0;
    SHARED_CHECK(tgpuMemcpy(context[1], data[1], 0, &value, sizeof(u32),
                 TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_SUCCESS &&
                 value == replacement, 109);
    value = 0;
    SHARED_CHECK(tgpuMemcpy(context[2], data[2], 0, &value, sizeof(u32),
                 TGPU_MEMCPY_DEVICE_TO_HOST) == TGPU_SUCCESS &&
                 value == replacement, 110);
    SHARED_CHECK(tgpuGraphDestroyExecutable(context[1], writer_graph) ==
                 TGPU_SUCCESS && tgpuGraphDestroyExecutable(context[2],
                 reader_graph) == TGPU_SUCCESS, 60);
    SHARED_CHECK(run_shared_host_error_fixture() == 0, 161);

    for (u32 card = 1; card < SHARED_CARDS; card++) {
        SHARED_CHECK(tgpuHostUnregister(context[card], host[card], a) ==
                     TGPU_SUCCESS, 61);
    }
    SHARED_CHECK(tgpuEventDestroy(context[2], later_event) == TGPU_SUCCESS,
                 64);
    SHARED_CHECK(tgpuFree(context[1], writer) == TGPU_SUCCESS, 67);
    SHARED_CHECK(tgpuFree(context[2], later) == TGPU_SUCCESS, 68);
    for (u32 card = 1; card < SHARED_CARDS; card++) {
        SHARED_CHECK(tgpuEventDestroy(context[card], read_event[card]) ==
                     TGPU_SUCCESS, 69);
        SHARED_CHECK(tgpuStreamDestroy(context[card], stream[card]) ==
                     TGPU_SUCCESS, 70);
        SHARED_CHECK(tgpuFree(context[card], data[card]) == TGPU_SUCCESS, 71);
        SHARED_CHECK(tgpuContextDestroy(context[card]) == TGPU_SUCCESS, 72);
    }
    SHARED_CHECK(run_shared_host_frontier_fixture() == 0, 185);
    SHARED_CHECK(run_shared_host_pending_capacity_fixture() == 0, 208);
    printf("GPU_SHARED_HOST_PASS cards=6 readers=parallel raw=ordered "
           "disjoint=progress graph=ordered slots=32 lifetime=checked "
           "errors=contained frontier=513 pending=512\n");
    return 0;
}
#endif

int main(void)
{
#if RVOS_SHARED_HOST_FIXTURE
    TgpuDeviceProperties properties;
    int fixture_status = tgpuGetDeviceProperties(&properties);
    if (fixture_status == TGPU_SUCCESS) {
        fixture_status = properties.device_count == 1
                       ? run_shared_host_single_fixture()
                       : properties.device_count == 6
                       ? run_shared_host_fixture() : TGPU_ERROR_INVALID;
    }
    if (fixture_status != TGPU_SUCCESS) {
        printf("GPU_SHARED_HOST_FAIL status=%d\n", fixture_status);
    }
    sys_exit(fixture_status);
#endif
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
