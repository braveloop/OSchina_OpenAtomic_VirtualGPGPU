# 第31章：Stream异步队列实现

配套程序：U30；运行时使用 `UNIT=30`。

[U29](30-module-kernel-arguments.md) 已把 Module 代码和参数副本绑定到作业寿命；U30 用每 Context 的 Stream FIFO 接受这些作业，并分开软件接受票据与设备真实退休。队首控制项、Kernel 和 Copy 分别推进，只有前序已完成才允许后项运行；失败状态沿队列保存到 Query/Sync，而不是只看 Ring tail。实现重点在前缀快照、票据分配、完成回收与 Task 清理，为 [U31](32-events.md) 的跨流依赖提供可引用的前缀。

## 受信接口与前缀快照

完整源码：{download}`stream.h <../../examples/tutorial/reference/kernel/stream.h>`、{download}`stream.c <../../examples/tutorial/reference/kernel/stream.c>`。长函数按连续代码段呈现；标为“示意片段”的旧 `TU_UNIT` 门控不用于现行 U30 编译，实际能力条件以 `TU_HAS_UNIT_xx` 为准。

### 流接口声明（上段）

```c
#ifndef RVOS_TUTORIAL_STREAM_H
#define RVOS_TUTORIAL_STREAM_H

#include "context.h"

#define TU_STREAM_CAPACITY 8U
#define TU_STREAM_FIFO_CAPACITY 4U

#if TU_HAS_UNIT_31
typedef struct TuStream TuStream;
typedef struct TuEventSnapshot TuEventSnapshot;
typedef struct TuStreamPrefix {
    TuStream *source;
    TuTask *owner;
    TuContext *context;
    u64 context_handle;
    u64 tail;
    u64 resource_epoch;
    u64 device_generation;
    u32 owner_slot;
    u32 owner_generation;
    int result;
    bool terminal;
} TuStreamPrefix;

int tu_stream_prefix_capture(TuTask *owner, u64 stream,
                             TuContext *expected, TuStreamPrefix *prefix);
int tu_stream_prefix_poll(TuStreamPrefix *prefix);
void tu_stream_prefix_put(TuStreamPrefix *prefix);
int tu_stream_wait_event(TuTask *owner, u64 stream,
                          TuContext *expected, TuEventSnapshot *snapshot);
#endif

int tu_stream_create(TuTask *owner, u64 context_handle, u64 *handle);
int tu_stream_destroy(TuTask *owner, u64 handle);
int tu_stream_query(TuTask *owner, u64 handle);
int tu_stream_sync(TuTask *owner, u64 handle);
```

头文件先声明创建、查询、同步和异步接受入口。Stream 句柄仍按 owner 与代际校验，用户不能写内部 FIFO。其余声明在下一段接入事件、取消与作用域收口。

> **示意片段**：说明 Stream 条目记录队列状态、票据、资源引用和完成结果。

```c
int tu_stream_launch_async(TuTask *owner, u64 context_handle, u64 stream,
                            u64 function, const void *params,
                            u32 param_bytes, u32 grid, u32 block,
                            u32 shared_bytes);
int tu_stream_launch_sync(TuTask *owner, u64 context_handle,
                           u64 function, const void *params,
                           u32 param_bytes, u32 grid, u32 block,
                           u32 shared_bytes);
int tu_stream_progress(void);
int tu_stream_wait_result(TuTask *owner, u64 handle, u64 tail);
bool tu_stream_device_busy(u32 device);
int tu_stream_cancel_owner(TuTask *owner);
bool tu_stream_owner_quiet(TuTask *owner);
int tu_stream_drop_owner(TuTask *owner);
int tu_stream_scope_preflight(TuContext *context);
int tu_stream_scope_drop(TuContext *context);
#if TU_UNIT >= 25
int tu_stream_cancel_queued(TuTask *owner, u64 handle);
u64 tu_stream_exit_cancel_job_count(void);
u64 tu_stream_exit_cancel_wait_count(void);
#endif
#if TU_UNIT >= 26
int tu_stream_copy_async(TuTask *owner, const TuCopyAsync *request);
#if TU_UNIT >= 27
int tu_stream_copy_2d_async(TuTask *owner, const TuCopy2DAsync *request);
#endif
#if TU_UNIT >= 28
int tu_stream_copy_d2d_async(TuTask *owner, const TuCopyD2DAsync *request);
#endif
#endif
#if TU_UNIT >= 32
int tu_stream_pool_free_async(TuTask *owner,
                               const TuPoolFreeAsync *request);
u64 tu_stream_exit_cancel_free_count(void);
u64 tu_stream_free_retire_count(void);
#endif

#endif
```

第二段声明 Copy、WaitEvent、CancelQueued 与设备推进的受信函数。控制项不会占用 Copy 或 Compute 硬件活跃槽。头文件只提供调用边界，不暴露可写的设备完成计数。

```c
int tu_stream_prefix_capture(TuTask *owner, u64 handle,
                             TuContext *expected, TuStreamPrefix *prefix)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    TuContext *context;
    u32 device;
    u64 generation;
    int status;

    if (!prefix || !expected)
        return TU_UAPI_INVALID;
    if (!stream || stream->context != expected)
        return TU_UAPI_STALE;
    status = tu_context_acquire(owner, stream->context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context != expected ||
        tu_context_resource_epoch(context) != stream->resource_epoch) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    status = tu_context_info(owner, stream->context_handle, &device,
                              &generation);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
    if (device != stream->device) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    if (stream->internal_refs == ~0U) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    *prefix = (TuStreamPrefix){0};
    prefix->source = stream;
    prefix->owner = owner;
    prefix->context = context;
    prefix->context_handle = stream->context_handle;
    prefix->tail = stream->accepted_tail;
    prefix->resource_epoch = stream->resource_epoch;
    prefix->device_generation = generation;
    prefix->owner_slot = owner->slot;
    prefix->owner_generation = owner->generation;
    ++stream->internal_refs;
    return TU_UAPI_OK;
}
```

捕获保存当时 accepted tail、最早错误与 Context 强引用。Event 和 WAIT_GPU 因此可在原 Event 销毁后继续观察旧前缀。只读查询不会借捕获动作偷偷推进设备。

```c
int tu_stream_prefix_poll(TuStreamPrefix *prefix)
{
    int status;

    if (!prefix)
        return TU_UAPI_INVALID;
    if (prefix->terminal)
        return prefix->result;
    if (!prefix->source)
        return TU_UAPI_EXECUTION;
    if (!prefix->owner || !prefix->context ||
        prefix->owner->slot != prefix->owner_slot ||
        prefix->owner->generation != prefix->owner_generation)
        status = TU_UAPI_STALE;
    else {
        TuContext *current;
        u32 device;
        u64 generation;

        status = tu_context_validate_identity(prefix->owner,
                                               prefix->context_handle,
                                               &current);
        if (status == TU_UAPI_OK) {
            status = tu_context_info(prefix->owner,
                                      prefix->context_handle, &device,
                                      &generation);
            if (status == TU_UAPI_OK &&
                (current != prefix->context ||
                 tu_context_resource_epoch(current) !=
                     prefix->resource_epoch ||
                 generation != prefix->device_generation ||
                 device != prefix->source->device))
                status = TU_UAPI_STALE;
        }
    }
    if (status != TU_UAPI_OK)
        goto terminal;
    status = tu_stream_prefix(prefix->source, prefix->tail);
    if (status == TU_UAPI_NOT_READY)
        return status;
terminal:
    if (status == TU_UAPI_OK || status < 0) {
        prefix->terminal = true;
        prefix->result = status;
        tu_stream_prefix_detach(prefix);
    }
    return status;
}
```

poll 核对快照 owner 与 Context 仍可用，然后比较真实 retired tail。尚未退休的前缀报告未就绪，已退休才返回该区间的最早错误。后来的取消不能覆盖更早的执行故障。

## 身份、同步与新作业接受

### 流创建

```c
int tu_stream_create(TuTask *owner, u64 context_handle, u64 *handle)
{
    TuStream *stream = NULL;
    TuContext *context;
    u32 generation;
    int status;

    if (!owner || !handle)
        return TU_UAPI_INVALID;
    *handle = 0;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (!tu_streams[i].active && tu_streams[i].generation != ~0U) {
            stream = &tu_streams[i];
            break;
        }
    if (!stream) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    generation = stream->generation + 1U;
    *stream = (TuStream){0};
    stream->generation = generation;
    stream->owner = owner;
    stream->context = context; /* Strong until empty Destroy/scope cleanup. */
    stream->context_handle = context_handle;
    stream->resource_epoch = tu_context_resource_epoch(context);
    stream->owner_slot = owner->slot;
    stream->owner_generation = owner->generation;
    stream->device = tu_context_device(context);
    stream->active = true;
    *handle = tu_stream_handle(stream);
    return TU_UAPI_OK;
}
```

创建先取得 Context 并选空的有代际 Stream 槽。accepted_tail 和 retired_tail 从同一起点开始。句柄发布前还要记录卡号和 owner tuple。

```c
int tu_stream_destroy(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);

    if (!stream)
        return TU_UAPI_STALE;
    if (stream->count || stream->internal_refs)
        return TU_UAPI_BUSY; /* Unlike CUDA, no deferred Destroy. */
    tu_context_put(stream->context);
    stream->context = NULL;
    stream->active = false;
    return TU_UAPI_OK;
}
```

销毁只接受原 owner 的当前句柄。队列或活跃硬件工作未安静时不能放开 Context。所有检查成功后才清空 Stream 槽。

```c
int tu_stream_query(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    int status;

    if (!stream)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
    return tu_stream_prefix(stream, stream->accepted_tail);
}
```

query 读取 Stream 当前前缀状态，不会修改 FIFO。它把软件 accepted 与真实 retired 区分开。运行中的任务不会被假报为完成。

```c
int tu_stream_sync(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    u64 tail;
    int status;

    if (!stream)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
    tail = stream->accepted_tail; /* Immutable prefix for this Sync call. */
    if (stream->internal_refs == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++stream->internal_refs;
#if TU_HAS_UNIT_30
    status = tu_stream_prefix(stream, tail);
    if (status == TU_UAPI_NOT_READY)
        status = tu_task_wait_gpu_stream(owner, handle, tail);
#else
    status = TU_UAPI_NOT_READY;
    for (u32 spin = 0; spin < 20000000U; ++spin) {
        if (tu_stream_progress() != TU_UAPI_OK) {
            status = TU_UAPI_EXECUTION;
            break;
        }
        status = tu_stream_prefix(stream, tail);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status == TU_UAPI_NOT_READY)
        status = TU_UAPI_TIMEOUT;
#endif
    --stream->internal_refs;
    return status;
}
```

Sync 保存调用点的 tail 快照：已退休前缀直接返回其终态，只有尚未完成时才交给 Task 等待；更早仅有 FREE 控制项的阶段保留有界推进。超出等待预算也不会隐式 Reset。

> **示意片段**：示意异步 launch 在 Stream 中登记 ticket、资源引用与提交顺序。

```c
int tu_stream_launch_async(TuTask *owner, u64 context_handle, u64 handle,
                            u64 function, const void *params,
                            u32 param_bytes, u32 grid, u32 block,
                            u32 shared_bytes)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    TuStreamCard *card;
    u64 job;
    u32 device;
    u32 index;
    int status;

    if (!stream || stream->context_handle != context_handle)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
#if TU_UNIT >= 25
    if (stream->closing)
        return TU_UAPI_BUSY;
#endif
    card = &tu_stream_cards[stream->device];
    if (card->sync_job)
        return TU_UAPI_BUSY;
    if (stream->count == TU_STREAM_FIFO_CAPACITY)
        return TU_UAPI_BUSY;
    if (stream->accepted_tail == ~0ULL || card->next_order == ~0ULL)
        return TU_UAPI_NO_MEMORY;
    status = tu_module_job_prepare(owner, context_handle, function, params,
                                    param_bytes, grid, block, shared_bytes,
                                    &job, &device);
    if (status != TU_UAPI_OK)
        return status;
    if (device != stream->device) {
        tu_module_job_cancel(job);
        return TU_UAPI_STALE;
    }
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    stream->fifo[index] = (TuStreamEntry){job,
                                         ++stream->accepted_tail,
                                         ++card->next_order};
    ++stream->count;
    return TU_UAPI_OK;
}
```

Launch 先核对 Stream 与 Context 身份及 FIFO 容量，再准备 ModuleJob。软件 tail 只在准备成功并插入队列后推进。物理 Ring 暂时 BUSY 不会回滚已接受的顺序。

## WAIT 和取消后缀

### 事件等待接纳

> **示意片段**：示意跨 Stream 等待 Event 时的 owner、设备和完成序号检查。

```c
int tu_stream_wait_event(TuTask *owner, u64 handle,
                          TuContext *expected, TuEventSnapshot *snapshot)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    TuStreamCard *card;
    u32 index;
    int status;

    if (!stream || !expected || stream->context != expected)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
#if TU_UNIT >= 25
    if (stream->closing)
        return TU_UAPI_BUSY;
#endif
    card = &tu_stream_cards[stream->device];
    if (card->sync_job || stream->count == TU_STREAM_FIFO_CAPACITY)
        return TU_UAPI_BUSY;
    if (stream->accepted_tail == ~0ULL || card->next_order == ~0ULL)
        return TU_UAPI_NO_MEMORY;
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    if (snapshot)
        tu_event_snapshot_get(snapshot);
    stream->fifo[index] = (TuStreamEntry){0, ++stream->accepted_tail,
                                         ++card->next_order, snapshot,
                                         TU_STREAM_ENTRY_WAIT};
    ++stream->count;
    return TU_UAPI_OK;
}
```

Wait 捕获 Event 快照并把控制项加入 Stream FIFO。等待对象是不可变前缀，不是 Event 当前句柄的浮动尾部。若队列没空位就成对归还快照引用。

> **示意片段**：说明首个失败后的 Stream 队列后缀逐项取消与引用释放。

```c
static void tu_stream_cancel_suffix(TuStream *stream, u32 keep,
                                    int result, bool owner_exit)
{
    u64 first;

    if (keep > stream->count)
        panic("tutorial Stream cancel prefix exceeds FIFO");
    if (keep == stream->count)
        return;
    first = stream->fifo[(stream->head + keep) %
                         TU_STREAM_FIFO_CAPACITY].tail;
    for (u32 j = keep; j < stream->count; ++j) {
        TuStreamEntry *entry = &stream->fifo[(stream->head + j) %
                                             TU_STREAM_FIFO_CAPACITY];

        bool released_wait = entry->kind == TU_STREAM_ENTRY_WAIT &&
                             entry->snapshot != NULL;
        bool released_job = entry->kind == TU_STREAM_ENTRY_JOB;
#if TU_UNIT >= 32
        bool released_free = entry->kind == TU_STREAM_ENTRY_FREE &&
                             entry->free.active;
#endif

        tu_stream_cancel_entry(entry);
        if (owner_exit) {
            if (released_wait)
                ++tu_exit_cancel_waits;
            if (released_job)
                ++tu_exit_cancel_jobs;
#if TU_UNIT >= 32
            if (released_free)
                ++tu_exit_cancel_frees;
#endif
        }
    }
    tu_stream_note_error(stream, first, result);
    if (keep) {
        stream->canceled_first = first;
        stream->canceled_tail = stream->accepted_tail;
    } else {
        stream->retired_tail = stream->accepted_tail;
    }
    stream->count = keep;
}
```

后缀取消区分尚未启动的 Job、WAIT 快照与 FREE 意图。owner_exit 计数只在真实取消对应资源时递增。已经开始的硬件作业不能作为 PREPARED 后缀强行 put。

```c
int tu_stream_cancel_queued(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    u32 keep;
    int status;

    if (!stream)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
    stream->closing = true;
    keep = tu_stream_cards[stream->device].active_stream == stream ? 1U : 0U;
#if TU_HAS_UNIT_36
    if (tu_stream_cards[stream->device].copy_stream == stream)
        keep = 1U;
#endif
    tu_stream_cancel_suffix(stream, keep, TU_UAPI_CANCELLED, false);
    return TU_UAPI_OK;
}
```

公共取消入口只允许原 owner 的活 Stream。关闭新接受与取消排队项是两个不同动作。重复调用不会再次释放已撤销的引用。

## 控制项与两个软件引擎头

### 控制项退役（上段）

```c
static bool tu_stream_retire_controls(u32 device)
{
    bool changed = false;

    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        if (!stream->active || stream->device != device ||
            tu_stream_cards[device].active_stream == stream
#if TU_HAS_UNIT_36
            || tu_stream_cards[device].copy_stream == stream
#endif
            )
            continue;
        while (stream->count) {
            TuStreamEntry *entry = &stream->fifo[stream->head];
            int status;

#if TU_HAS_UNIT_31
            if (entry->kind != TU_STREAM_ENTRY_WAIT
#if TU_HAS_UNIT_18
                && entry->kind != TU_STREAM_ENTRY_FREE
#endif
                )
                break;
#else
            if (entry->kind != TU_STREAM_ENTRY_FREE)
                break;
#endif
#if TU_HAS_UNIT_18
            if (entry->kind == TU_STREAM_ENTRY_FREE)
                status = tu_pool_free_async_poll(&entry->free);
            else
#endif
#if TU_HAS_UNIT_31
            {
                status = tu_stream_identity(stream);
            if (status == TU_UAPI_NOT_READY)
                status = TU_UAPI_STALE;
            if (status == TU_UAPI_OK)
                status = entry->snapshot ?
                         tu_event_wait_result(entry->snapshot) :
                         TU_UAPI_OK;
            }
#else
                status = TU_UAPI_EXECUTION; /* Only FREE exists before Event. */
#endif
            if (status == TU_UAPI_NOT_READY)
                break;
```

控制项只在 WAIT 前缀或 FREE 的实际静止条件成立后退队。队列头未完成时不允许后面的普通 Job 越过。参考源码保留早于 Event 阶段的 FREE-only 分支；第一段定位头项与前缀，第二段完成实际退休。

```c
            tu_stream_note_error(stream, entry->tail, status);
#else
            if (status != TU_UAPI_OK && !stream->first_error_seq) {
                stream->first_error_seq = entry->tail;
                stream->first_error = status;
            }
#endif
            tu_stream_cancel_entry(entry);
            stream->retired_tail = entry->tail;
            stream->head = (stream->head + 1U) %
                           TU_STREAM_FIFO_CAPACITY;
            --stream->count;
#if TU_HAS_UNIT_18
            if (entry->kind == TU_STREAM_ENTRY_FREE &&
                status == TU_UAPI_OK)
                ++tu_retired_frees;
#endif
            changed = true;
            if (status != TU_UAPI_OK) {
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
                tu_stream_cancel_suffix(stream, 0U, status, false);
#else
                while (stream->count) {
                    entry = &stream->fifo[stream->head];
                    tu_stream_cancel_entry(entry);
                    stream->retired_tail = entry->tail;
                    stream->head = (stream->head + 1U) %
                                   TU_STREAM_FIFO_CAPACITY;
                    --stream->count;
                }
#endif
                break;
            }
        }
    }
    return changed;
}
```

控制项退休后释放自己的快照或令牌，再推进 Stream 软件 head。FREE 正常退休计入真实退休观察；TaskExit 的取消另计。它们都不占一个物理引擎活跃槽。

> **示意片段**：说明调度器从 Stream 队头选取与目标引擎匹配的作业。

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
                   entry->kind != TU_STREAM_ENTRY_JOB)
            continue;
        if (entry->order < order) {
            next = stream;
            order = entry->order;
        }
    }
    return next;
}
```

选择器扫描同卡 Stream 的队首并按 Copy/Compute 种类筛选。单 Stream 只运行自己的当前 head。另一个引擎空闲也不能跨过尚未退休的 WAIT。

> **示意片段**：说明引擎完成后退休对应条目并推进 Stream 完成水位。

```c
static int tu_stream_retire_engine(TuStreamCard *card, bool copy)
{
    TuStream *stream = copy ? card->copy_stream : card->active_stream;
    u64 job = copy ? card->copy_job : card->active_job;
    TuStreamEntry *entry;
    int status;
    int result;

    if (!job || !stream)
        return TU_UAPI_OK;
    if (!stream->count)
        return TU_UAPI_EXECUTION;
    entry = &stream->fifo[stream->head];
    if (entry->job != job ||
        entry->kind != (copy ? TU_STREAM_ENTRY_COPY : TU_STREAM_ENTRY_JOB))
        return TU_UAPI_EXECUTION;
    status = copy ? tu_copy_job_poll(job) : tu_module_job_poll(job);
    if (status == TU_UAPI_NOT_READY)
        return TU_UAPI_OK;
    status = copy ? tu_copy_job_reap(job, &result) :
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

完成项按原软件尾序写入结果并释放对应 Job。Copy 与 Compute 使用各自的完成票据，不能由全局前缀替代。失败还更新 Stream 的最早错误。

> **示意片段**：说明引擎启动时选择 Copy 或 Compute 作业并保持票据依赖。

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
    status = copy ? tu_copy_job_start(job) : tu_module_job_start(job);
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
```

启动只取目标引擎当前选中的头项。硬件 BUSY 时保留引用和软件序号，稍后重试。真正受理以后才占该引擎的活动槽。

```c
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
```

第一段先区分前驱 FREE-only 分支、U30 的单活动引擎和后继双引擎，再推进已完成控制项。队列已接纳但设备仍回压时维持原 FIFO 顺序；发生错误要保存原 tail 的结果。

```c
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

第二段继续尝试 Copy 与 Compute 的新队首并做下一轮推进。函数本身返回只说明进度调用执行过，不保证所有用户工作结束。未知静止必须保留 Job 与 Context 引用。

## Task 与 Context 收口

### 所有者取消

```c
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
#if TU_HAS_UNIT_31
        u64 canceled_first = keep < stream->count ?
                             stream->fifo[(stream->head + keep) %
                                          TU_STREAM_FIFO_CAPACITY].tail : 0;
#endif
        for (u32 j = keep; j < stream->count; ++j) {
            u32 index = (stream->head + j) % TU_STREAM_FIFO_CAPACITY;

#if TU_HAS_UNIT_31
            tu_stream_cancel_entry(&stream->fifo[index]);
#else
            if (tu_module_job_cancel(stream->fifo[index].job) != TU_UAPI_OK)
                return TU_UAPI_EXECUTION;
#endif
        }
#if TU_HAS_UNIT_31
        if (canceled_first) {
            if (keep) {
                stream->canceled_first = canceled_first;
                stream->canceled_tail = stream->accepted_tail;
            } else {
                if (!stream->first_error_seq) {
                    stream->first_error_seq = canceled_first;
                    stream->first_error = TU_UAPI_EXECUTION;
                }
                stream->retired_tail = stream->accepted_tail;
            }
        }
#endif
        stream->count = keep;
#endif
    }
    return TU_UAPI_OK;
}
```

TaskExit 先取消仍 PREPARED 的队列后缀，已开始项继续真实排干。按 slot 与 generation 精确过滤，不影响别的 Task。留在队首的前缀在下一轮进度中仍占原顺序。

```c
bool tu_stream_owner_quiet(TuTask *owner)
{
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active &&
            tu_streams[i].owner_slot == owner->slot &&
            tu_streams[i].owner_generation == owner->generation &&
            tu_streams[i].count)
            return false;
    for (u32 device = 0; device < tu_device_count; ++device)
        if (tu_stream_cards[device].sync_job &&
            tu_stream_cards[device].sync_owner == owner)
            return false;
    return true;
}
```

安静检查同时看 Stream FIFO、Copy 头和 Compute 头。句柄是否还能被用户查询不等于设备已经停止访问。只有全部对象静止，Task 才能释放页和 Context。

```c
int tu_stream_drop_owner(TuTask *owner)
{
    if (!tu_stream_owner_quiet(owner))
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        if (stream->active && stream->owner_slot == owner->slot &&
            stream->owner_generation == owner->generation) {
            int status = tu_stream_destroy(owner,
                                           tu_stream_handle(stream));

            if (status != TU_UAPI_OK)
                return status;
        }
    }
    return TU_UAPI_OK;
}
```

drop_owner 只释放该 Task 已安静的 Stream 及其强引用。取消和真实退休必须先于该步骤完成。它不清除其他 owner 的卡级队列。

```c
int tu_stream_scope_preflight(TuContext *context)
{
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active && tu_streams[i].context == context &&
            (tu_streams[i].count || tu_streams[i].internal_refs))
            return TU_UAPI_BUSY;
    return TU_UAPI_OK;
}
```

Primary 作用域预检拒绝仍有队列或活动头的 Context。该操作只回答能否安全清理。它不会帮调用者自动取消未完成的工作。

```c
int tu_stream_scope_drop(TuContext *context)
{
    int status = tu_stream_scope_preflight(context);

    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        if (stream->active && stream->context == context) {
            status = tu_stream_destroy(stream->owner,
                                        tu_stream_handle(stream));
            if (status != TU_UAPI_OK)
                return status;
        }
    }
    return TU_UAPI_OK;
}
```

通过预检后才清理目标 Context 的 Stream 槽。释放按对象身份进行，不能扫除 peer Context。Reset 和 TaskExit 都依赖同一引用配对边界。

## 双配置运行

`accepted_tail` 是本 Stream 已接收的末号，`retired_tail` 是已结束的末号；两者相等只说明该前缀不再等待，错误结果仍由对应条目和前缀状态传回。WAIT 依赖成功才让后缀启动，依赖失败则记入等待方并取消未启动后缀。取消与 Task 退出都要等活动头的真实设备终态和 quiet。

```sh
make -C examples/tutorial run UNIT=30 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=30 PROFILE=development DEVICES=6
```

两种配置分别核对接受尾序、退休结果、错误传播与 Context/Task 清理。运行标记以当次实际输出为准，不能从命令或软件队列长度推断通过。失败的 WAIT 要保留原错误并阻止未启动后缀。

Stream 槽在仍有头部作业或被引用的前缀时保持对象身份，Reset 与 Task 退出沿同一引用配对路径收口。[U31](32-events.md) 将某一时刻已接受的 Stream 前缀记录为 Event，使另一条 Stream 能等待固定完成点。

## 本章可重放的完整文件增量

本章把 Module Job 接入 U18 已建立的单一 Stream FIFO，保留 FREE 的前缀完成、取消与资源寿命规则；Event、Copy、Graph 仍由后章扩展，不存在第二套 Stream 核心。

- {download}`kernel/bo.c <../../examples/tutorial/chapter_sources/u30/kernel/bo.c>`（替换）。
<!-- tu-source-file unit=30 path=kernel/bo.c source=examples/tutorial/chapter_sources/u30/kernel/bo.c mode=replace -->

- {download}`kernel/bo.h <../../examples/tutorial/chapter_sources/u30/kernel/bo.h>`（替换）。
<!-- tu-source-file unit=30 path=kernel/bo.h source=examples/tutorial/chapter_sources/u30/kernel/bo.h mode=replace -->

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u30/kernel/gpu_vm.c>`（替换）。
<!-- tu-source-file unit=30 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u30/kernel/gpu_vm.c mode=replace -->

- {download}`kernel/irq.c <../../examples/tutorial/chapter_sources/u30/kernel/irq.c>`（替换）。
<!-- tu-source-file unit=30 path=kernel/irq.c source=examples/tutorial/chapter_sources/u30/kernel/irq.c mode=replace -->

- {download}`kernel/module.c <../../examples/tutorial/chapter_sources/u30/kernel/module.c>`（替换）。
<!-- tu-source-file unit=30 path=kernel/module.c source=examples/tutorial/chapter_sources/u30/kernel/module.c mode=replace -->

- {download}`kernel/module.h <../../examples/tutorial/chapter_sources/u30/kernel/module.h>`（替换）。
<!-- tu-source-file unit=30 path=kernel/module.h source=examples/tutorial/chapter_sources/u30/kernel/module.h mode=replace -->

- {download}`kernel/stream.c <../../examples/tutorial/chapter_sources/u30/kernel/stream.c>`（替换）。
<!-- tu-source-file unit=30 path=kernel/stream.c source=examples/tutorial/chapter_sources/u30/kernel/stream.c mode=replace -->

- {download}`kernel/stream.h <../../examples/tutorial/chapter_sources/u30/kernel/stream.h>`（替换）。
<!-- tu-source-file unit=30 path=kernel/stream.h source=examples/tutorial/chapter_sources/u30/kernel/stream.h mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u30/kernel/task.c>`（替换）。
<!-- tu-source-file unit=30 path=kernel/task.c source=examples/tutorial/chapter_sources/u30/kernel/task.c mode=replace -->

- {download}`kernel/task.h <../../examples/tutorial/chapter_sources/u30/kernel/task.h>`（替换）。
<!-- tu-source-file unit=30 path=kernel/task.h source=examples/tutorial/chapter_sources/u30/kernel/task.h mode=replace -->

- {download}`kernel/trap.c <../../examples/tutorial/chapter_sources/u30/kernel/trap.c>`（替换）。
<!-- tu-source-file unit=30 path=kernel/trap.c source=examples/tutorial/chapter_sources/u30/kernel/trap.c mode=replace -->

- {download}`kernel/uapi.c <../../examples/tutorial/chapter_sources/u30/kernel/uapi.c>`（替换）。
<!-- tu-source-file unit=30 path=kernel/uapi.c source=examples/tutorial/chapter_sources/u30/kernel/uapi.c mode=replace -->
