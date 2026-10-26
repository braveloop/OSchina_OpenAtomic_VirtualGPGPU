# 第12章：Worker与CTA调度实现

配套程序：U11；运行时使用 `UNIT=11`。

U10 的单 CTA 执行器已能处理分歧、共享内存、延迟依赖与 FP32；U11 让一条 `DISPATCH` 含多个 CTA，并由两个 QEMU 宿主 Worker 按交错编号各自领取。CTA 是一次分组执行的线程块，其 lane 只共享本 CTA 的数据和屏障，另一 CTA 不能读到这份 shared。每个 Worker 执行完自己领取的 CTA 后报告结果，只有整条命令的所有 CTA 都结束且无故障，设备才更新该命令的成功 fence 序号。固定数值、故障和 Reset 测试分别检查任务没有重复领取、失败不会伪装完成，以及旧代 Worker 停止后才释放资源。

实现路径从 Ring 的描述符发布、Worker 的 CTA 领取，走到设备完成回调的命令级退休；`tests/units/u11.c` 与 `worker_dispatch.S`、`worker_cancel.S`、`worker_fault.S` 分别观察数据隔离、取消和故障。当前 `reference/` 中的 `TU_STAGE` 分支继续服务前驱累计测试，读者在同名 `development/` 模块实现时要保留这些阶段选择与错误返回。

## 源码文件与输入边界

设备 Worker、SIMT 和 Ring 的职责分开：Ring 先发布描述符，Worker 领取 CTA，设备完成回调才决定命令级错误与中断。下面链接指向仓库内当前完整参考文件，页面仅展开决定性函数。

- `kernel/dispatch.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/dispatch.c>`
- `kernel/ring.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/ring.c>`
- `device/tu_worker.h`：{download}`完整源码 <../../examples/tutorial/reference/device/tu_worker.h>`
- `device/tu_worker.c`：{download}`完整源码 <../../examples/tutorial/reference/device/tu_worker.c>`
- `device/tu_simt.h`：{download}`完整源码 <../../examples/tutorial/reference/device/tu_simt.h>`
- `device/tu_simt.c`：{download}`完整源码 <../../examples/tutorial/reference/device/tu_simt.c>`
- `device/tu_device.c`：{download}`完整源码 <../../examples/tutorial/reference/device/tu_device.c>`

U11 所需的 `development` 文件有同名路径；这些下载文件是核对实现的参考，不是已经写入 `development` 的结果。下列代码块按函数定位，引用的页表、双引擎等较高 `TU_STAGE` 分支只在对应后续级别启用，不能倒称 U11 已具备它们。

## 多CTA命令接纳

CPU 先把代码与参数置于设备可见显存，再提交一条带 grid/block 几何的描述符。提交成功只说明设备接纳；命令级结果仍须经完成序号确认。

### 派发上传

```c
int tu_dispatch_upload(TuRing *ring, u64 offset, const u8 *code, u32 bytes)
{
    DmaBuffer page = {0};
    int result;

    if (!ring || !ring->card || !code || !bytes ||
        bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        (offset & 3U) || offset > TU_MAPPED_VRAM_SIZE ||
        bytes > TU_MAPPED_VRAM_SIZE - offset)
        return -1;
    if (dma_alloc_pages(0, &page) != 0)
        return -1;
    for (u32 i = 0; i < bytes; ++i)
        ((u8 *)page.cpu_addr)[i] = code[i];
    result = tu_dma_transfer(ring, page.phys_addr, offset, bytes, false);
    if (result != 0 && tu_ring_reset(ring) != 0) {
        tu_puts("TU S04 CODE CLEANUP FAIL: DMA page retained\n");
        return -1;
    }
    dma_free_pages(&page);
    return result;
}
```

上传入口约束代码字节数和显存范围，再借受信 DMA 路径分段传输。它不执行 RV32 指令，也不生成 Kernel 成功序号。若任一分段失败，调用方不能继续提交引用残缺代码的命令。

### 派发启动几何参数

```c
int tu_dispatch_launch_geometry(TuRing *ring, u64 code_offset,
                                u64 args_offset, u32 grid, u32 block,
                                u32 shared, u64 *seqno)
{
    GPGPUCommand command = {0};

    if (!ring || !ring->card || !seqno ||
        (code_offset & 3U) || (args_offset & 3U) ||
        code_offset >= TU_MAPPED_VRAM_SIZE ||
        args_offset >= TU_MAPPED_VRAM_SIZE ||
#if TU_STAGE >= 6
        !grid || grid > (TU_STAGE >= 9 ? 16U : 1U) ||
        block < 32U || block > 128U || (block & 31U) || shared > 4096U)
#else
        grid != 1U || block != 32U || shared)
#endif
        return -1;
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.kernel_addr = code_offset;
    command.kernel_args = args_offset;
    command.grid_dim[0] = grid;
    command.grid_dim[1] = 1U;
    command.grid_dim[2] = 1U;
    command.block_dim[0] = block;
    command.block_dim[1] = 1U;
    command.block_dim[2] = 1U;
    command.shared_mem_size = shared;
    return tu_ring_submit(ring, &command, seqno);
}
```

几何入口把 grid、block 与 shared 大小编码到同一 `DISPATCH` 描述符。它先拒绝零维、越界或不支持的组合，再交给 Ring 做版本和序号检查。每个 CTA 的实际执行仍由 Worker 分配，CPU 不在这里循环伪造多次 launch。

### 命令环等待

`kernel/ring.c` 的 `tu_ring_wait` 以完成序号和设备错误判定目标命令的终态；head 与 tail 相等本身不足以证明执行成功。

> **示意片段**：命令环等待 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
int tu_ring_wait(TuRing *ring, u64 seqno)
{
    if (!ring || !ring->card || (u32)(seqno >> 32) != ring->generation)
        return -1;
    for (u32 spins = 0; spins < 20000000U; ++spins) {
        u32 generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
        u32 error = *tu_reg(ring, GPGPU_REG_ERROR_STATUS);
        u64 fault = tu_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                             GPGPU_REG_FAULT_SEQ_HI);
        u64 completed = tu_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                                 GPGPU_REG_COMPLETED_SEQ_HI);

        if (generation != ring->generation || error || fault)
            return -1;
        if (completed >= seqno) {
            mmio_acquire();
            return 0;
        }
    }
    return -1;
}
```

等待入口以设备完成序号和错误状态判终态，不能只看物理 head 与 tail 已相等。Reset 换代或故障使旧目标无法成功完成，必须让调用方看到失败。该函数不替代 Worker 的 CTA 数值和取消检查。

## Worker执行与汇总

每个 Worker 按固定跨距取 CTA，取号和汇总都在池锁下，真正的 SIMT 指令运行离开锁进行。这样一张卡的两个线程不会重复领取同一 CTA，也不会因长内核阻塞状态读口。

### 工作线程初始化

```c
void tu_worker_init(TuWorkerPool *pool, uint8_t *vram, uint64_t vram_size,
                    QEMUBH *done_bh
#if TU_HAS_LOCKED_VRAM
                    , TuMemory *memory
#endif
#if TU_STAGE >= 22
                    , TuCycleCapture *cycle
#endif
                    )
{
    memset(pool, 0, sizeof(*pool));
    pool->vram = vram;
    pool->vram_size = vram_size;
    pool->done_bh = done_bh;
#if TU_HAS_LOCKED_VRAM
    pool->memory = memory;
#endif
#if TU_STAGE >= 22
    pool->cycle = cycle;
#endif
    qemu_mutex_init(&pool->lock);
    qemu_cond_init(&pool->wake);
    qemu_cond_init(&pool->quiet);
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id) {
        TuWorkerThread *worker = &pool->workers[id];
#if TU_STAGE >= 26
        tu_fast_cache_init(&pool->fast_cache[id]);
#endif

        worker->pool = pool;
        worker->index = id;
        qemu_thread_create(&worker->thread, id ? "tu-cta1" : "tu-cta0",
                           tu_worker_thread, worker, QEMU_THREAD_JOINABLE);
    }
}
```

初始化为两条线程建立独立的池状态、唤醒条件与完成 BH。VRAM、内存对象与 Cycle capture 指针在池寿命内保持有效，各自在对应阶段才启用。第 26 级还在创建每条 Worker 线程前初始化其 Fast 映射缓存，Reset 路径会清理这份状态。线程启动不等于已经接收某条 GPU 命令。

### 工作线程主循环

同一函数的领取与运行状态准备如下。两段保持当前源码中的原始顺序。

```c
static void *tu_worker_thread(void *opaque)
{
    TuWorkerThread *worker = opaque;
    TuWorkerPool *pool = worker->pool;
    uint32_t id = worker->index;

    for (;;) {
        GPGPUCommand command;
        TuSimtStats stats = {0};
#if TU_STAGE >= 14
        TuVmSnapshot snapshot;
        TuVmFault vm_fault = {0};
        TuVmCounts vm_counts = {0};
        TuVmRun vm;
#if TU_HAS_UNIT_22
        TuWorkerWaitContext wait_context = {.pool = pool, .worker = id};
#endif
#endif
        uint32_t cta, generation;
        bool cancelled_inside = false, passed;

        qemu_mutex_lock(&pool->lock);
        while (!pool->stopping &&
               (!pool->active || pool->reset_requested || pool->faulted ||
                pool->next_cta[id] >= pool->command.grid_dim[0]))
            qemu_cond_wait(&pool->wake, &pool->lock);
        if (pool->stopping) {
            qemu_mutex_unlock(&pool->lock);
            return NULL;
        }
        cta = pool->next_cta[id];
        pool->next_cta[id] += TU_WORKER_COUNT;
        ++pool->jobs_started[id];
        ++pool->running;
#if TU_STAGE >= 17
        if (pool->trace.status != TU_ENGINE_TRACE_RUNNING) {
            TuEngineTrace next = pool->trace;

            next.begin_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            next.status = TU_ENGINE_TRACE_RUNNING;
            tu_worker_trace_publish(pool, &next);
        }
#endif
        command = pool->command;
```

池锁保护 CTA 领取、`running` 计数和第一次引擎 Trace 状态发布。两个 Worker 按各自编号递增 `next_cta`，因此不会同时接管同一 CTA。描述符已经复制到本地变量，后段才建立 VM 快照和本次运行所需的额外状态。

```c
#if TU_STAGE >= 14
        snapshot = pool->vm_snapshot;
        vm = (TuVmRun) {
            .vram = pool->vram,
            .vram_size = pool->vram_size,
#if TU_HAS_LOCKED_VRAM
            .memory = pool->memory,
#endif
            .snapshot = &snapshot,
            .tlb = TU_STAGE >= 15 ? &pool->tlb[id] : NULL,
            .fault = &vm_fault,
            .counts = &vm_counts,
#if TU_STAGE >= 26
            .fast_cache = &pool->fast_cache[id],
            .reset_generation = pool->reset_generation,
#endif
#if TU_HAS_UNIT_22
            .wait_opaque = &wait_context,
            .wait_fault = tu_worker_wait_fault,
#endif
        };
#endif
        generation = pool->dispatch_generation;
#if TU_STAGE >= 22
        if (pool->cycle && pool->cycle->armed && cta == 0) {
            tu_cycle_emit(pool->cycle, TU_CYCLE_WORKER_BEGIN,
                          id, 0, 0, 0, 0, 0, 0);
            tu_cycle_emit(pool->cycle, TU_CYCLE_RESIDENT,
                          id, 0, 0, 0, 0, 0, 0);
        }
#endif
        qemu_mutex_unlock(&pool->lock);
```

线程在条件变量上等待本卡命令，按自己的编号隔位领取 CTA，并记录当前工作代际。真正执行前复制描述符和 VM 快照，后继阶段还把缺页等待、映射缓存、Reset 代际和 Cycle 捕获接到本次运行状态。第 17 级时间记录只在实际领取后开始，第 22 级 Cycle 记录只在选定 CTA 时打开。取号递增两格，使两个 Worker 覆盖不同 CTA 而不争抢同一序号。

执行器调用与结果汇总仍在同一函数中，下面按离锁执行和持锁汇总分开阅读。

```c
#if TU_STAGE >= 25
        int fast = tu_fast_execute(&vm, &command, &pool->work_generation,
                                   generation);
        if (fast >= 0)
            passed = fast > 0;
        else
            passed = tu_simt_execute(pool->vram, pool->vram_size, &command,
                                     &stats, cta, &pool->work_generation,
                                     generation, &cancelled_inside,
                                     &vm, pool->cycle, id);
#else
        passed = tu_simt_execute(pool->vram, pool->vram_size, &command,
                                 &stats, cta, &pool->work_generation,
                                 generation, &cancelled_inside
#if TU_STAGE >= 14
                                 , &vm
#endif
#if TU_STAGE >= 22
                                 , pool->cycle, id
#endif
                                 );
#endif

        qemu_mutex_lock(&pool->lock);
#if TU_STAGE >= 22
        if (pool->cycle && pool->cycle->armed && cta == 0) {
            tu_cycle_emit(pool->cycle, TU_CYCLE_RETIRE, id, 0, 0, 0,
                          0, stats.model_cycles, stats.model_cycles);
            tu_cycle_emit(pool->cycle, TU_CYCLE_WORKER_END, id, 0, 0, 0,
                          0, stats.model_cycles, stats.model_cycles);
            tu_cycle_close(pool->cycle, passed && !pool->reset_requested,
                           stats.model_cycles);
        }
#endif
```

Worker 离开池锁后运行 Host Fast 或 SIMT；低于第 25 级只走 SIMT 分支。返回后重新持锁，固定探针的 Cycle 记录才写退休与终态。这个记录顺序不能替代命令 Fence，后段还要核对 Reset、fault 和其他 CTA 的完成情况。

```c
        --pool->running;
        if (passed && !pool->reset_requested && !pool->faulted &&
            generation == qatomic_read(&pool->work_generation)) {
            ++pool->cta_completions;
            tu_worker_merge(&pool->stats, &stats);
#if TU_STAGE >= 14
            pool->vm_counts.hits += vm_counts.hits;
            pool->vm_counts.misses += vm_counts.misses;
#endif
        } else if (pool->reset_requested) {
            if (pool->reset_eligible && cancelled_inside)
                pool->reset_cancel_observed = true;
        } else if (!pool->faulted &&
                   generation == qatomic_read(&pool->work_generation)) {
            /* A real instruction fault invalidates queued and running CTAs;
             * it never publishes the dispatch's success fence. */
            pool->faulted = true;
#if TU_STAGE >= 14
            if (vm_fault.valid && !pool->vm_fault.valid)
                pool->vm_fault = vm_fault;
            pool->vm_counts.hits += vm_counts.hits;
            pool->vm_counts.misses += vm_counts.misses;
#endif
            pool->next_cta[0] = pool->next_cta[1] =
                pool->command.grid_dim[0];
            qatomic_inc(&pool->work_generation);
        }
        if (pool->active && !pool->reset_requested && !pool->completed &&
            !pool->running && (pool->faulted || tu_worker_all_issued(pool))) {
#if TU_STAGE >= 17
            TuEngineTrace next = pool->trace;

            next.end_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            next.status = pool->faulted ? TU_ENGINE_TRACE_FAILED :
                                          TU_ENGINE_TRACE_DONE;
            tu_worker_trace_publish(pool, &next);
#endif
            pool->completed = true;
            qemu_bh_schedule(pool->done_bh);
        }
        qemu_cond_broadcast(&pool->quiet);
        qemu_mutex_unlock(&pool->lock);
    }
}
```

执行返回后重新持锁，只有本代未撤销、未故障的 CTA 才并入统计与完成数。真实 fault 会阻止继续分配 CTA，并改变工作代际让并行线程停止；Reset 只统计实际观察到的取消。最后一个活动 Worker 停写后才安排完成 BH，单 CTA 的成功不提前发布命令 fence。

### 工作线程提交

```c
bool tu_worker_submit(TuWorkerPool *pool, const GPGPUCommand *command
#if TU_STAGE >= 14
                      , const TuVmSnapshot *snapshot
#endif
#if TU_STAGE >= 17 || TU_HAS_UNIT_22
                      , uint32_t reset_generation
#endif
#if TU_STAGE >= 17
                      , uint64_t engine_seq
#endif
                      )
{
    bool accepted = false;

    qemu_mutex_lock(&pool->lock);
    if (!pool->active && command &&
#if TU_STAGE >= 14
        snapshot &&
#endif
        command->grid_dim[0] >= 1U &&
        command->grid_dim[0] <= 16U) {
        pool->command = *command;
#if TU_STAGE >= 17
        TuEngineTrace next = {.reset_generation = reset_generation,
                              .engine = TU_ENGINE_COMPUTE,
                              .engine_seq = engine_seq,
                              .global_seq = command->seqno,
                              .status = TU_ENGINE_TRACE_INVALID};

        tu_worker_trace_publish(pool, &next);
#endif
#if TU_STAGE >= 22
        tu_cycle_arm(pool->cycle, command, reset_generation);
#endif
```

接受新命令先保存描述符，并为后继阶段发布引擎 Trace 身份与 Cycle 探针状态。此时没有 Worker 领取 CTA，先前命令也必须已经不活动。后段重置本次统计、缺页等待和代际字段后才把 `active` 置真并唤醒线程。

```c
#if TU_STAGE >= 14
        pool->vm_snapshot = *snapshot;
        memset(&pool->vm_fault, 0, sizeof(pool->vm_fault));
        memset(&pool->vm_counts, 0, sizeof(pool->vm_counts));
#endif
        pool->next_cta[0] = 0;
        pool->next_cta[1] = 1;
        pool->jobs_started[0] = pool->jobs_started[1] = 0;
        pool->cta_completions = 0;
        pool->running = 0;
        pool->faulted = false;
        pool->completed = false;
        pool->reset_requested = false;
        pool->reset_eligible = false;
        pool->reset_cancel_observed = false;
        memset(&pool->stats, 0, sizeof(pool->stats));
        pool->dispatch_generation = qatomic_read(&pool->work_generation);
#if TU_HAS_UNIT_22
        pool->reset_generation = reset_generation;
        pool->wait_fault = (TuWorkerWaitFault){0};
        pool->wait_resumed = false;
        pool->wait_invalidated = false;
#endif
        pool->active = true;
        accepted = true;
        qemu_cond_broadcast(&pool->wake);
    }
    qemu_mutex_unlock(&pool->lock);
    return accepted;
}
```

提交时要求池未活动且命令几何可承载，再清本次统计并保存完整描述符。两个 Worker 的 next-CTA 起点不同，接受后同时被唤醒。若已有活动命令或处于撤代过程，返回失败而不覆盖原工作的引用。

### 工作线程提取结果

```c
bool tu_worker_take_result(TuWorkerPool *pool, bool *faulted,
                           TuSimtStats *stats
#if TU_STAGE >= 14
                           , TuVmFault *vm_fault, TuVmCounts *vm_counts
#endif
                           )
{
    bool ready = false;

    qemu_mutex_lock(&pool->lock);
    if (pool->active && pool->completed && !pool->reset_requested) {
        *faulted = pool->faulted;
        *stats = pool->stats;
#if TU_STAGE >= 14
        *vm_fault = pool->vm_fault;
        *vm_counts = pool->vm_counts;
#endif
        pool->active = false;
        pool->completed = false;
        ready = true;
    }
    qemu_mutex_unlock(&pool->lock);
    return ready;
}
```

结果只在池标记 completed 且所有 Worker 不再运行后可领取。调用方拿到故障、统计和本代执行结论，再由设备回调决定全局完成或错误。未到安静终态时不能清池状态，否则后续 CTA 会写入已复用的显存。

## 设备完成、错误和代际复位

设备从物理 Ring 消费描述符并安排 Worker；完成回调把 Worker 的整条命令结论折回设备序号与 IRQ。Reset 是一次跨线程的所有权切换，而非仅清几个寄存器。

### 派发完成

同一函数，第 1/2 段。

> **示意片段**：说明 Dispatch 结束时先收口 inflight，再发布完成状态。

```c
static void tu_dispatch_complete(void *opaque)
{
    TuDeviceState *card = opaque;
    TuSimtStats stats;
    bool faulted;
#if TU_STAGE >= 14
    TuVmFault vm_fault;
    TuVmCounts vm_counts;
#endif

    if (!card->dispatch_inflight ||
        !tu_worker_take_result(&card->workers, &faulted, &stats
#if TU_STAGE >= 14
                               , &vm_fault, &vm_counts
#endif
                               ))
        return;
    card->dispatch_inflight = false;
#if TU_STAGE >= 17
    if (card->active_index[TU_ENGINE_COMPUTE] >= 0) {
        TuAcceptedCommand *entry =
            &card->window[card->active_index[TU_ENGINE_COMPUTE]];

        entry->done = true;
        card->active_index[TU_ENGINE_COMPUTE] = -1;
        if (!card->ring_faulted && !faulted) {
            card->engine_done[TU_ENGINE_COMPUTE] = entry->engine_seq;
            card->simt_stats = stats;
            card->vm_counts = vm_counts;
            if (vm_fault.valid)
                card->vm_fault = vm_fault;
            card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
            tu_window_retire_prefix(card);
        } else if (!card->ring_faulted) {
            if (vm_fault.valid)
                card->vm_fault = vm_fault;
            tu_fault(card, GPGPU_ERR_KERNEL_FAULT |
                           (vm_fault.valid ? GPGPU_ERR_PAGE_FAULT : 0),
                     entry->command.seqno);
        }
    }
    if (!card->ring_faulted)
        qemu_bh_schedule(card->ring_bh);
    return;
#endif
    /* Another asynchronous MMIO error may have faulted the ring while the
     * workers ran. Its first fault remains authoritative; no late success. */
    if (card->ring_faulted)
        return;
    card->simt_stats = stats;
#if TU_STAGE >= 14
    card->vm_counts = vm_counts;
    if (vm_fault.valid)
        card->vm_fault = vm_fault;
#endif
    if (faulted) {
        tu_fault(card, GPGPU_ERR_KERNEL_FAULT
#if TU_STAGE >= 14
                  | (vm_fault.valid ? GPGPU_ERR_PAGE_FAULT : 0)
#endif
```

完成 BH 先向 Worker 池领取已经静止的结果，再按 fault 与成功分支更新设备状态。它保留本次命令的序号身份，不能把前一代线程的迟到回调记给新命令。池尚未给出终态时，BH 不应替 Worker 猜测成功。

同一函数，第 2/2 段。

```c
                  , card->inflight_seq);
        return;
    }
    card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
    card->last_seq = card->inflight_seq;
    card->completed_seq = card->inflight_seq;
    tu_update_intx(card);
    if (card->ring_head != card->ring_tail)
        qemu_bh_schedule(card->ring_bh);
}
```

若执行 fault，错误和 fault 序号锁存而成功完成前缀不越过故障。成功路径才发布命令级完成与中断，之后 Ring 才能继续受理工作。统计信息随同实际完成结果返回，不从寄存器读口拼出。

### 复位

同一函数，第 1/2 段。

> **示意片段**：说明 reset 切换代际并等待 Worker quiet 后接受新命令。

```c
static void tu_reset(TuDeviceState *card)
{
#if TU_STAGE >= 17
    if (card->reset_generation == UINT32_MAX) {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, 0);
        return; /* No public ACK can recycle a generation's tickets. */
    }
    card->accepting = false;
#endif
    qemu_bh_cancel(card->ring_bh);
#if TU_STAGE >= 9
    qemu_bh_cancel(card->complete_bh);
    tu_worker_reset(&card->workers); /* Wait without worker reliance on BQL. */
    qemu_bh_cancel(card->complete_bh);
    card->dispatch_inflight = false;
    card->inflight_seq = 0;
#endif
    card->ring_base = 0;
    card->ring_size = 0;
    card->ring_head = 0;
    card->ring_tail = 0;
    card->ring_ctrl = 0;
    card->completed_seq = 0;
    card->fault_seq = 0;
    card->last_seq = 0;
    card->irq_status = 0;
    card->irq_enable = 0;
    card->error_status = 0;
    card->ring_faulted = false;
#if TU_STAGE >= 17
    memset(card->window, 0, sizeof(card->window));
    card->window_first = 0;
    card->window_used = 0;
    card->engine_accepted[TU_ENGINE_COPY] = 0;
    card->engine_accepted[TU_ENGINE_COMPUTE] = 0;
    card->engine_done[TU_ENGINE_COPY] = 0;
    card->engine_done[TU_ENGINE_COMPUTE] = 0;
    card->active_index[TU_ENGINE_COPY] = -1;
    card->active_index[TU_ENGINE_COMPUTE] = -1;
    card->copy_inflight = false;
    TuEngineTrace invalid = {.reset_generation =
                                 card->reset_generation + 1U,
                             .engine = TU_ENGINE_COPY,
                             .status = TU_ENGINE_TRACE_INVALID};
```

Reset 首先停止新接纳并取消排队设备回调，随后要求 Worker 放弃旧工作。旧 CTA 还可能持有 VRAM 指针，此时不能提前把设备代际公布给下一条命令。撤代请求必须让正在执行的 CTA 看到代际改变。

同一函数，第 2/2 段。

```c
    tu_copy_trace_publish(card, &invalid);
    tu_worker_trace_invalidate(&card->workers,
                               card->reset_generation + 1U);
#endif
#if TU_STAGE >= 14
    memset(card->vm_config, 0, sizeof(card->vm_config));
    card->vm_selected = 0;
    card->vm_range_start = 0;
    card->vm_range_pages = 0;
    card->vm_invalidate_serial = 0;
    memset(&card->vm_fault, 0, sizeof(card->vm_fault));
    memset(&card->vm_counts, 0, sizeof(card->vm_counts));
#endif
#if TU_STAGE >= 4
    memset(&card->simt_stats, 0, sizeof(card->simt_stats));
#endif
    card->reset_generation++;
#if TU_STAGE >= 17
    card->accepting = true;
#endif
    tu_update_intx(card);
}
```

Worker 确认静止后再清 Ring、错误和记录，并取消可能迟到的完成 BH。最后写出新 Reset generation ACK，旧票据因此只能报告 stale 而不能伪作新代完成。这里的 ACK 是设备实际新代状态，不是内核单方面递增计数。

### 工作线程复位

```c
void tu_worker_reset(TuWorkerPool *pool)
{
    qemu_mutex_lock(&pool->lock);
    if (pool->active) {
        pool->reset_requested = true;
        pool->reset_eligible = !pool->faulted;
        pool->next_cta[0] = pool->next_cta[1] =
            pool->command.grid_dim[0];
        qatomic_inc(&pool->work_generation);
        qemu_cond_broadcast(&pool->wake);
        while (pool->running)
            qemu_cond_wait(&pool->quiet, &pool->lock);
#if TU_STAGE >= 22
        /* A queued probe may never reach a worker; Reset closes its identity.
         * File publication is deferred until producers are stopped. */
        tu_cycle_close(pool->cycle, false, pool->stats.model_cycles);
#endif
        if (pool->reset_eligible && pool->reset_cancel_observed)
            ++pool->reset_aborted_dispatches;
        pool->active = false;
        pool->completed = false;
        pool->reset_requested = false;
    }
    pool->jobs_started[0] = pool->jobs_started[1] = 0;
    pool->cta_completions = 0;
    memset(&pool->stats, 0, sizeof(pool->stats));
#if TU_STAGE >= 14
    memset(&pool->vm_fault, 0, sizeof(pool->vm_fault));
    memset(&pool->vm_counts, 0, sizeof(pool->vm_counts));
#if TU_HAS_UNIT_22
    pool->wait_fault = (TuWorkerWaitFault){0};
    pool->wait_resumed = false;
    pool->wait_invalidated = false;
#endif
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_vm_tlb_clear(&pool->tlb[id]);
#if TU_STAGE >= 26
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_fast_cache_clear(&pool->fast_cache[id]);
#endif
#endif
    qemu_mutex_unlock(&pool->lock);
}
```

池在锁下发出撤代请求并唤醒所有线程，等待活动 CTA 不再写 VRAM。取消统计仅在真实执行路径观察到代际变化时增加，不靠测试延时制造。静止确认后，池才可接收新命令。

### 工作线程关闭

> **示意片段**：说明 Worker 停机按 quiet、线程退出、条件变量销毁的顺序收尾。

```c
void tu_worker_shutdown(TuWorkerPool *pool)
{
    tu_worker_reset(pool);
    qemu_mutex_lock(&pool->lock);
    pool->stopping = true;
    qemu_cond_broadcast(&pool->wake);
    qemu_mutex_unlock(&pool->lock);
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        qemu_thread_join(&pool->workers[id].thread);
    qemu_cond_destroy(&pool->quiet);
    qemu_cond_destroy(&pool->wake);
    qemu_mutex_destroy(&pool->lock);
}
```

设备退出时先让所有 Worker 停止领取任务，再逐一 join 宿主线程。条件变量和锁在 join 后销毁，避免线程触碰已经释放的设备对象。这个对象退出路径与单次 Reset 不同，不能把每次 fault 都解释为线程销毁。

## 对象装配与可观察边界

每卡独立的 WorkerPool 由 QOM 设备对象持有；六卡检查必须见到六份实际设备状态。计数和错误寄存器是执行证据的辅助，不能替代 RV32 结果与 fence。

### 设备实例化

> **示意片段**：说明设备实例化时初始化 Worker 池并绑定卡身份。

```c
static void tu_device_realize(PCIDevice *pdev, Error **errp)
{
    TuDeviceState *card = TU_DEVICE(pdev);

    memory_region_init_io(&card->control, OBJECT(card), &tu_control_ops,
                          card, "tu-control", TU_BAR0_SIZE);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &card->control);

#if TU_STAGE >= 2
    /* QEMU allocates sparse/lazy RAM; do not memset the 4 GiB BAR. */
    if (!memory_region_init_ram(&card->vram, OBJECT(card), "tu-vram",
                                TU_BAR2_SIZE, errp)) {
        return;
    }
#if TU_STAGE >= 3
    card->vram_ptr = memory_region_get_ram_ptr(&card->vram);
#if TU_STAGE >= 17
    tu_memory_init(&card->memory, card->vram_ptr, TU_BAR2_SIZE);
#endif
    card->ring_bh = qemu_bh_new(tu_ring_tick, card);
#if TU_STAGE >= 9
    card->complete_bh = qemu_bh_new(tu_dispatch_complete, card);
    tu_worker_init(&card->workers, card->vram_ptr, TU_BAR2_SIZE,
                   card->complete_bh
#if TU_STAGE >= 17
                   , &card->memory
#endif
                   );
#endif
#endif
#else
    memory_region_init_io(&card->vram, OBJECT(card), &tu_unbacked_ops,
                          card, "tu-vram-unimplemented", TU_BAR2_SIZE);
#endif
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH, &card->vram);

#if TU_STAGE >= 3
    memory_region_init_io(&card->doorbell, OBJECT(card), &tu_doorbell_ops,
                          card, "tu-doorbell", TU_BAR4_SIZE);
#else
    memory_region_init_io(&card->doorbell, OBJECT(card), &tu_unbacked_ops,
                          card, "tu-doorbell-unimplemented", TU_BAR4_SIZE);
#endif
    pci_register_bar(pdev, 4, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &card->doorbell);
    pdev->config[PCI_INTERRUPT_PIN] = 1;
}
```

设备 realize 注册 BAR、VRAM、完成 BH 与 Worker 池，错误时经 `errp` 拒绝半初始化设备。每张卡有独立显存、线程与 CTA 队列。U11 的设备级别启用本章 Worker 池；后续双引擎和 stripe 辅助分支分别由更高 `TU_STAGE` 接入。

### 设备退出

> **示意片段**：说明设备退出时停止 Worker、释放队列并撤销卡级资源。

```c
static void tu_device_exit(PCIDevice *pdev)
{
    TuDeviceState *card = TU_DEVICE(pdev);

#if TU_STAGE >= 9
    qemu_bh_cancel(card->complete_bh);
    tu_worker_shutdown(&card->workers);
#if TU_STAGE >= 17
    tu_memory_destroy(&card->memory);
#endif
    qemu_bh_cancel(card->complete_bh);
    qemu_bh_delete(card->complete_bh);
    card->complete_bh = NULL;
#endif
    qemu_bh_cancel(card->ring_bh);
    qemu_bh_delete(card->ring_bh);
    card->ring_bh = NULL;
    pci_irq_deassert(pdev);
}
```

退出入口先关闭 Worker 并等待线程离开 VRAM 访问区，再撤销完成 BH。命令 seqno 仍按真实终态记录，清零字段不替代 Worker join。设备框架随后销毁 QOM 对象及其 MemoryRegion，回调引用的内存在退出边界之后释放。

### 工作线程作业

```c
uint32_t tu_worker_jobs(TuWorkerPool *pool, uint32_t worker)
{
    uint32_t result;

    qemu_mutex_lock(&pool->lock);
    result = worker < TU_WORKER_COUNT ? pool->jobs_started[worker] : 0;
    qemu_mutex_unlock(&pool->lock);
    return result;
}
```

受锁读取指定 Worker 的接收计数，供固定程序确认两个线程都领到 CTA。数值结果由 D2H 逐项比较，Worker 计数只标记调度分配。非法 Worker 编号被拒绝，两个合法计数均须符合固定程序的 CTA 分配。

### 复位后的工作中止

```c
uint32_t tu_worker_reset_aborted(TuWorkerPool *pool)
{
    uint32_t result;

    qemu_mutex_lock(&pool->lock);
    result = pool->reset_aborted_dispatches;
    qemu_mutex_unlock(&pool->lock);
    return result;
}
```

统计的是 Reset 路径真实中止的工作，不包含普通故障或从未开始的描述符。读口持池锁避免观察到半更新值。固定程序仍须核对旧代不再写显存和新代命令能正常完成。

## 验证边界与复现

固定 `u11.c` 以真实 Worker 分配、每 CTA 独立 shared、正确结果、故障不越过完成序号和 Reset 后无迟到写入为门禁。`worker_dispatch.S` 是真正 RV32 指令，不用 CPU 计算结果填回 GPU 输出。单卡与六卡是不同设备拓扑，六卡不能用同一卡重复运行六次替代。

本页展示 Worker 与 Ring 的关键完整函数，下载链接提供其余代码。按本章的 CTA 领取、故障退休和 Reset 合同实现同名 development 模块后，用下列命令分别检查单卡与六卡的执行结果。

```sh
make -C examples/tutorial run UNIT=11 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=11 PROFILE=development DEVICES=6
```

U11 以两个 Worker 分领 CTA，但 shared 与屏障仍归每个 CTA 私有，整条 DISPATCH 只在全部 CTA 完成后推进命令级 fence。Reset 必须使旧代 Worker 停止引用旧命令资源，随后新代测试再核对数值和完成序号。[U12](../part-03-user-address-objects/13-user-gpu-uapi.md) 将这条设备执行链交给独立 U 态 Task，经查询 UAPI 建立用户到设备的第一层受检入口。

## 可重放的完整源码增量

以下文件从前一章累计版本新增或替换；下载后按相同相对路径放入 `examples/tutorial/development/`，并运行本章固定测试。`device/tu_worker.c/h` 是本章新编的完整 Worker 阶段文件，并非旧文稿中曾给出的历史整文件；其余文件从 U10 累计版本只增补 CTA 领取、故障退休与复位接线。投影为 `UNIT=11`、`TU_STAGE=9`、`TU_IOMMU=1`，继承 U04–10 的 IOMMU 接线，但裁去后续章节的 VM、双引擎、周期追踪、fast-cache 与锁定 VRAM 分支。

- {download}`kernel/dispatch.c <../../examples/tutorial/chapter_sources/u11/kernel/dispatch.c>`（替换）。
<!-- tu-source-file unit=11 path=kernel/dispatch.c source=examples/tutorial/chapter_sources/u11/kernel/dispatch.c mode=replace -->

- {download}`kernel/ring.c <../../examples/tutorial/chapter_sources/u11/kernel/ring.c>`（替换）。
<!-- tu-source-file unit=11 path=kernel/ring.c source=examples/tutorial/chapter_sources/u11/kernel/ring.c mode=replace -->

- {download}`device/tu_worker.c <../../examples/tutorial/chapter_sources/u11/device/tu_worker.c>`（新增）。
<!-- tu-source-file unit=11 path=device/tu_worker.c source=examples/tutorial/chapter_sources/u11/device/tu_worker.c mode=create -->

- {download}`device/tu_worker.h <../../examples/tutorial/chapter_sources/u11/device/tu_worker.h>`（新增）。
<!-- tu-source-file unit=11 path=device/tu_worker.h source=examples/tutorial/chapter_sources/u11/device/tu_worker.h mode=create -->

- {download}`device/tu_simt.c <../../examples/tutorial/chapter_sources/u11/device/tu_simt.c>`（替换）。
<!-- tu-source-file unit=11 path=device/tu_simt.c source=examples/tutorial/chapter_sources/u11/device/tu_simt.c mode=replace -->

- {download}`device/tu_simt.h <../../examples/tutorial/chapter_sources/u11/device/tu_simt.h>`（替换）。
<!-- tu-source-file unit=11 path=device/tu_simt.h source=examples/tutorial/chapter_sources/u11/device/tu_simt.h mode=replace -->

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u11/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=11 path=device/tu_device.c source=examples/tutorial/chapter_sources/u11/device/tu_device.c mode=replace -->
