#include <rvos/gpu_runtime.h>
#include <rvos/gpu_kernels.h>
#include <rvos/syscall.h>
#include <rvos/string.h>

#define VECTOR_COUNT 32U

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

int main(void)
{
    int status = run_umd_test();

    if (status != 0) {
        printf("GPU UMD FAIL status=%d\n", status);
    }
    sys_exit(status);
}
