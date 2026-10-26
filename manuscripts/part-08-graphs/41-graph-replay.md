# 第41章：Graph回放实现

配套程序：U40；运行时使用 `UNIT=40`。

[U39](40-graph-instantiation.md) 已生成稳定拓扑和持有资源的 GraphExec；U40 将其作为一个 Stream FIFO 作业接受和退休。一次 `GraphLaunch` 只取得一个逻辑 ticket，排队 Job 固定当时的 Version；启动后内部节点按编译顺序推进，最后节点完成才发布 Global Fence。当前执行器通过 KMD 逐命令提交，下一章 [U41](42-resident-indirect-buffers.md) 才把同一预编译序列放进 resident IB。

## 入队时确定版本与 Context

GraphExec handle 解析 owner、slot 和 generation，确认 Context 与 resource epoch 未变，然后取得当时 active bank 的引用。排队实例 `TuGraphJob` 保留 `TuGraphExec*` 和 `TuGraphVersion*`，后续更新不能让已接纳作业读取新参数。Stream 验证自身 identity、FIFO 容量、device 和 Context；成功后只增加一次 accepted tail。失败则撤销准备好的 Job，不污染队列，也不占一次 ticket。

作业实际启动才取得 VM execution hold 与 Fence。遇到 BUSY，FIFO 头保留原顺序和引用，下一轮重试。完成时经 Ring/Fence 观察结果，向 Stream 传递成功或错误，并由统一退休路径推进 tail、通知 Event；取消只允许尚未启动的排队实例。Exec 的静态资源引用与执行期 hold 不能合成一个布尔值。

## Graph作业版本引用

Job state 是 PREPARED、SUBMITTED、TERMINAL。U40 的条件编译分支逐条消费已编译命令，但从不为每条命令创建 Stream FIFO 项；U41 分支稍后改为批量 outer INDIRECT。下列代码还展示回收与公开 handle 关闭后等待最后 Job 引用的路径。

```c
#if TU_HAS_UNIT_40
static TuGraphJob *tu_graph_job_get(u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuGraphJob *job;

    if (!slot || slot > TU_GRAPH_JOB_CAPACITY || !generation)
        return NULL;
    job = &tu_graph_jobs[slot - 1U];
    return job->active && job->generation == generation ? job : NULL;
}

bool tu_graph_job_context_matches(u64 handle, TuContext *context)
{
    TuGraphJob *job = tu_graph_job_get(handle);

    return job && job->exec->context == context;
}

static int tu_graph_job_finish(TuGraphJob *job, int result)
{
    TuGraphExec *exec = job->exec;

    if (job->fence_handle) {
        if (tu_fence_destroy(job->owner, job->fence_handle) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        job->fence_handle = 0;
    }
    if (job->execution_hold) {
        tu_gpu_vm_hold_end(exec->context);
        job->execution_hold = false;
    }
    if (!job->version->refs || !exec->job_refs)
        panic("tutorial Graph version reference underflow");
    --job->version->refs;
    --exec->job_refs;
    job->result = result;
    job->state = TU_GRAPH_JOB_TERMINAL;
    if (!exec->public_handle && !exec->job_refs &&
        tu_graph_exec_release(exec) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return result;
}

```

`tu_graph_job_prepare` 在入队前固定 GraphExec、Version 与当前 Context epoch，成功才占一个 Stream FIFO 项。内部节点之后按编译顺序推进，不各自取得公开 ticket。准备失败撤销 Job 引用并保持 accepted tail 不变。

```c
int tu_graph_job_prepare(TuTask *owner, u64 handle,
                          u64 *job_handle, u32 *device)
{
    TuGraphExec *exec = tu_graph_exec_owned(owner, handle);
    TuGraphJob *job = NULL;
    TuContext *current;
    TuGraphVersion *version;
    int status;

    if (!job_handle || !device)
        return TU_UAPI_INVALID;
    *job_handle = 0;
    if (!exec)
        return TU_UAPI_STALE;
    status = tu_context_acquire(owner, exec->context_handle, &current);
    if (status != TU_UAPI_OK)
        return status;
    status = current == exec->context &&
             tu_context_resource_epoch(current) == exec->resource_epoch ?
             TU_UAPI_OK : TU_UAPI_STALE;
    tu_context_put(current);
    if (status != TU_UAPI_OK)
        return status;
    version = &exec->banks[exec->active_bank];
    if (!version->ready || version->refs == ~0U ||
        exec->job_refs == ~0U)
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_GRAPH_JOB_CAPACITY; ++i)
        if (!tu_graph_jobs[i].active &&
            tu_graph_jobs[i].generation != ~0U) {
            job = &tu_graph_jobs[i];
            break;
        }
    if (!job)
        return TU_UAPI_NO_MEMORY;
    u32 generation = job->generation + 1U;

    *job = (TuGraphJob){.exec = exec, .version = version,
                        .owner = owner, .generation = generation,
                        .active = true};
    ++version->refs;
    ++exec->job_refs;
    *job_handle = ((u64)generation << 32) |
                  (u32)(job - tu_graph_jobs + 1U);
    *device = exec->device;
    return TU_UAPI_OK;
}

```

`tu_graph_job_start` 只在 Job 到队首后取得 VM execution hold 与设备 Fence，BUSY 使它留在原位置待重试。每个内部命令的结果进入同一个 Job 状态，Global Fence 在全部节点完成后才发布。失败则以一个错误退休整张图。

```c
int tu_graph_job_start(u64 handle)
{
    TuGraphJob *job = tu_graph_job_get(handle);
    TuGraphExec *exec;
    TuRing *ring;
    TuFence *fence;
    u64 fence_handle;
#if TU_HAS_UNIT_41
    u32 revoked_mask = 0;
#endif
    int status;

    if (!job || job->state != TU_GRAPH_JOB_PREPARED)
        return TU_UAPI_STALE;
    exec = job->exec;
    ring = tu_bo_device_ring(exec->device);
    status = tu_gpu_vm_hold_begin(exec->context);
    if (status == TU_UAPI_BUSY)
        return status;
    if (status != TU_UAPI_OK) {
        (void)tu_graph_job_finish(job, status);
        return TU_UAPI_OK;
    }
    job->execution_hold = true;
    status = tu_fence_reserve(job->owner, exec->context_handle,
                              &fence, &fence_handle);
    if (status == TU_UAPI_BUSY) {
        tu_gpu_vm_hold_end(exec->context);
        job->execution_hold = false;
        return status;
    }
    if (status != TU_UAPI_OK) {
        (void)tu_graph_job_finish(job, status);
        return TU_UAPI_OK;
    }
#if TU_HAS_UNIT_41
    status = tu_managed_submit_begin(job->owner, exec->context_handle,
                                      &revoked_mask);
    if (status != TU_UAPI_OK) {
        tu_fence_abort_reserved(fence);
        if (status == TU_UAPI_BUSY) {
            tu_gpu_vm_hold_end(exec->context);
            job->execution_hold = false;
            return status;
        }
        (void)tu_graph_job_finish(job, status);
        return TU_UAPI_OK;
    }
    GPGPUCommand outers[TU_GRAPH_SEGMENT_LIMIT] = {0};

```

`TU_GRAPH_SEGMENT_LIMIT` 在编译时限制命令段数，`tu_context_slot` 继续核当前 owner 和 resource epoch。Launch 只为整张图分配一个软件 ticket。某段失败后停止后续节点，原 Job 将错误交给 Stream 首错与 Event 观察。

```c
    for (u32 i = 0; i < job->version->segment_count; ++i) {
        TuGraphSegment *segment = &job->version->segments[i];

        outers[i].version = GPGPU_CMD_VERSION;
        outers[i].opcode = GPGPU_CMD_INDIRECT;
        outers[i].kernel_addr = segment->page.phys_addr;
        outers[i].grid_dim[0] = segment->count;
        outers[i].flags = GPGPU_CMD_FLAG_VM |
                          tu_context_slot(exec->context);
        if (segment->engine == TU_ENGINE_COPY)
            outers[i].flags |= TU_CMD_FLAG_GRAPH_COPY;
    }
    status = tu_ring_submit_graph_batch(ring, outers,
                    job->version->segment_count, &job->seqno);
    tu_managed_submit_end(job->owner, exec->context_handle,
                           revoked_mask, status == TU_UAPI_OK,
                           status == TU_UAPI_OK ? job->seqno : 0);
#else
    status = tu_ring_submit(ring, &job->version->commands[0],
                            &job->seqno) == 0 ? TU_UAPI_OK : TU_UAPI_BUSY;
    job->cursor = 0;
#endif
    if (status == TU_UAPI_BUSY) {
        tu_fence_abort_reserved(fence);
        tu_gpu_vm_hold_end(exec->context);
        job->execution_hold = false;
        return status;
    }
    if (status != TU_UAPI_OK) {
        tu_fence_abort_reserved(fence);
        (void)tu_graph_job_finish(job, status);
        return TU_UAPI_OK;
    }
    job->state = TU_GRAPH_JOB_SUBMITTED;
#if TU_HAS_UNIT_41
    tu_fence_arm_ring(fence, ring, job->seqno);
    job->fence_handle = fence_handle;
    job->execution_hold = false; /* Ring Fence owns the VM hold now. */
#else
    tu_fence_abort_reserved(fence);
#endif
    return TU_UAPI_OK;
}

int tu_graph_job_poll(u64 handle)
{
    TuGraphJob *job = tu_graph_job_get(handle);
    int status;

```

`tu_graph_job_get` 只核 Job 的 active 位和 generation；公开 Exec handle 关闭不使已接纳 Job 失效。该 Job 的 Version 引用持续到退休或安全取消；`poll` 遇失效 Job handle 返回 `STALE`。队列清理等待在途对象退出，错误沿该 Job 的完成结果传播。

```c
    if (!job)
        return TU_UAPI_STALE;
    if (job->state == TU_GRAPH_JOB_TERMINAL)
        return job->result;
    if (job->state == TU_GRAPH_JOB_PREPARED)
        return TU_UAPI_NOT_READY;
#if TU_HAS_UNIT_41
    status = tu_fence_observe_ring(job->owner, job->fence_handle);
#else
    status = tu_ring_poll(tu_bo_device_ring(job->exec->device), job->seqno);
    if (status == TU_UAPI_OK &&
        ++job->cursor < job->version->command_count) {
        status = tu_ring_submit(tu_bo_device_ring(job->exec->device),
                    &job->version->commands[job->cursor],
                    &job->seqno) == 0 ? TU_UAPI_NOT_READY : TU_UAPI_BUSY;
        if (status == TU_UAPI_BUSY) {
            --job->cursor;
            return TU_UAPI_NOT_READY;
        }
    }
#endif
    if (status == TU_UAPI_NOT_READY)
        return status;
    return tu_graph_job_finish(job, status);
}

int tu_graph_job_reap(u64 handle, int *result)
{
    TuGraphJob *job = tu_graph_job_get(handle);

    if (!job || !result)
        return TU_UAPI_INVALID;
    if (job->state != TU_GRAPH_JOB_TERMINAL)
        return TU_UAPI_BUSY;
    *result = job->result;
    job->active = false;
    return TU_UAPI_OK;
}

int tu_graph_job_cancel(u64 handle)
{
    TuGraphJob *job = tu_graph_job_get(handle);

    if (!job)
        return TU_UAPI_STALE;
    if (job->state != TU_GRAPH_JOB_PREPARED)
        return TU_UAPI_BUSY;
    (void)tu_graph_job_finish(job, TU_UAPI_CANCELLED);
    job->active = false;
    return TU_UAPI_OK;
}
#endif
```

## Stream队列接纳

```c
int tu_stream_graph_launch_async(TuTask *owner, u64 exec, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    TuStreamCard *card;
    u64 job;
    u32 device;
    u32 index;
    int status;

    if (!stream)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
    if (stream->closing)
        return TU_UAPI_BUSY;
    card = &tu_stream_cards[stream->device];
    if (card->sync_job || stream->count == TU_STREAM_FIFO_CAPACITY)
        return TU_UAPI_BUSY;
    if (stream->accepted_tail == ~0ULL || card->next_order == ~0ULL)
        return TU_UAPI_NO_MEMORY;
    status = tu_graph_job_prepare(owner, exec, &job, &device);
    if (status != TU_UAPI_OK)
        return status;
    if (device != stream->device ||
        !tu_graph_job_context_matches(job, stream->context)) {
        (void)tu_graph_job_cancel(job);
        return TU_UAPI_STALE;
    }
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    stream->fifo[index] = (TuStreamEntry){job,
                                          ++stream->accepted_tail,
                                          ++card->next_order,
                                          NULL,
                                          TU_STREAM_ENTRY_GRAPH};
    ++stream->count;
    return TU_UAPI_OK;
}
```

## Stream 退休、启动和前进

Graph 被当作一个可在 Compute 槽启动的 Stream 头项，内部混合 Copy/Compute 仍由图顺序约束。Event 前缀只看逻辑 ticket，不能在图中间错误地观察“完成”。统一错误路径记录首个失败并取消队尾。

```c
static TuStream *tu_stream_next_engine(u32 device, bool copy)
{
    TuStream *next = NULL;
    u64 order = ~0ULL;
    TuStreamCard *card = &tu_stream_cards[device];

    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];
        TuStreamEntry *entry;

        if (!stream->active || stream->device != device || !stream->count ||
            card->active_stream == stream || card->copy_stream == stream)
            continue;
        entry = &stream->fifo[stream->head];
        if (copy ? entry->kind != TU_STREAM_ENTRY_COPY :
                   entry->kind != TU_STREAM_ENTRY_JOB
#if TU_HAS_UNIT_40
                   && entry->kind != TU_STREAM_ENTRY_GRAPH
#endif
                   )
            continue;
        if (entry->order < order) {
            next = stream;
            order = entry->order;
        }
    }
    return next;
}

static int tu_stream_retire_engine(TuStreamCard *card, bool copy)
{
    TuStream *stream = copy ? card->copy_stream : card->active_stream;
    u64 job = copy ? card->copy_job : card->active_job;
    TuStreamEntry *entry;
    int status;
    int result;

```

`tu_stream_retire_engine` 无 active Job 或 poll 得 `NOT_READY` 时也返回 `TU_UAPI_OK`，因此这次函数返回值不代表整图完成。只有 `tu_graph_job_reap` 成功后，Stream 才推进 `retired_tail` 并保存 Job result；公开 FIFO 始终只拥有一次 Graph Job 和一个 ticket。错误命令阻止后继节点，错误值随同一 Job 退休。

```c
    if (!job || !stream)
        return TU_UAPI_OK;
    if (!stream->count)
        return TU_UAPI_EXECUTION;
    entry = &stream->fifo[stream->head];
    if (entry->job != job ||
        (copy ? entry->kind != TU_STREAM_ENTRY_COPY :
                entry->kind != TU_STREAM_ENTRY_JOB
#if TU_HAS_UNIT_40
                && entry->kind != TU_STREAM_ENTRY_GRAPH
#endif
                ))
        return TU_UAPI_EXECUTION;
    status = copy ? tu_copy_job_poll(job) :
#if TU_HAS_UNIT_40
             entry->kind == TU_STREAM_ENTRY_GRAPH ?
             tu_graph_job_poll(job) :
#endif
             tu_module_job_poll(job);
    if (status == TU_UAPI_NOT_READY)
        return TU_UAPI_OK;
    status = copy ? tu_copy_job_reap(job, &result) :
#if TU_HAS_UNIT_40
             entry->kind == TU_STREAM_ENTRY_GRAPH ?
             tu_graph_job_reap(job, &result) :
#endif
             tu_module_job_reap(job, &result);
    if (status != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    stream->retired_tail = entry->tail;
    tu_stream_note_error(stream, entry->tail, result);
    stream->head = (stream->head + 1U) % TU_STREAM_FIFO_CAPACITY;
    --stream->count;
    if (stream->canceled_tail) {
        stream->retired_tail = stream->canceled_tail;
        stream->canceled_tail = 0;
        stream->canceled_first = 0;
    }
    if (copy) {
        card->copy_job = 0;
        card->copy_stream = NULL;
    } else {
        card->active_job = 0;
        card->active_stream = NULL;
    }
    tu_event_progress();
    return TU_UAPI_OK;
}

```

`tu_stream_start_engine` 只有当前 Job 的前驱完成后才向对应引擎提交下一内部命令。若设备返回 BUSY，Job 保留节点游标、版本与 VM hold 等待重试。最后节点成功才推进 Global Fence，失败转为整图错误。

```c
static int tu_stream_start_engine(TuStreamCard *card, u32 device, bool copy)
{
    TuStream *next;
    u64 job;
    int status;

    if (copy ? card->copy_job : (card->active_job || card->sync_job))
        return TU_UAPI_OK;
    next = tu_stream_next_engine(device, copy);
    if (!next)
        return TU_UAPI_OK;
    job = next->fifo[next->head].job;
    status = copy ? tu_copy_job_start(job) :
#if TU_HAS_UNIT_40
             next->fifo[next->head].kind == TU_STREAM_ENTRY_GRAPH ?
             tu_graph_job_start(job) :
#endif
             tu_module_job_start(job);
    if (status == TU_UAPI_BUSY)
        return TU_UAPI_OK; /* Accepted FIFO head retains its sequence/refs. */
    if (status != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    if (copy) {
        card->copy_job = job;
        card->copy_stream = next;
    } else {
        card->active_job = job;
        card->active_stream = next;
    }
    return TU_UAPI_OK;
}
#endif
#endif

int tu_stream_progress(void)
{
#if !TU_HAS_UNIT_30
    /* The first Stream chapter owns only FREE controls, no Module engine. */
    for (u32 device = 0; device < tu_device_count; ++device)
        while (tu_stream_retire_controls(device)) {}
#else
#if TU_HAS_UNIT_31
    tu_event_progress();
#endif
#if TU_HAS_UNIT_36
    for (u32 device = 0; device < tu_device_count; ++device) {
        TuStreamCard *card = &tu_stream_cards[device];

```

`tu_stream_progress` 先更新 Event 的依赖状态，再逐张卡检查 Compute 与 Copy 引擎上的作业。`tu_stream_retire_engine` 回收已结束作业，把作业的成功或失败结果记入相应 Stream；回收操作本身成功时，即使作业结果是错误，这个辅助函数仍返回 OK。随后 `tu_stream_retire_controls` 处理队首的 WAIT/FREE：尚未就绪时保留队列项，成功时移走控制项，失败时记错并取消该 Stream 剩余的队列项；它返回的是队列是否发生变化。处理完控制项后，函数尝试启动各引擎可执行的队首作业，遇到 BUSY 就保留原位置等待重试。只有引擎回收或启动辅助函数自身返回非 OK 时，本次 `tu_stream_progress` 才返回 EXECUTION，否则返回 OK。

```c
        if (tu_stream_retire_engine(card, false) != TU_UAPI_OK ||
            tu_stream_retire_engine(card, true) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        while (tu_stream_retire_controls(device)) {}
        if (tu_stream_start_engine(card, device, false) != TU_UAPI_OK ||
            tu_stream_start_engine(card, device, true) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
#else
    for (u32 device = 0; device < tu_device_count; ++device) {
        TuStreamCard *card = &tu_stream_cards[device];
        int status;

        if (card->active_job) {
#if TU_HAS_UNIT_33
            if (card->active_stream &&
                card->active_stream->fifo[card->active_stream->head].kind ==
                    TU_STREAM_ENTRY_COPY)
                status = tu_copy_job_poll(card->active_job);
            else
#endif
                status = tu_module_job_poll(card->active_job);
            if (status != TU_UAPI_NOT_READY) {
                if (card->active_stream) {
                    TuStream *stream = card->active_stream;
                    TuStreamEntry *entry = &stream->fifo[stream->head];
                    int result;

```

`TU_UAPI_NOT_READY` 表示 Job 仍等待设备或前驱结果，不能把它当作完成；`TU_UAPI_EXECUTION` 则保存失败终态。清理按 Job、Version、Exec 的引用顺序进行。未结束的设备访问使对象继续被持有。

```c
                    if (!stream->count || entry->job != card->active_job)
                        return TU_UAPI_EXECUTION;
#if TU_HAS_UNIT_33
                    if (entry->kind == TU_STREAM_ENTRY_COPY)
                        status = tu_copy_job_reap(card->active_job,
                                                   &result);
                    else
#endif
                        status = tu_module_job_reap(card->active_job,
                                                     &result);
                    if (status != TU_UAPI_OK)
                        return TU_UAPI_EXECUTION;
                    stream->retired_tail = entry->tail;
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
                    tu_stream_note_error(stream, entry->tail, result);
#else
                    if (result != TU_UAPI_OK && !stream->first_error_seq) {
                        stream->first_error_seq = entry->tail;
                        stream->first_error = result;
                    }
#endif
                    stream->head = (stream->head + 1U) %
                                   TU_STREAM_FIFO_CAPACITY;
                    --stream->count;
#if TU_HAS_UNIT_31 || TU_HAS_UNIT_18
                    if (stream->canceled_tail) {
#if !TU_HAS_UNIT_32
                        if (!stream->first_error_seq) {
                            stream->first_error_seq =
                                stream->canceled_first;
                            stream->first_error = TU_UAPI_EXECUTION;
                        }
#endif
                        stream->retired_tail = stream->canceled_tail;
                        stream->canceled_tail = 0;
                        stream->canceled_first = 0;
                    }
#endif
                }
                card->active_job = 0;
                card->active_stream = NULL;
#if TU_HAS_UNIT_31
                tu_event_progress();
#endif
            }
        }
#if TU_HAS_UNIT_31 || TU_HAS_UNIT_18
        /* WAIT heads do not own the physical card.  Retire every ready
         * dependency before choosing the next executable Job. */
        while (tu_stream_retire_controls(device)) {}
#endif
        if (card->active_job || card->sync_job)
            continue;
        TuStream *next = tu_stream_next(device);

```

`tu_stream_next` 只选 FIFO 队首，内部节点按同一 Job 的游标推进。`TU_UNIT` 守卫限定本章过渡执行器的编译范围；后续 U41 resident IB 改的是内层提交载体。公开 accepted tail 与 Event 前缀仍只前进一次。

```c
        if (next) {
            card->active_stream = next;
            card->active_job = next->fifo[next->head].job;
#if TU_HAS_UNIT_33
            if (next->fifo[next->head].kind == TU_STREAM_ENTRY_COPY)
                status = tu_copy_job_start(card->active_job);
            else
#endif
                status = tu_module_job_start(card->active_job);
            if (status == TU_UAPI_BUSY) {
                card->active_job = 0;
                card->active_stream = NULL;
            } else if (status != TU_UAPI_OK) {
                return TU_UAPI_EXECUTION;
            }
        }
    }
#endif
#endif
    return TU_UAPI_OK;
}
```

## 回放数值与生命周期检查

固定六节点图依次执行 H2D、D2D、RV32 Kernel、Event 与 D2H，多轮回放逐项比较数值；每次 Launch 只增加一个 Stream ticket。入队后更新 Exec 不改旧 Job 参数，公开 Exec handle 关闭后已排队 Job 仍凭自身 Version 引用完成；错误节点终止整图并保留首个结果，取消仅作用于未启动 Job。

| 检查 | 预期 |
|---|---|
| 六节点多轮数值 | 每轮 D2H 输出与预期逐项一致 |
| 单次提交 | 内部命令逐项推进，公开 tail 只退休一次 |
| BUSY/错误/取消 | BUSY 保留队首；错误停止后继；未启动项可取消 |
| 旧代或无效用户入口 | 返回 `STALE`，不占新 ticket |

单卡和六卡都执行同一数值、ticket 与错误退休检查。

## 错误、取消与验收

任一内部命令失败都使整个 Graph Job 以一个结果退休；Stream 的首错、Event 快照和 Reset/Task exit 仍走现有统一通道。不能把一个已启动图从中间撤销后当成功完成，也不能把后续节点作为独立公开 ticket。模板销毁不影响 Exec，ExecDestroy 关闭后新 Launch 立即 stale，但已排队的版本引用继续保护私有参数与命令页直到退休。

先 `python3 examples/tutorial/build.py --unit 40 --profile reference`，再分别 `python3 examples/tutorial/run.py --unit 40 --profile reference --devices 1` 与 `--devices 6`。核对 `TU U40 CHECK replay=1 fifo-one=1 multi-round=1 mixed-copy=1` 和累计 `TU UNIT PASS unit=40`。development 完成回放入口后再验证单 Job FIFO、逐节点结果与资源释放；吞吐由 [U60](../part-12-integrated-system/61-integrated-system-workload.md#正式-qwen-性能运行) 的正式负载入口记录。

[U41](42-resident-indirect-buffers.md) 将内部命令存成 resident IB，保留单 Job、公开 ticket 和 Version 引用。[Level Zero Command List](https://oneapi-src.github.io/level-zero-spec/level-zero/latest/core/api/apis/command_list.html) 可作列表与队列分层参照。

## Development 复现

`run` 先构建本章 development profile，再启动固定程序；以下两档分别覆盖单卡和六卡。

```bash
make -C examples/tutorial run UNIT=40 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=40 PROFILE=development DEVICES=6
```

单卡检查本章的局部状态、数值与错误边界。六卡沿同一机制逐卡核对对象身份和完成结果。通过与否以本次构建和运行输出为准。
