# U38：Graph 回放作为一个 Stream 作业

[U37](37-graph-instantiation.md) 已生成稳定拓扑和持有资源的 GraphExec；U38 将其作为一个 Stream FIFO 作业接受和退休。一次 `GraphLaunch` 只取得一个逻辑 ticket，排队 Job 固定当时的 Version；启动后内部节点按编译顺序推进，最后节点完成才发布 Global Fence。当前执行器通过 KMD 逐命令提交，下一章 [U39](39-resident-indirect-buffers.md) 才把同一预编译序列放进 resident IB。

## 入队时确定版本与 Context

GraphExec handle 解析 owner、slot 和 generation，确认 Context 与 resource epoch 未变，然后取得当时 active bank 的引用。排队实例 `TuGraphJob` 保留 `TuGraphExec*` 和 `TuGraphVersion*`，后续更新不能让已接纳作业读取新参数。Stream 验证自身 identity、FIFO 容量、device 和 Context；成功后只增加一次 accepted tail。失败则撤销准备好的 Job，不污染队列，也不占一次 ticket。

作业实际启动才取得 VM execution hold 与 Fence。遇到 BUSY，FIFO 头保留原顺序和引用，下一轮重试。完成时经 Ring/Fence 观察结果，向 Stream 传递成功或错误，并由统一退休路径推进 tail、通知 Event；取消只允许尚未启动的排队实例。Exec 的静态资源引用与执行期 hold 不能合成一个布尔值。

## Graph Job 与不可变版本引用

Job state 是 PREPARED、SUBMITTED、TERMINAL。U38 的条件编译分支逐条消费已编译命令，但从不为每条命令创建 Stream FIFO 项；U39 分支稍后改为批量 outer INDIRECT。下列代码还展示回收与公开 handle 关闭后等待最后 Job 引用的路径。

```c
#if TU_UNIT >= 38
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
#if TU_UNIT >= 39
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
#if TU_UNIT >= 39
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
#if TU_UNIT >= 39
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

`tu_graph_job_get` 解析队首 Job，旧代或已关闭 Exec 返回 `TU_UAPI_STALE` 而不启动设备。已接纳 Job 的版本引用持续到退休或安全取消。队列清理必须等待在途对象退出，错误沿本次调用链返回。

```c
    if (!job)
        return TU_UAPI_STALE;
    if (job->state == TU_GRAPH_JOB_TERMINAL)
        return job->result;
    if (job->state == TU_GRAPH_JOB_PREPARED)
        return TU_UAPI_NOT_READY;
#if TU_UNIT >= 39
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

## 一个 Stream FIFO 项的接纳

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
#if TU_UNIT >= 38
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

`tu_stream_retire_engine` 接收某个内部命令的真实完成并推进 Job 游标，只有整图完成才返回 `TU_UAPI_OK`。公开 Stream FIFO 仍只拥有一次 Graph Job 和一个 ticket。错误命令阻止后续节点并作为同一 Job 首错退休。

```c
    if (!job || !stream)
        return TU_UAPI_OK;
    if (!stream->count)
        return TU_UAPI_EXECUTION;
    entry = &stream->fifo[stream->head];
    if (entry->job != job ||
        (copy ? entry->kind != TU_STREAM_ENTRY_COPY :
                entry->kind != TU_STREAM_ENTRY_JOB
#if TU_UNIT >= 38
                && entry->kind != TU_STREAM_ENTRY_GRAPH
#endif
                ))
        return TU_UAPI_EXECUTION;
    status = copy ? tu_copy_job_poll(job) :
#if TU_UNIT >= 38
             entry->kind == TU_STREAM_ENTRY_GRAPH ?
             tu_graph_job_poll(job) :
#endif
             tu_module_job_poll(job);
    if (status == TU_UAPI_NOT_READY)
        return TU_UAPI_OK;
    status = copy ? tu_copy_job_reap(job, &result) :
#if TU_UNIT >= 38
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
#if TU_UNIT >= 38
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

int tu_stream_progress(void)
{
#if TU_UNIT >= 22
    tu_event_progress();
#endif
#if TU_UNIT >= 27
    for (u32 device = 0; device < tu_device_count; ++device) {
        TuStreamCard *card = &tu_stream_cards[device];

```

在 `tu_stream_cards` 所在分支结束后，源码转入 `tu_stream_retire_engine` 所在路径。失败时后续节点不应被误记为已经执行。已经取得的引用须按原对象寿命释放。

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
#if TU_UNIT >= 24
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
#if TU_UNIT >= 24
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
#if TU_UNIT >= 23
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
#if TU_UNIT >= 22
                    if (stream->canceled_tail) {
#if TU_UNIT < 23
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
#if TU_UNIT >= 22
                tu_event_progress();
#endif
            }
        }
#if TU_UNIT >= 22
        /* WAIT heads do not own the physical card.  Retire every ready
         * dependency before choosing the next executable Job. */
        while (tu_stream_retire_controls(device)) {}
#endif
        if (card->active_job || card->sync_job)
            continue;
        TuStream *next = tu_stream_next(device);

```

`tu_stream_next` 只选 FIFO 队首，内部节点按同一 Job 的游标推进。`TU_UNIT` 守卫限定本章过渡执行器的编译范围；后续 U39 resident IB 改的是内层提交载体。公开 accepted tail 与 Event 前缀仍只前进一次。

```c
        if (next) {
            card->active_stream = next;
            card->active_job = next->fifo[next->head].job;
#if TU_UNIT >= 24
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
    return TU_UAPI_OK;
}
```

## 固定六节点、多轮回放

固定测试使用真实 BO/GPUVA/Module，六次 Kernel 节点重复写出相同加法结果。它一次排入四个 Graph Job，第五次应 BUSY；完成后再跑第二轮并逐 lane 校验。这里的六节点已经超过 FIFO 深度，因而可以直接证明没有按节点入队。随后另建两页输入和一页输出的 pinned host memory，将三个 BO 清零，再捕获 H2D、H2D、Kernel、D2H，核对捕获不改 Ring tail、闲置 Exec 阻止注销 pin，运行后由真实 D2H 写回逐 lane 结果。

```c
#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "graph.h"
#include "module.h"
#include "pin.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"

#define U38_PAGE 65536ULL
#define U38_WORDS 32U
#define U38_PROGRESS_LIMIT 20000000U
#define U38_USER_BASE 0x700000ULL
#define U38_USER_PAGE 4096ULL

extern const u8 tu_gpu_module_add_start[], tu_gpu_module_add_end[];

typedef struct TuU38Fixture {
    TuTask owner;
    DmaBuffer bounce;
    u64 context;
    u64 bo[3];
    u64 va[3];
    u64 module;
    u64 function;
    u64 stream;
    u64 graph;
    u64 exec;
    u64 user_physical[3];
    u64 pin[3];
    u32 card;
} TuU38Fixture;

static TuU38Fixture tu_u38_fixture;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U38 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

```

`tu_bo_transfer_begin` 为内部 Copy 节点取得 BO 和 DMA 在途引用，须等实际完成才允许下一节点。`tu_puts` 所在用户标记只是测试观察，不参与设备完成判断。最后节点成功后才发布 Global Fence，否则整张图以错误退休。

```c
static int transfer(TuU38Fixture *fixture, u32 index, bool from_vram)
{
    TuBoTransfer token = {0};
    int status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                    fixture->bo[index], 0, fixture->bounce.phys_addr,
                    U38_WORDS * sizeof(u32), from_vram, &token);

    if (status != TU_UAPI_OK)
        return fail("transfer-begin", fixture->card, status);
    status = tu_bo_transfer_wait(&token);
    if (!token.quiet)
        return fail("transfer-not-quiet", fixture->card, status);
    tu_bo_transfer_end(&token);
    return status == TU_UAPI_OK ? 0 :
           fail("transfer-wait", fixture->card, status);
}

static int setup(TuU38Fixture *fixture, u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 image_bytes = (u32)(tu_gpu_module_add_end - tu_gpu_module_add_start);
    int status;

```

`tu_gpu_module_add_start` 为 Kernel 节点固定 Module function 与参数工作区，尺寸仍受 `TU_MODULE_IMAGE_MAX` 限制。图中后继节点只有在前驱真实退休后才被提交。内部任一错误停止游标并作为单 Job 结果向 Stream 传播。

```c
    fixture->card = card;
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x3800U + card;
    if (!image_bytes || image_bytes > TU_MODULE_IMAGE_MAX ||
        (image_bytes & 3U) || dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("bounce", card, -1);
    status = tu_context_create(&fixture->owner, card, &fixture->context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    for (u32 i = 0; i < 3U; ++i) {
        fixture->va[i] = 0x40000ULL + (u64)i * U38_PAGE;
        status = tu_bo_create(&fixture->owner, fixture->context,
                              U38_PAGE, &fixture->bo[i]);
        if (status != TU_UAPI_OK)
            return fail("bo", card, status);
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  fixture->va[i], U38_PAGE,
                                  &fixture->va[i]);
        if (status != TU_UAPI_OK)
            return fail("gpuva", card, status);
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[i], fixture->bo[i], 0,
                               U38_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W);
        if (status != TU_UAPI_OK)
            return fail("map", card, status);
    }
    status = tu_module_load(&fixture->owner, fixture->context,
                 tu_gpu_module_add_start, image_bytes, 12U, 0U,
                 &fixture->module);
    if (status != TU_UAPI_OK)
        return fail("module", card, status);
    status = tu_module_function_get(&fixture->owner, fixture->module,
                                     main_name, &fixture->function);
    if (status != TU_UAPI_OK)
        return fail("function", card, status);
    status = tu_stream_create(&fixture->owner, fixture->context,
                              &fixture->stream);
    if (status != TU_UAPI_OK)
        return fail("stream", card, status);
    for (u32 lane = 0; lane < U38_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = 100U + lane + card;
    if (transfer(fixture, 0U, false))
        return -1;
    for (u32 lane = 0; lane < U38_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = 900U + 3U * lane;
    return transfer(fixture, 1U, false);
}

```

`tu_graph_begin` 建立捕获模板，回放入口则需解析已实例化 Exec 的 owner、slot 与 generation。两条路径共享 Context 权限检查，但不会让捕获态模板直接进入设备。被拒绝的旧代或无效 handle 保持队列 tail 原值。

```c
static int capture(TuU38Fixture *fixture)
{
    u32 args[3] = {(u32)fixture->va[0], (u32)fixture->va[1],
                   (u32)fixture->va[2]};
    int status = tu_graph_begin(&fixture->owner, fixture->context,
                                 fixture->stream);

    if (status != TU_UAPI_OK)
        return fail("begin", fixture->card, status);
    for (u32 i = 0; i < 6U; ++i) {
        status = tu_graph_capture_kernel(&fixture->owner,
                   fixture->context, fixture->stream, fixture->function,
                   args, sizeof(args), 1U, 32U, 0U);
        if (status != TU_UAPI_OK)
            return fail("capture-six", fixture->card, status);
    }
    status = tu_graph_end(&fixture->owner, fixture->stream,
                           &fixture->graph);
    if (status != TU_UAPI_OK)
        return fail("end", fixture->card, status);
    status = tu_graph_instantiate(&fixture->owner, fixture->graph,
                                   &fixture->exec);
    if (status != TU_UAPI_OK)
        return fail("instantiate", fixture->card, status);
    status = tu_graph_destroy(&fixture->owner, fixture->graph);
    fixture->graph = 0;
    return status == TU_UAPI_OK ? 0 : fail("template-drop", fixture->card,
                                          status);
}

static int drain(TuU38Fixture *fixture)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U38_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, fixture->stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", fixture->card, -1);
    }
    return status == TU_UAPI_OK ? 0 : fail("terminal", fixture->card,
                                           status);
}

static int replay(TuU38Fixture *fixture)
{
    int status;

```

`tu_gpu_vm_unmap` 要等 Graph Job 对映射的 execution hold 结束才能撤销 GPUVA。前一步 `TU_UAPI_OK` 不代表任意后续资源都已静止；队列中的单 Job 仍按节点完成序列持有 BO、Pin 与 Version。

```c
    if (tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                         fixture->va[2], U38_PAGE) != TU_UAPI_BUSY ||
        tu_gpuva_release(&fixture->owner, fixture->context,
                          fixture->va[2], U38_PAGE) != TU_UAPI_BUSY ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo[2]) != TU_UAPI_BUSY)
        return fail("idle-exec-mapping-ref", fixture->card, -1);
    for (u32 round = 0; round < 2U; ++round) {
        for (u32 item = 0; item < TU_STREAM_FIFO_CAPACITY; ++item) {
            status = tu_graph_launch(&fixture->owner, fixture->exec,
                                      fixture->stream);
            if (status != TU_UAPI_OK)
                return fail("fifo-four", fixture->card, status);
        }
        status = tu_graph_launch(&fixture->owner, fixture->exec,
                                  fixture->stream);
        if (status != TU_UAPI_BUSY)
            return fail("fifo-fifth", fixture->card, status);
        if (drain(fixture))
            return -1;
    }
    memset(fixture->bounce.cpu_addr, 0, U38_WORDS * sizeof(u32));
    if (transfer(fixture, 2U, true))
        return -1;
    for (u32 lane = 0; lane < U38_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
             100U + lane + fixture->card + 900U + 3U * lane)
            return fail("value", fixture->card, (int)lane);
    return 0;
}

static int mixed_copy(TuU38Fixture *fixture)
{
    u32 args[3] = {(u32)fixture->va[0], (u32)fixture->va[1],
                   (u32)fixture->va[2]};
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card].bar[0].addr;
    TuCopyAsync copy = {0};
    u64 root = 0, graph = 0, exec = 0;
    u32 before;
    u32 phase = 0;
    int result = -1;

```

`tu_task_allocate_page` 为用户固定输入建立页，Graph Copy 节点通过 Pin/BO 引用保留它的 DMA 寿命。Job 仍归一次 Stream 提交，Global Fence 不随中间页或节点完成而提前前进。页分配或映射失败撤销本次候选 Job。

```c
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE, &root) != 0)
        return fail("mixed-root", fixture->card, -1);
    phase = 1;
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    for (u32 i = 0; i < 3U; ++i) {
        phase = 10U + i * 3U;
        if (tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                                   &fixture->user_physical[i]) != 0)
            goto done;
        phase = 11U + i * 3U;
        if (tu_task_map_page(&fixture->owner,
                             U38_USER_BASE + (u64)i * U38_USER_PAGE,
                             fixture->user_physical[i],
                             PTE_U | PTE_R | PTE_W) != 0)
            goto done;
        phase = 12U + i * 3U;
        if (tu_pin_register(&fixture->owner,
                             U38_USER_BASE + (u64)i * U38_USER_PAGE,
                             U38_USER_PAGE,
                             i == 2U ? (TU_HOST_ACCESS_READ |
                                        TU_HOST_ACCESS_WRITE) :
                                       TU_HOST_ACCESS_READ,
                             &fixture->pin[i]) != TU_UAPI_OK)
            goto done;
        memset((void *)fixture->user_physical[i], 0, U38_USER_PAGE);
    }
    phase = 2;
    for (u32 lane = 0; lane < U38_WORDS; ++lane) {
        ((u32 *)fixture->user_physical[0])[lane] =
            100U + lane + fixture->card;
        ((u32 *)fixture->user_physical[1])[lane] = 900U + 3U * lane;
    }
    memset(fixture->bounce.cpu_addr, 0, U38_WORDS * sizeof(u32));
    for (u32 i = 0; i < 3U; ++i)
        if (transfer(fixture, i, false))
            goto done;
    phase = 3;
    before = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_graph_begin(&fixture->owner, fixture->context,
                       fixture->stream) != TU_UAPI_OK)
        goto done;
    phase = 4;
    copy.context = fixture->context;
    copy.stream = fixture->stream;
    copy.bytes = U38_WORDS * sizeof(u32);
    copy.direction = TU_BO_COPY_H2D;
    for (u32 i = 0; i < 2U; ++i) {
        copy.pin = fixture->pin[i];
        copy.bo = fixture->bo[i];
        if (tu_stream_copy_async(&fixture->owner, &copy) != TU_UAPI_OK)
            goto done;
    }
```

在 `TU_UAPI_OK` 所在分支结束后，源码转入 `tu_stream_launch_async` 所在路径。失败时后续节点不应被误记为已经执行。已经取得的引用须按原对象寿命释放。

```c
    phase = 5;
    if (tu_stream_launch_async(&fixture->owner, fixture->context,
                               fixture->stream, fixture->function,
                               args, sizeof(args), 1U, 32U, 0U) !=
        TU_UAPI_OK)
        goto done;
    phase = 6;
    copy.pin = fixture->pin[2];
    copy.bo = fixture->bo[2];
    copy.direction = TU_BO_COPY_D2H;
    if (tu_stream_copy_async(&fixture->owner, &copy) != TU_UAPI_OK ||
        tu_graph_end(&fixture->owner, fixture->stream, &graph) != TU_UAPI_OK ||
        !graph || regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != before ||
        tu_graph_instantiate(&fixture->owner, graph, &exec) != TU_UAPI_OK ||
        !exec ||
        tu_graph_destroy(&fixture->owner, graph) != TU_UAPI_OK)
        goto done;
    phase = 7;
    graph = 0;
    if (tu_pin_unregister(&fixture->owner, fixture->pin[0]) !=
            TU_UAPI_BUSY ||
        tu_graph_launch(&fixture->owner, exec,
                         fixture->stream) != TU_UAPI_OK ||
        drain(fixture))
        goto done;
    phase = 8;
    for (u32 lane = 0; lane < U38_WORDS; ++lane)
        if (((u32 *)fixture->user_physical[2])[lane] !=
            100U + lane + fixture->card + 900U + 3U * lane)
            goto done;
    result = 0;
done:
    if (exec && tu_graph_exec_destroy(&fixture->owner, exec) != TU_UAPI_OK)
        result = -1;
    if (graph && tu_graph_destroy(&fixture->owner, graph) != TU_UAPI_OK)
        result = -1;
    return result ? fail("mixed-copy", fixture->card, (int)phase) : 0;
}

static int cleanup(TuU38Fixture *fixture)
{
    int result = 0;

```

`tu_graph_destroy` 关闭模板 handle，而已成功实例化的 Exec 继续持有自己编译好的版本。队列中的 Job 持有 Version 和参数页直到真实退休，ExecDestroy 只阻止新 Launch。设备仍在途时清理路径保留引用。

```c
    if (fixture->graph && tu_graph_destroy(&fixture->owner,
                                           fixture->graph) != TU_UAPI_OK)
        result = -1;
    if (fixture->exec && tu_graph_exec_destroy(&fixture->owner,
                                                fixture->exec) != TU_UAPI_OK)
        result = -1;
    if (fixture->stream && tu_stream_destroy(&fixture->owner,
                                             fixture->stream) != TU_UAPI_OK)
        result = -1;
    if (fixture->module && tu_module_unload(&fixture->owner,
                                            fixture->module) != TU_UAPI_OK)
        result = -1;
    for (u32 i = 0; i < 3U; ++i)
        if (fixture->pin[i] &&
            tu_pin_unregister(&fixture->owner,
                               fixture->pin[i]) != TU_UAPI_OK)
            result = -1;
    for (u32 i = 0; i < 3U; ++i) {
        if (fixture->va[i] &&
            tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                             fixture->va[i], U38_PAGE) != TU_UAPI_OK)
            result = -1;
        if (fixture->va[i] &&
            tu_gpuva_release(&fixture->owner, fixture->context,
                              fixture->va[i], U38_PAGE) != TU_UAPI_OK)
            result = -1;
        if (fixture->bo[i] &&
            tu_bo_destroy(&fixture->owner, fixture->context,
                           fixture->bo[i]) != TU_UAPI_OK)
            result = -1;
    }
    if (fixture->context && tu_context_destroy(&fixture->owner,
                                                fixture->context) != TU_UAPI_OK)
        result = -1;
    if (fixture->bounce.cpu_addr)
        dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    return result;
}

int tu_test_unit38(void)
{
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuU38Fixture *fixture = &tu_u38_fixture;
        int status;

        memset(fixture, 0, sizeof(*fixture));
        status = setup(fixture, card);
        if (!status)
            status = capture(fixture);
        if (!status)
            status = replay(fixture);
        if (!status)
            status = mixed_copy(fixture);
        if (cleanup(fixture) || status)
            return -1;
    }
    tu_puts("TU U38 CHECK replay=1 fifo-one=1 multi-round=1 mixed-copy=1\n");
    return 0;
}
```

## RV64 公开入口负路径

```c
#include "runtime.h"

int main(int slot)
{
    TuU64 stream = 0;

    (void)slot;
    if (tu_runtime_set_device(0) != TU_UAPI_OK ||
        tu_runtime_stream_create(&stream) != TU_UAPI_OK ||
        tu_runtime_graph_launch(0, stream) != TU_UAPI_STALE ||
        tu_runtime_stream_destroy(stream) != TU_UAPI_OK)
        return 38;
    return 0;
}
```

## 错误、取消与验收

任一内部命令失败都使整个 Graph Job 以一个结果退休；Stream 的首错、Event 快照和 Reset/Task exit 仍走现有统一通道。不能把一个已启动图从中间撤销后当成功完成，也不能把后续节点作为独立公开 ticket。模板销毁不影响 Exec，ExecDestroy 关闭后新 Launch 立即 stale，但已排队的版本引用继续保护私有参数与命令页直到退休。

服务端先 `python3 examples/tutorial/build.py --unit 38 --profile reference`，再分别 `python3 examples/tutorial/run.py --unit 38 --profile reference --devices 1` 与 `--devices 6`。核对 `TU U38 CHECK replay=1 fifo-one=1 multi-round=1 mixed-copy=1` 和累计 `TU UNIT PASS unit=38`。development 当前为 build-only，完成回放 TODO 后须另行验证单 Job FIFO、逐节点结果与资源释放；吞吐由 [U58](../part-12-integrated-system/58-integrated-system-workload.md#正式-qwen-性能运行) 的正式负载入口记录。

[U39](39-resident-indirect-buffers.md) 保留 U38 的单 Job、单公开 ticket 与 Version 引用，但把内部命令存成 resident IB，让 Launch 只提交受限外层描述符。无论执行载体如何变化，失败的内部节点都使整张图以一个错误退休，后续节点不能假报完成。[Level Zero Command List](https://oneapi-src.github.io/level-zero-spec/level-zero/latest/core/api/apis/command_list.html) 可作列表与队列分层参照，具体序号和 Fence 仍以本项目为准。
