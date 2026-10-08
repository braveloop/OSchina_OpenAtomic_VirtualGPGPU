/* Historical user-level observation fixture, not an S07 implementation. */
#include "tutorial.h"
#include <rvos/gpu_runtime.h>

int tutorial_lesson_07(void)
{
    const u64 page = 64ULL * 1024;
    TgpuContext context = 0;
    TgpuVaReservation reservation = 0;
    TgpuMemory memory = 0, copy_memory = 0;
    TgpuVmBindOp ops[2] = {0};
    TgpuVmStats before, after;
    TgpuVmFence map_fence = 0, protect_fence = 0, unmap_fence = 0;
    u64 address = 0, copy_va = 0;
    u32 source[32], copied[32];
    int result = -1, mapped = 0;

    for (u32 i = 0; i < 32; i++) { source[i] = 1000 + i; copied[i] = 0; }
    if (tgpuInit() != TGPU_SUCCESS ||
        tgpuContextCreate(&context) != TGPU_SUCCESS ||
        tgpuVmGetStats(context, &before) != TGPU_SUCCESS ||
        tgpuVaReserve(context, &reservation, &address, 2 * page,
                      page, 0) != TGPU_SUCCESS ||
        tgpuMemCreate(context, &memory, 2 * page) != TGPU_SUCCESS ||
        tgpuMalloc(context, &copy_memory, &copy_va,
                   sizeof(copied)) != TGPU_SUCCESS ||
        tgpuMemcpy(context, memory, page - 64, source,
                   sizeof(source), TGPU_MEMCPY_HOST_TO_DEVICE) != TGPU_SUCCESS)
        goto done;
    ops[0] = (TgpuVmBindOp){.opcode = TGPU_VM_BIND_MAP,
        .memory = memory, .permissions = TGPU_VM_READ | TGPU_VM_WRITE,
        .va = address, .size = 2 * page};
    if (tgpuVmBind(context, ops, 1, TGPU_VM_BIND_ASYNC, 0,
                   &map_fence) != TGPU_SUCCESS ||
        tgpuVmBindWait(context, map_fence) != TGPU_SUCCESS)
        goto done;
    mapped = 1;
    ops[0] = (TgpuVmBindOp){.opcode = TGPU_VM_BIND_PROTECT,
        .permissions = TGPU_VM_READ, .va = address + page, .size = page};
    if (tgpuVmBind(context, ops, 1, TGPU_VM_BIND_ASYNC, map_fence,
                   &protect_fence) != TGPU_SUCCESS ||
        tgpuVmBindWait(context, protect_fence) != TGPU_SUCCESS ||
        tgpuVmGetStats(context, &before) != TGPU_SUCCESS ||
        tgpuMemcpyD2DAsync(context, copy_memory, copy_va, memory,
                           address + page - 64, sizeof(source), 0) !=
            TGPU_SUCCESS ||
        tgpuStreamSynchronize(context, 0) != TGPU_SUCCESS ||
        tgpuMemcpy(context, copy_memory, 0, copied, sizeof(copied),
                   TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS)
        goto done;
    for (u32 i = 0; i < 32; i++) if (copied[i] != source[i]) goto done;
    if (tgpuMemcpyD2DAsync(context, memory, address + page,
                           copy_memory, copy_va, sizeof(u32), 0) !=
        TGPU_ERROR_INVALID) goto done;
    ops[0] = (TgpuVmBindOp){.opcode = TGPU_VM_BIND_PROTECT,
        .permissions = TGPU_VM_READ, .va = address, .size = page};
    ops[1] = (TgpuVmBindOp){.opcode = TGPU_VM_BIND_MAP,
        .memory = memory, .permissions = TGPU_VM_READ,
        .va = address, .size = page};
    if (tgpuVmBind(context, ops, 2, TGPU_VM_BIND_ASYNC, protect_fence,
                   &unmap_fence) != TGPU_ERROR_BUSY ||
        tgpuVmGetStats(context, &after) != TGPU_SUCCESS ||
        after.page_table_publishes != before.page_table_publishes ||
        after.vma_count != before.vma_count ||
        tgpuMemcpyD2DAsync(context, copy_memory, copy_va, memory,
                           address + page - 64, sizeof(source), 0) !=
            TGPU_SUCCESS ||
        tgpuStreamSynchronize(context, 0) != TGPU_SUCCESS ||
        tgpuMemcpy(context, copy_memory, 0, copied, sizeof(copied),
                   TGPU_MEMCPY_DEVICE_TO_HOST) != TGPU_SUCCESS)
        goto done;
    for (u32 i = 0; i < 32; i++) if (copied[i] != source[i]) goto done;
    printf("CH07 CHECK cross-page=32 readonly-denied=1 rollback-publishes=%ld\n",
           after.page_table_publishes);
    result = 0;
done:
    if (mapped) {
        ops[0] = (TgpuVmBindOp){.opcode = TGPU_VM_BIND_UNMAP,
            .va = address, .size = 2 * page};
        if (tgpuVmBind(context, ops, 1, TGPU_VM_BIND_ASYNC,
                       protect_fence ? protect_fence : map_fence,
                       &unmap_fence) != TGPU_SUCCESS ||
            tgpuVmBindWait(context, unmap_fence) != TGPU_SUCCESS) result = -1;
    }
    if (copy_memory && tgpuFree(context, copy_memory) != TGPU_SUCCESS)
        result = -1;
    if (memory && tgpuMemDestroy(context, memory) != TGPU_SUCCESS) result = -1;
    if (reservation && tgpuVaFree(context, reservation) != TGPU_SUCCESS)
        result = -1;
    if (context && tgpuContextDestroy(context) != TGPU_SUCCESS) result = -1;
    return result;
}
