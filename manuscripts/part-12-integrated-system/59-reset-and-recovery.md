# 第59章：GPU Reset与恢复实现

配套程序：U58；运行时使用 `UNIT=58`。

[U57](58-fast-mapping-cache.md) 将 Fast 映射命中限定在身份和代际内；U58 用 reset 检查旧工作终止与新任务复用。累计门禁覆盖运行中 SIMT、Copy 连续前缀、排队 Graph、准备态 Fast hold 和重置后的负载。Fast 证据限定为 prepared hold 取消与新负载成功；设备等级维持 26，累计标记数为 59。

```bash
make -C examples/tutorial run UNIT=58 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=58 PROFILE=reference DEVICES=6
make -C examples/tutorial build UNIT=58 PROFILE=development
```

核心问题是“旧工作如何稳定失败、新工作如何继续成功”。Copy 允许 reset 前已经写入的连续前缀，但不允许乱序字节、后续追加或旧 Fence 从错误翻回成功。测试不靠睡眠猜测竞态，而以 Ring reset、quiet、重复等待与资源复用作为观察点。

## 一、旧工作的终态

### 1. Copy 测试的所有者

`examples/tutorial/tests/units/u58.c` 第 1–30 行：

```c
#include "tu_contract.h"
#include "bo.h"

static int copy_reset(void)
{
    TuTask owner = {.slot = 0U, .generation = 0x5600U};
    TuBoTransfer transfer = {0};
    DmaBuffer page = {0};
    u64 context = 0, bo = 0, old_seq = 0;
    u32 peer_generation = 0;
    volatile u32 *peer = NULL;
    int result = -1;

    if (tu_device_count > 1U) {
        peer = (volatile u32 *)tu_devices[1].bar[0].addr;
        peer_generation = peer[GPGPU_REG_RESET_GENERATION / 4U];
    }
    if (tu_bo_rebase_idle_card(0U) ||
        tu_context_create(&owner, 0U, &context) != TU_UAPI_OK ||
        tu_bo_create(&owner, context, TU_BO_GRANULARITY, &bo) != TU_UAPI_OK ||
        dma_alloc_pages(0, &page) != 0)
        goto done;
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i)
        ((u8 *)page.cpu_addr)[i] = 0x3cU;
    if (tu_bo_transfer_begin(&owner, context, bo, 0U, page.phys_addr,
                             TU_DMA_PAGE_BYTES, false, &transfer) != TU_UAPI_OK ||
        tu_bo_transfer_wait(&transfer) != TU_UAPI_OK || !transfer.quiet)
        goto done;
    tu_bo_transfer_end(&transfer);
    memset(page.cpu_addr, 0xa5, TU_DMA_PAGE_BYTES);
```

固定 Task、Context、BO 与一页 bounce 同属一次测试。六卡时先记住未重置卡的 generation。这样后面能区分目标卡恢复与误伤邻卡。

### 2. 前缀与终态

`examples/tutorial/tests/units/u58.c` 第 31–60 行：

```c
    if (tu_bo_transfer_begin(&owner, context, bo, 0U, page.phys_addr,
                             TU_DMA_PAGE_BYTES, true, &transfer) != TU_UAPI_OK)
        goto done;
    old_seq = transfer.seqno;
    if (tu_ring_reset(transfer.ring) != 0 ||
        tu_bo_transfer_wait(&transfer) != TU_UAPI_EXECUTION ||
        !transfer.quiet ||
        tu_ring_wait(transfer.ring, old_seq) == 0 ||
        tu_ring_wait(transfer.ring, old_seq) == 0)
        goto done;
    tu_bo_transfer_end(&transfer);
    /* A reset may preserve a copied prefix.  It may not expose bytes from
     * any unrelated command, nor append to the prefix after quiet ACK. */
    bool poison_seen = false;
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i) {
        u8 value = ((u8 *)page.cpu_addr)[i];
        if (value == 0xa5U)
            poison_seen = true;
        else if (poison_seen || value != 0x3cU)
            goto done;
    }
    if (peer && peer[GPGPU_REG_RESET_GENERATION / 4U] != peer_generation)
        goto done;
    if (tu_bo_destroy(&owner, context, bo) != TU_UAPI_OK ||
        tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    bo = context = 0;
    result = 0;
done:
    if (transfer.submitted && transfer.quiet)
```

H2D 先写入统一字节，再以 poison 填回宿主页。D2H 提交后立刻 reset，不依赖睡眠时长。旧 seq 连续两次等待都必须失败。

### 3. 资源释放与矩阵

`examples/tutorial/tests/units/u58.c` 第 61–98 行：

```c
        tu_bo_transfer_end(&transfer);
    if (bo)
        (void)tu_bo_destroy(&owner, context, bo);
    if (context)
        (void)tu_context_destroy(&owner, context);
    if (page.cpu_addr)
        dma_free_pages(&page);
    tu_task_release(&owner);
    return result;
}

/* Each existing probe owns its resources and proves a different reset edge.
 * Replaying them in one boot also tests that their retired handles and
 * generations cannot poison the next owner. */
int tu_test_unit58(void)
{
    if (tu_test_unit11() != 0) {
        tu_puts("TU U58 FAIL phase=running-simt\n");
        return -1;
    }
    if (copy_reset() != 0) {
        tu_puts("TU U58 FAIL phase=copy-terminal\n");
        return -1;
    }
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card))
            return -1;
    if (tu_test_unit44() != 0) {
        tu_puts("TU U58 FAIL phase=host-staged-abort\n");
        return -1;
    }
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card))
            return -1;
    if (tu_test_unit42() != 0) {
        tu_puts("TU U58 FAIL phase=queued-graph\n");
        return -1;
    }
```

Copy 的可见结果只能是已拷贝前缀加原 poison 后缀。资源释放只在 quiet 后进行。SIMT、Graph、Fast 的旧探针随后在同一启动周期重放。

### 4. 运行中的 SIMT

`examples/tutorial/tests/units/u11.c` 第 135–164 行：

```c
    mmio_acquire();
    worker0 = *tu_unit_reg(ring, TU_REG_WORKER0_JOBS);
    worker1 = *tu_unit_reg(ring, TU_REG_WORKER1_JOBS);
    completed = *tu_unit_reg(ring, TU_REG_CTA_COMPLETIONS);
    if (worker0 != (grid + 1U) / 2U || worker1 != grid / 2U ||
        completed != grid ||
        *tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES) !=
            aborted_before) {
        tu_u09_diag("workers", card, grid, block, 0U, 0U,
                     grid, completed);
        return -1;
    }
    for (u32 spin = 0; spin < 1000000U &&
         tu_irq_count(card) == irq_before; ++spin)
        __asm__ volatile("nop");
    if (tu_irq_count(card) == irq_before) {
        tu_u09_diag("irq", card, grid, block, 0U, 0U,
                     1U, 0U);
        return -1;
    }
    return tu_u09_check_output(ring, page, card, grid, block,
                               round, long_program);
}

/* Reset has acknowledged the old workers before this bounded observation. */
static int tu_u09_check_quiet_output(TuRing *ring, DmaBuffer *page)
{
    u32 output[TU_U09_MAX_BLOCK];

    for (u32 cta = 0; cta < TU_U09_MAX_GRID; ++cta) {
```

原 U11 使用实际 Worker 任务而非空队列。进入重置边界前记录执行状态。U58 复用这个已验证的确定性探针。

### 5. 旧代任务取消

`examples/tutorial/tests/units/u11.c` 第 165–194 行：

```c
        u64 at = (u64)cta * TU_U09_MAX_BLOCK * sizeof(u32);

        for (u32 tid = 0; tid < TU_U09_MAX_BLOCK; ++tid)
            output[tid] = TU_U09_SENTINEL;
        if (tu_unit_copy(ring, page, TU_U09_OUTPUT + at, output,
                         sizeof(output), false) != 0)
            return -1;
    }
    for (u32 pass = 0; pass < 2U; ++pass) {
        for (u32 cta = 0; cta < TU_U09_MAX_GRID; ++cta) {
            u64 at = (u64)cta * TU_U09_MAX_BLOCK * sizeof(u32);

            if (tu_unit_copy(ring, page, TU_U09_OUTPUT + at, output,
                             sizeof(output), true) != 0)
                return -1;
            for (u32 tid = 0; tid < TU_U09_MAX_BLOCK; ++tid) {
                if (output[tid] == TU_U09_SENTINEL)
                    continue;
                tu_u09_diag("late write", 0U, TU_U09_MAX_GRID,
                             TU_U09_MAX_BLOCK, cta, tid,
                             TU_U09_SENTINEL, output[tid]);
                return -1;
            }
        }
    }
    return 0;
}

static int tu_u09_fault(TuRing *ring, DmaBuffer *page)
{
```

重置会让旧 generation 的任务成为终态错误。后续完成不得覆盖该状态。这个检查与 Copy 前缀语义互相独立。

### 6. Ring 重建

`examples/tutorial/tests/units/u11.c` 第 195–224 行：

```c
    u64 old_completed, seqno;

    if (tu_u09_prepare(ring, page, 0U, 2U, 128U, 33U) != 0)
        return -1;
    old_completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                                   GPGPU_REG_COMPLETED_SEQ_HI);
    if (tu_dispatch_launch_geometry(ring, TU_U09_FAULT, TU_U09_ARGS,
                                    2U, 128U, 1028U, &seqno) != 0 ||
        tu_unit_expect_fault(ring, seqno, old_completed,
                             GPGPU_ERR_KERNEL_FAULT) != 0)
        return -1;
    return tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
}

static int tu_u09_cancel(TuRing *ring, DmaBuffer *page)
{
    u32 observed = 0;

    for (u32 attempt = 0; attempt < 16U; ++attempt) {
        u32 before, after;
        u64 seqno;

        if (tu_u09_prepare(ring, page, 0U, 16U, 128U,
                           100U + attempt) != 0)
            return -1;
        mmio_acquire();
        before = *tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES);
        if (tu_dispatch_launch_geometry(ring, TU_U09_CANCEL, TU_U09_ARGS,
                                        16U, 128U, 1028U, &seqno) != 0)
            return -1;
```

重置之后重新初始化 Ring 是资源复用的前提。旧 seq 不应被新环误认。把初始化放在可观察的边界上便于定位失败。

## 二、复制环与静止边界

### 7. 其他卡隔离

`examples/tutorial/tests/units/u11.c` 第 225–254 行：

```c
        for (u32 spin = 0; spin < 1000000U &&
             !(*tu_unit_reg(ring, GPGPU_REG_GLOBAL_STATUS) &
               GPGPU_STATUS_BUSY); ++spin)
            __asm__ volatile("nop");
        if (tu_ring_reset(ring) != 0)
            return -1;
        mmio_acquire();
        after = *tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES);
        if ((after != before && after != before + 1U) ||
            tu_ring_wait(ring, seqno) == 0)
            return -1;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0)
            return -1;
        mmio_acquire();
        if (*tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES) != after)
            return -1;
        if (after == before + 1U) {
            if (tu_u09_check_quiet_output(ring, page) != 0)
                return -1;
            mmio_acquire();
            if (*tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES) !=
                after)
                return -1;
            observed = 1U;
            break;
        }
    }
    if (!observed) {
        tu_puts("TU U11 DIAG cancellation not observed in 16 attempts\n");
```

测试逐卡确认自身恢复。多卡状态不能因为一张卡的 reset 被全部抹掉。六卡门禁因此比单卡多覆盖一层错误传播。

### 8. 新任务可完成

`examples/tutorial/tests/units/u11.c` 第 255–284 行：

```c
        return -1;
    }
    return tu_u09_positive(ring, page, 0U, 16U, 128U, 500U, true);
}

int tu_test_unit11(void)
{
    static const u32 grids[] = {1U, 2U, 7U, 16U};
    static const u32 blocks[] = {32U, 64U, 128U};
    u64 code_bytes = (u64)(tu_gpu_worker_dispatch_end -
                           tu_gpu_worker_dispatch_start);
    u64 cancel_bytes = (u64)(tu_gpu_worker_cancel_end -
                             tu_gpu_worker_cancel_start);
    u64 fault_bytes = (u64)(tu_gpu_worker_fault_end -
                            tu_gpu_worker_fault_start);
    DmaBuffer page = {0};
    u32 count = 0;
    int result = -1;

    if (!code_bytes || code_bytes > TU_DMA_PAGE_BYTES ||
        (code_bytes & 3U) || !cancel_bytes ||
        cancel_bytes > TU_DMA_PAGE_BYTES || (cancel_bytes & 3U) ||
        !fault_bytes || fault_bytes > TU_DMA_PAGE_BYTES ||
        (fault_bytes & 3U) ||
        (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT) ||
        dma_alloc_pages(0, &page) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &tu_u09_rings[card];

```

旧任务失败之后还要提交新任务并等待成功。仅看到 reset 返回并不表示系统恢复。新的 Fence 与 IRQ 路径在此重新走通。

### 9. Copy lease 建立

`examples/tutorial/reference/kernel/bo.c` 第 374–403 行：

```c
static int tu_bo_transfer_begin_inner(TuTask *owner, u64 context_handle,
                                       u64 handle, u64 offset,
                                       u64 guest_phys, u32 bytes,
                                       bool from_vram,
                                       TuBoTransfer *transfer,
                                       bool module_params)
{
    TuContext *context;
    TuBo *bo;
    u64 seqno;
#if TU_HAS_UNIT_36
    TuEngineTicket engine_ticket = {0};
#endif
    int status;

    if (!transfer || !bytes || bytes > TU_DMA_PAGE_BYTES ||
        guest_phys < KERNBASE || guest_phys >= PHYSTOP ||
        bytes > PHYSTOP - guest_phys ||
        bytes > TU_DMA_PAGE_BYTES - (guest_phys & (TU_DMA_PAGE_BYTES - 1U)))
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
#if TU_HAS_UNIT_29 || TU_HAS_UNIT_17
    if ((bo->role != (module_params ? TU_BO_ROLE_MODULE_PARAMS :
```

传输先取得所有者与 BO 的有效引用。没有这个持有，reset 与释放可能使 Copy 访问悬空对象。长度和方向在提交前验证。

### 10. 传输提交边界

`examples/tutorial/reference/kernel/bo.c` 第 404–433 行：

```c
                                      TU_BO_ROLE_PUBLIC)
#if TU_HAS_UNIT_17
         && (module_params || bo->role != TU_BO_ROLE_POOL)
#endif
         ) ||
        (module_params && !tu_gpu_vm_external_busy(context))) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#else
    (void)module_params;
#endif
#if TU_HAS_UNIT_17
    if (bo->role == TU_BO_ROLE_POOL) {
        status = tu_pool_span_check(bo->pool, context, offset, bytes);
        if (status != TU_UAPI_OK) {
            tu_context_put(context);
            return status;
        }
    }
#endif
#if TU_HAS_UNIT_26
    if (!module_params && tu_gpu_vm_external_busy(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
#if TU_HAS_UNIT_33
    status = tu_bo_dma_span_check(bo, offset, bytes);
    if (status != TU_UAPI_OK) {
```

设备票据一旦发布，失败路径必须用终态收口。U58 从实际 Ring 读取 seq，并以此匹配完成或故障水位。poison 页在提交前准备好，失败后检查其保留状态。

### 11. 等待与 quiet

`examples/tutorial/reference/kernel/bo.c` 第 713–742 行：

```c
int tu_bo_transfer_begin(TuTask *owner, u64 context_handle, u64 handle,
                         u64 offset, u64 guest_phys, u32 bytes,
                         bool from_vram, TuBoTransfer *transfer)
{
    return tu_bo_transfer_begin_inner(owner, context_handle, handle,
                                       offset, guest_phys, bytes, from_vram,
                                       transfer, false);
}

int tu_bo_transfer_wait(TuBoTransfer *transfer)
{
    if (!transfer || !transfer->submitted || !transfer->bo)
        return TU_UAPI_INVALID;
    if (tu_ring_wait(transfer->ring, transfer->seqno) == 0) {
        transfer->quiet = true;
        return TU_UAPI_OK;
    }
#if TU_HAS_UNIT_35
    if (tu_ring_recover(transfer->ring) == 0)
#else
    if (tu_ring_init(transfer->ring, transfer->ring->card,
                     transfer->ring->offset,
                     transfer->ring->entries) == 0)
#endif
        transfer->quiet = true;
    return TU_UAPI_EXECUTION;
}

void tu_bo_transfer_end(TuBoTransfer *transfer)
{
```

等待返回状态和安静确认是两个独立条件。旧代错误不能被再次等待改写为成功。若环需要重建，代码显式处理而不默默复用脏状态。

### 12. 传输结束状态

`examples/tutorial/reference/kernel/bo.c` 第 743–772 行：

```c
    if (!transfer || !transfer->submitted || !transfer->quiet ||
        !transfer->bo || !transfer->bo->references
#if TU_HAS_UNIT_17
        || !transfer->bo->transfer_refs
#endif
        )
        panic("tutorial BO transfer not quiet");
    --transfer->bo->references;
#if TU_HAS_UNIT_17
    --transfer->bo->transfer_refs;
#endif
    transfer->submitted = false;
    transfer->bo = NULL;
}

int tu_bo_copy_user(TuTask *owner, u64 context_handle, u64 handle,
                    u64 offset, u64 user_va, u64 bytes, u32 direction)
{
    TuContext *context;
    TuBo *bo;
    u64 done = 0;
    int status;

    if (!owner || !bytes || (direction != TU_BO_COPY_H2D &&
                             direction != TU_BO_COPY_D2H))
        return TU_UAPI_INVALID;
    if (user_va > ~0ULL - bytes)
        return TU_UAPI_FAULT;
    if (tu_user_access(&owner->user_table, user_va, bytes,
                       direction == TU_BO_COPY_H2D ? PTE_R : PTE_W) != 0)
```

只有完成收口才可释放传输持有。U58 在成功 H2D 和错误 D2H 两种情况下都检查 quiet。这样可避免被取消操作泄漏 BO 引用。

## 三、任务流与图恢复

### 13. Ring 状态观察

`examples/tutorial/reference/kernel/ring.c` 第 85–114 行：

```c
    error = *tu_reg(ring, GPGPU_REG_ERROR_STATUS);
    fault = tu_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                      GPGPU_REG_FAULT_SEQ_HI);
    if (ring->active_d2d_seq &&
        ring->active_d2d_generation == generation) {
        if (error || fault)
            ring->sticky_d2d_fault = true;
        return -1; /* Only the owning poll retires this accepted command. */
    }
    if (ring->sticky_d2d_fault || (status & GPGPU_STATUS_BUSY))
        return -1;
#if TU_HAS_UNIT_36
    if (*tu_reg(ring, TU_REG_ENGINE_WINDOW_USED))
        return -1; /* A quiet fault still owns accepted engine records. */
#endif
    return tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
}
#if TU_HAS_UNIT_53
/* Fixed direct probes may Reset this card after the KMD BO ring last ran.
 * Rebase only a quiet, stale generation; retain the normal fault checks. */
int tu_ring_rebase_if_idle(TuRing *ring)
{
    if (!ring || !ring->card)
        return -1;
    if (*tu_reg(ring, GPGPU_REG_RESET_GENERATION) == ring->generation)
        return 0;
    return tu_ring_recover(ring);
}
#endif
#endif
```

Ring 管理提交与完成的单调序列。重置后的旧序号不属于新一代。若复用同一数值也必须用代数区分。

### 14. Ring 初始化

`examples/tutorial/reference/kernel/ring.c` 第 115–144 行：

```c

int tu_ring_init(TuRing *ring, const TuPciDevice *card, u64 offset,
                 u32 entries)
{
    u16 command;

    if (!ring || !card || entries < GPGPU_RING_MIN_ENTRIES ||
        entries > GPGPU_RING_MAX_ENTRIES || (entries & (entries - 1U)) ||
        (offset & (GPGPU_CMD_SIZE - 1U)) ||
        offset > card->bar[2].size ||
        (u64)entries * GPGPU_CMD_SIZE > card->bar[2].size - offset ||
        offset + (u64)entries * GPGPU_CMD_SIZE > TU_MAPPED_VRAM_SIZE)
        return -1;
    ring->card = card;
    ring->offset = offset;
    ring->entries = entries;
    if (tu_ring_reset(ring) != 0)
        return -1;
    command = tu_config_command(card);
    tu_set_config_command(card, command | PCI_CMD_MEM_SPACE |
                                 PCI_CMD_BUS_MASTER);
    if (!(tu_config_command(card) & PCI_CMD_BUS_MASTER))
        return -1;
    *tu_reg(ring, GPGPU_REG_RING_BASE_LO) = (u32)offset;
    *tu_reg(ring, GPGPU_REG_RING_BASE_HI) = (u32)(offset >> 32);
    *tu_reg(ring, GPGPU_REG_RING_SIZE) = entries;
    *tu_reg(ring, GPGPU_REG_RING_CTRL) = GPGPU_RING_ENABLE;
    *tu_reg(ring, GPGPU_REG_IRQ_ENABLE) = GPGPU_IRQ_DMA_DONE |
                                          GPGPU_IRQ_ERROR
#if TU_STAGE >= 4
```

初始化会重新建立设备可见的队列位置。U58 在空闲卡上显式 rebase，解决前驱重置留下的旧软件 Ring。重建只有在相关工作安静后安全。

### 15. 提交序号

`examples/tutorial/reference/kernel/ring.c` 第 145–174 行：

> **示意片段**：15. 提交序号 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
                                          | GPGPU_IRQ_KERNEL_DONE
#endif
                                          ;
    mmio_mb();
    return *tu_reg(ring, GPGPU_REG_RING_SIZE) == entries ? 0 : -1;
}

#if TU_UNIT >= 29
static int tu_ring_submit_common(TuRing *ring, const GPGPUCommand *request,
                                  u64 *seqno, TuEngineTicket *ticket,
                                  bool ordered)
#else
int tu_ring_submit(TuRing *ring, const GPGPUCommand *request, u64 *seqno)
#endif
{
    GPGPUCommand command;
    u32 head;
#if TU_UNIT >= 29
    u32 head_again, used, used_again;
    u64 completed;
    u32 engine;
#endif

    if (!ring || !ring->card || !request || !seqno ||
        request->version != GPGPU_CMD_VERSION)
        return -1;
    if (request->opcode == GPGPU_CMD_DMA) {
        if ((request->flags & ~GPGPU_CMD_FLAG_DMA_FROM_VRAM) ||
            !request->grid_dim[0] ||
            request->grid_dim[0] > TU_DMA_PAGE_BYTES ||
```

序号来自真实设备命令流。测试先保存旧序号再 reset，避免凭固定常量判断。重复等待验证终态稳定性。

### 16. Task 退出收口

`examples/tutorial/reference/kernel/task.c` 第 345–374 行：

```c
    return 0;
}

void tu_task_release(TuTask *task)
{
    if (!task)
        return;
#if TU_HAS_UNIT_18
    /* Cancel queued controls, then require all peer jobs and refs quiet. */
    if (tu_stream_cancel_owner(task) != TU_UAPI_OK)
        panic("tutorial Stream exit cancellation failed");
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot)
        if (!tu_stream_owner_quiet(&tu_tasks[slot]))
            panic("tutorial peer Stream cleanup not quiet");
#endif
#if TU_HAS_UNIT_29
    if (tu_bo_owner_preflight(task) != TU_UAPI_OK)
        panic("tutorial private DMA remains unquiet");
#endif
#if TU_HAS_UNIT_27
    /* Borrowed handles do not replace the real per-object owner teardown. */
    while (task->current_depth)
        task->current_contexts[--task->current_depth] = 0;
#endif
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_async_cancel_owner(task) != TU_UAPI_OK)
        panic("tutorial async bind cleanup not quiet");
#if TU_HAS_UNIT_38
    if (tu_graph_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Graph cleanup not quiet");
#endif
#if TU_HAS_UNIT_31
```

Task 释放前会取消属于自身的异步工作。取消不是立即释放页表，而是先等安静。U58 的新 Task 因此不应继承旧 owner 的引用。

### 17. 页与对象的寿命

`examples/tutorial/reference/kernel/task.c` 第 375–404 行：

```c
    if (tu_event_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Event cleanup not quiet");
#endif
#if TU_HAS_UNIT_33
    if (tu_pin_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial host pin cleanup not quiet");
#endif
#if TU_HAS_UNIT_29
    if (tu_module_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Module cleanup not quiet");
#endif
    if (tu_fence_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial fence cleanup not quiet");
#endif
#if TU_HAS_UNIT_18
    if (tu_stream_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Stream cleanup not quiet");
#endif
#if TU_HAS_UNIT_17
    if (tu_pool_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Pool cleanup not quiet");
#endif
#if TU_HAS_UNIT_19
    if (tu_managed_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Managed cleanup not quiet");
#endif
#if TU_HAS_UNIT_16
    if (tu_gpu_vm_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial GPUVM owner cleanup not quiet");
#endif
```

用户页、陷入栈和 GPU 对象只有在不再被 Worker 触碰时才回收。U58 不跳过这个收口边界。资源复用是寿命正确性的间接证明。

### 18. 调度器取消

`examples/tutorial/reference/kernel/task.c` 第 630–659 行：

```c
                counted[slot] = true;
                ++*exited;
            }
        }
        for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
            TuTask *task = &tu_tasks[slot];

            if (task->state != TU_TASK_READY)
                continue;
            runnable = true;
            task->state = TU_TASK_RUNNING;
            tu_running = task;
            __switch((TaskContext *)&tu_scheduler_context,
                     (TaskContext *)&task->switch_context);
            tu_running = NULL;
            if (task->state == TU_TASK_EXITED) {
                if (tu_stream_cancel_owner(task) != TU_UAPI_OK ||
                    tu_gpu_vm_async_cancel_owner(task) != TU_UAPI_OK)
                    result = -1;
                if (task->exit_status) {
                    tu_puts("TU USER EXIT FAIL unit=");
                    tu_print_dec(unit);
                    tu_puts(" slot=");
                    tu_print_dec(slot);
                    tu_puts(" exit_status=");
                    tu_print_dec(task->exit_status);
                    tu_puts("\n");
                }
            }
        }
```

调度器在 Task 退出后调用 Stream 与 VM 的 owner cancellation。它随后等待安静再统计退出数。U60 会进一步用两个 Task 走这条真实路径。

## 四、Fast状态与隔离

### 19. Stream owner 定位

`examples/tutorial/reference/kernel/stream.c` 第 1160–1189 行：

```c
        || card->copy_job
#endif
        )
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active && tu_streams[i].device == device &&
            tu_streams[i].count)
            return TU_UAPI_BUSY;
    status = tu_module_job_prepare(owner, context_handle, function, params,
                                    param_bytes, grid, block, shared_bytes,
                                    &job, &device);
    if (status != TU_UAPI_OK)
        return status;
    card = &tu_stream_cards[device];
    /* One hart: no queue can interleave after the preflight. */
    card->sync_job = job;
    card->sync_owner = owner;
    card->active_job = job;
    status = tu_module_job_start(job);
    if (status == TU_UAPI_BUSY)
        panic("tutorial synchronous Module workspace busy");
    for (u32 spin = 0; spin < 20000000U; ++spin) {
        if (tu_stream_progress() != TU_UAPI_OK)
            return TU_UAPI_EXECUTION; /* Keep the Job on unknown quiet. */
        status = tu_module_job_poll(job);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status == TU_UAPI_NOT_READY)
        return TU_UAPI_TIMEOUT; /* Keep the Job and both holds live. */
```

Stream 的 owner 身份来自 Task 槽与 generation。相同整数 handle 不应跨 owner 生效。取消过程要覆盖仍在队列中的工作。

### 20. 取消后安静

`examples/tutorial/reference/kernel/stream.c` 第 1190–1219 行：

```c
    if (tu_module_job_reap(job, &result) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION; /* Retain card ownership on unknown quiet. */
    card->active_job = 0;
    card->sync_job = 0;
    card->sync_owner = NULL;
    return result;
}
#endif

int tu_stream_cancel_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];
        TuStreamCard *card;
        u32 keep;

        if (!stream->active || stream->owner_slot != owner->slot ||
            stream->owner_generation != owner->generation)
            continue;
        card = &tu_stream_cards[stream->device];
        keep = card->active_stream == stream ? 1U : 0U;
#if TU_HAS_UNIT_36
        if (card->copy_stream == stream)
            keep = 1U;
#endif
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
        stream->closing = true;
        tu_stream_cancel_suffix(stream, keep, TU_UAPI_CANCELLED, true);
#else
```

取消所有者时保留其他 Task 的 Stream。无关任务继续完成是隔离要求。仅清空全局队列会掩盖这个性质。

### 21. Graph 队列边界

`examples/tutorial/tests/units/u42.c` 第 340–369 行：

```c
        result = -1;
    if (!result &&
        (tu_managed_cpu_fault(&fixture->owner,
                               fixture->managed_va, false) != TU_UAPI_OK ||
         tu_managed_free(&fixture->owner,
                          fixture->managed) != TU_UAPI_OK))
        result = -1;
    if (!result)
        fixture->managed = 0;
    return result ? fail("managed-replay", fixture->card, (int)phase) : 0;
}

static int queued_exit(TuU40Fixture *fixture)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card].bar[0].addr;
    u64 retired;
    u32 tail;
    int status;

    if (tu_graph_instantiate(&fixture->owner, fixture->graph[0],
                              &fixture->exec) != TU_UAPI_OK ||
        !fixture->exec)
        return fail("exit-instantiate", fixture->card, -1);
    /* Instantiate zeroes private parameter BOs through DMA.  Enqueue must
     * not submit either the active prefix or the queued suffix itself. */
    tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    retired = fixture->exec;
    status = tu_graph_launch(&fixture->owner, fixture->exec,
                              fixture->stream);
    if (status != TU_UAPI_OK)
```

U42 先制造真实 Graph Exec 与队列命令。U58 重放它，验证模板与在途银行的寿命。Graph 的已提交与排队阶段需要分别观察。

### 22. Graph 销毁语义

`examples/tutorial/tests/units/u42.c` 第 370–399 行：

```c
        return fail("exit-active-launch", fixture->card, status);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("exit-active-enqueue-tail", fixture->card, -1);
    if (tu_stream_progress() != TU_UAPI_OK)
        return fail("exit-active-start", fixture->card, -1);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] == tail)
        return fail("exit-active-submit", fixture->card, -1);
    tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_graph_launch(&fixture->owner, fixture->exec,
                              fixture->stream);
    if (status != TU_UAPI_OK)
        return fail("exit-queued-launch", fixture->card, status);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("exit-queued-enqueue-tail", fixture->card, -1);
    status = tu_stream_cancel_owner(&fixture->owner);
    if (status != TU_UAPI_OK)
        return fail("exit-stream-cancel", fixture->card, status);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("exit-stream-cancel-tail", fixture->card, -1);
    status = tu_graph_drop_owner(&fixture->owner);
    if (status != TU_UAPI_BUSY || tu_stream_owner_quiet(&fixture->owner))
        return fail("exit-active-hold", fixture->card, status);
    for (u32 attempt = 0; attempt < U42_PROGRESS_LIMIT; ++attempt) {
        if (tu_stream_owner_quiet(&fixture->owner))
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("exit-active-progress", fixture->card, -1);
    }
    if (!tu_stream_owner_quiet(&fixture->owner))
        return fail("exit-active-timeout", fixture->card, -1);
```

模板销毁不代表已提交命令可以访问已释放内存。U42 等待队列收口并检查结果。U58 在 reset 后再次执行这一路径。

### 23. Fast 预备 hold

`examples/tutorial/tests/units/u56.c` 第 1–30 行：

```c
#include "tu_test_support.h"
#include "tu_engine_abi.h"
#include "tu_device_abi.h"
#include "context.h"
#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "module.h"
#include "task.h"

static int prepared_hold(u32 card)
{
    static const u32 image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                 TU_FAST_GEMV, 0U};
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    static const u32 params[7] = {0x40000U, 0x40040U, 0x40050U,
                                  0x40060U, 4U, 4U, 1U};
    TuTask owner = {0};
    u64 context = 0, bo = 0, va = 0, module = 0, function = 0, job = 0;
    u32 device = ~0U;
    int result = -1;

    owner.slot = 0U;
    owner.generation = 0x5400U + card;
    if (tu_context_create(&owner, card, &context) != TU_UAPI_OK ||
        tu_bo_create(&owner, context, 65536U, &bo) != TU_UAPI_OK ||
        tu_gpuva_reserve(&owner, context, 0x40000U,
                          65536U, &va) != TU_UAPI_OK ||
        tu_gpu_vm_map(&owner, context, va, bo, 0U, 65536U,
                       TU_VM_ACCESS_R | TU_VM_ACCESS_W) != TU_UAPI_OK ||
```

U56 的 prepared Fast job 持有模块和 BO；U58 在 reset 取消准备态作业后要求这些引用释放，再运行新负载检查代际隔离。正在执行的 Fast Worker 由原有 quiet 与完成边界收口，本固定探针选择可确定观测的准备态窗口。

### 24. 取消后重建

`examples/tutorial/tests/units/u56.c` 第 31–60 行：

```c
        tu_module_load(&owner, context, image, sizeof(image),
                       sizeof(params), 0U, &module) != TU_UAPI_OK ||
        tu_module_function_get(&owner, module, main_name,
                               &function) != TU_UAPI_OK ||
        tu_module_job_prepare(&owner, context, function, params,
                              sizeof(params), 1U, 32U, 0U,
                              &job, &device) != TU_UAPI_OK ||
        device != card ||
        tu_module_unload(&owner, module) != TU_UAPI_BUSY ||
        tu_bo_destroy(&owner, context, bo) != TU_UAPI_BUSY ||
        tu_module_job_cancel(job) != TU_UAPI_OK ||
        tu_module_unload(&owner, module) != TU_UAPI_OK ||
        tu_gpu_vm_unmap(&owner, context, va, 65536U) != TU_UAPI_OK ||
        tu_gpuva_release(&owner, context, va, 65536U) != TU_UAPI_OK ||
        tu_bo_destroy(&owner, context, bo) != TU_UAPI_OK ||
        tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    result = 0;
done:
    if (result)
        tu_puts("TU U56 PREPARED HOLD FAIL\n");
    tu_task_release(&owner);
    return result;
}

static u64 read64(const TuPciDevice *card, u32 lo, u32 hi)
{
    volatile u32 *base = (volatile u32 *)card->bar[0].addr;
    u32 first, last, low;
    do {
```

准备、取消、卸载、解绑与释放按顺序执行。若 hold 没平衡，BO destroy 会返回 Busy。这个负例比只看输出值更直接。

### 25. Fast 重置后复用

`examples/tutorial/tests/units/u56.c` 第 70–99 行：

```c
    u64 before[TU_CARD_COUNT], accepted, completed;
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (tu_bo_rebase_idle_card(card))
            return -1;
        before[card] = read64(&tu_devices[card],
                              TU_REG_COMPUTE_ACCEPTED_LO,
                              TU_REG_COMPUTE_ACCEPTED_HI);
    }
    if (tu_run_user_unit(56U))
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        accepted = read64(&tu_devices[card], TU_REG_COMPUTE_ACCEPTED_LO,
                          TU_REG_COMPUTE_ACCEPTED_HI);
        completed = read64(&tu_devices[card], TU_REG_COMPUTE_DONE_LO,
                           TU_REG_COMPUTE_DONE_HI);
        if (accepted < before[card] + 4U || completed != accepted) {
            tu_puts("TU U56 TICKET DIAG card="); tu_print_dec(card);
            tu_puts(" before="); tu_print_dec(before[card]);
            tu_puts(" accepted="); tu_print_dec(accepted);
            tu_puts(" completed="); tu_print_dec(completed);
            tu_puts("\n");
            return -1;
        }
    }
    for (u32 card = 0; card < tu_device_count; ++card)
        if (prepared_hold(card))
            return -1;
    /* All user Modules, Streams, Pins and arena mappings have been released.
     * Reinitialize the real BO ring, which resets its card, then rerun the
     * same ELF in fresh Tasks to prove post-reset construction and IRQ. */
```

U56 的用户负载再次执行 GEMV、residual 和 Stream/Event。重置后的设备仍需完成新票据。U58 用它检查新工作不会被旧代污染。

## 五、验收语义与未覆盖边界

参考运行需要 `TU U58 CHECK`、`TU UNIT PASS unit=58` 和 `TU RUN PASS unit=58 ... markers=59`。单卡证明本地恢复，六卡还须确认目标卡 reset 不改变邻卡 generation。`simt=reset-observed`、`copy=prefix-terminal`、`graph=queued`、`fast=prepared-reset-replay` 分别对应各自断言；Fast 探针限于 prepared job，Copy 探针核对真实完成前缀。development 完成实现后须独立运行；运行中 Fast Worker 的取消与吞吐仍需另行检验。

[Linux kref](https://docs.kernel.org/core-api/kref.html) 提供异步引用寿命参照；prepared hold 到 quiet ACK 前保持资源可用。[Linux DMA API](https://docs.kernel.org/core-api/dma-api-howto.html) 提供传输缓冲生命周期参照，本章以一页 bounce 检查 Copy 连续前缀。[Level Zero queues](https://oneapi-src.github.io/level-zero-spec/level-zero/latest/core/api/apis/command_queue.html) 提供工作与完成对象同属上下文的参照；[U59](60-qwen-end-to-end.md) 将在重置后可继续运行的基础上验收双输入推理与正式模型。
