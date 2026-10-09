# U23：有界取消与 Stream 退出收口

[U22](22-events.md) 已让 WAIT 捕获 Event 的固定前缀；U23 处理取消或 Task 退出时这些引用怎样收口。尚未开始的队尾可撤回，已经开始的 Kernel 或 Copy 仍持有设备引用，必须到 quiet 终态才可归还。Stream FIFO 同时包含作业和 WAIT 控制项，取消要逐项释放捕获的前缀、对象持有和软件序号，而不能只修改 tail。

本章沿 Stream 条目在接受、执行、取消、退休四个时点追踪引用寿命。共享源码中的 Pool FREE 与双引擎分支由后续 `TU_UNIT` 启用；U23 的固定输入位于 `tests/user/u23.c` 和 `tests/units/u23.c`。以下关键函数显示当前条目怎样持有 pin、BO 和 Module，直至终态释放。

## 源码文件与输入边界

取消语义横跨 Stream 接受队列、模块/复制作业寿命和 Task 退出。下面的当前完整文件可核对未展开的对象定义及条件编译；摘录只对应列出的函数。

- `kernel/stream.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/stream.c>`
- `kernel/module.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/module.c>`
- `kernel/copy.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/copy.c>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`

取消成功不自动证明 GPU 工作已停止，`Query` 也不能代替真实完成或错误。参考文件下载用于核对当前实现，development 同名文件仍需自行实现并实跑。

## 接受队列和可取消后缀

FIFO 每项都有自己取得的引用和接受尾序。取消只选仍在队列中的后缀，正在执行的头部仍由原 Job 负责退引用。

### 流启动异步

`kernel/stream.c` 的 `tu_stream_launch_async` 先取得 Stream、Context 和 ModuleJob 保活，成功入队后才增加软件接受尾序。

> **示意片段**：说明异步 launch 接纳时固定 Module、Context 和参数引用。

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
#if TU_UNIT >= 23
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

接受前取得 Stream、Context 和模块作业的相关保活，容量不足时不能留下半个队列项。成功只增加软件接受尾序，设备执行还需后续 progress。已开始的头部与新入队工作按同一 FIFO 关系排队。

### 流等待事件

`kernel/stream.c` 的 `tu_stream_wait_event` 把固定的 Event 前缀放进本流 FIFO，跨流依赖未退休时后续 Job 不能启动。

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
#if TU_UNIT >= 23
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

WAIT 接受时固定 Event 的前缀快照，并保存它在本流中的位置。跨流依赖未就绪时不启动后续 Job；取消该 WAIT 必须配对放掉快照。对象身份或 FIFO 容量失败不能增长接受序号。

### 流取消条目

`kernel/stream.c` 的 `tu_stream_cancel_entry` 按条目种类退还 Module、Copy 或 Event 快照引用，不触碰已提交设备工作的终态。

> **示意片段**：说明取消单个 Stream 条目时撤销作业并释放持有引用。

```c
static void tu_stream_cancel_entry(TuStreamEntry *entry)
{
    if (entry->kind == TU_STREAM_ENTRY_WAIT) {
        if (entry->snapshot)
            tu_event_snapshot_put(entry->snapshot);
    }
#if TU_UNIT >= 30
    else if (entry->kind == TU_STREAM_ENTRY_FREE)
        tu_pool_free_async_cancel(&entry->free);
#endif
#if TU_UNIT >= 24
    else if (entry->kind == TU_STREAM_ENTRY_COPY) {
        if (tu_copy_job_cancel(entry->job) != TU_UAPI_OK)
            panic("tutorial queued Copy cancel failed");
    }
#endif
    else if (tu_module_job_cancel(entry->job) != TU_UAPI_OK)
        panic("tutorial queued Job cancel failed");
}
```

单项取消按其真实种类释放模块、复制或 Event 快照引用。它不触碰一个已经提交给设备执行的作业终态，也不能凭关闭队列就释放设备仍访问的 backing。后继 FREE 控制 token 路径按版本条件处理。

### 流取消后缀

`kernel/stream.c` 的 `tu_stream_cancel_suffix` 只移除指定保留位置之后的未启动条目，执行中前缀仍按原序号自然完成。

> **示意片段**：说明错误后的队列后缀按顺序转为终态并释放资源。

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
#if TU_UNIT >= 30
        bool released_free = entry->kind == TU_STREAM_ENTRY_FREE &&
                             entry->free.active;
#endif

        tu_stream_cancel_entry(entry);
        if (owner_exit) {
            if (released_wait)
                ++tu_exit_cancel_waits;
            if (released_job)
                ++tu_exit_cancel_jobs;
#if TU_UNIT >= 30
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

取消从指定保留位置之后逐项移除，还原未发布项的引用和控制状态。保持执行中前缀的对象及软件序号，使它自然完成后仍能被 Query 观察。重复取消没有第二份引用可释放，不可把同一 token 再 put 一次。

### 流中排队项取消

`kernel/stream.c` 的 `tu_stream_cancel_queued` 先核 Stream 归属，再撤销排队后缀；成功不代表活动 Kernel 或 Copy 已中断。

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
#if TU_UNIT >= 27
    if (tu_stream_cards[stream->device].copy_stream == stream)
        keep = 1U;
#endif
    tu_stream_cancel_suffix(stream, keep, TU_UAPI_CANCELLED, false);
    return TU_UAPI_OK;
}
```

公开入口校验调用者对 Stream 的归属，并调用后缀清理。返回成功表示排队后缀已撤销，不表示活动 Kernel 或 Copy 被中断。对仍关闭的 Stream 再调用也不能产生负引用或新设备命令。

## 执行中工作与控制项退休

progress 有两个职责：驱动真实 Job 终态、在依赖已满足时退休 WAIT。活动工作必须先从设备得到成功或故障，才能把其租约还给对象表。

### 流退役控制项

`kernel/stream.c` 的 `tu_stream_retire_controls` 在 FIFO 头观察 WAIT 快照；未就绪阻塞本流，失败则记入本流错误边界。

同一函数，第 1/2 段。

```c
static bool tu_stream_retire_controls(u32 device)
{
    bool changed = false;

    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        if (!stream->active || stream->device != device ||
            tu_stream_cards[device].active_stream == stream
#if TU_UNIT >= 27
            || tu_stream_cards[device].copy_stream == stream
#endif
            )
            continue;
        while (stream->count) {
            TuStreamEntry *entry = &stream->fifo[stream->head];
            int status;

            if (entry->kind != TU_STREAM_ENTRY_WAIT
#if TU_UNIT >= 30
                && entry->kind != TU_STREAM_ENTRY_FREE
#endif
                )
                break;
#if TU_UNIT >= 30
            if (entry->kind == TU_STREAM_ENTRY_FREE)
                status = tu_pool_free_async_poll(&entry->free);
            else {
#endif
            status = tu_stream_identity(stream);
            if (status == TU_UAPI_NOT_READY)
                status = TU_UAPI_STALE;
            if (status == TU_UAPI_OK)
                status = entry->snapshot ?
                         tu_event_wait_result(entry->snapshot) :
                         TU_UAPI_OK;
#if TU_UNIT >= 30
            }
#endif
            if (status == TU_UAPI_NOT_READY)
                break;
#if TU_UNIT >= 23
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
#if TU_UNIT >= 30
            if (entry->kind == TU_STREAM_ENTRY_FREE &&
                status == TU_UAPI_OK)
                ++tu_retired_frees;
#endif
            changed = true;
```

控制项在 FIFO 头部观察 Event 快照，未就绪时停止本流后续工作。依赖出错时把失败记录到本流边界，不能把 WAIT 无条件视为成功。处理时保存引用，避免另一个 Task 销毁公开 Event 后悬空。

同一函数，第 2/2 段。

```c
            if (status != TU_UAPI_OK) {
#if TU_UNIT >= 23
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

一旦依赖得到终态，移走头部并配对释放快照。若后续还有普通 Job，本次退休只是允许它开始，并不代替执行。较高阶段同函数含 FREE token，U23 只可借鉴控制队列顺序。

### 流推进

`kernel/stream.c` 的 `tu_stream_progress` 先轮询已开始的设备 Job，再按真实终态归还模块或复制引用。

同一函数，第 1/3 段。

```c
int tu_stream_progress(void)
{
#if TU_UNIT >= 22
    tu_event_progress();
#endif
#if TU_UNIT >= 27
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

进度先对已经开始的设备 Job 轮询，再决定能否释放其模块或复制引用。未到终态时保留活动槽，取消请求也不能缩短设备真实执行。每卡对象分隔，不能用别卡完成序号推动本卡 Stream。

同一函数，第 2/3 段。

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

终态把结果记入该 Stream 的错误边界，并退休 FIFO 前缀。若控制 WAIT 被依赖阻塞，后续作业仍留在软件队列，不会越过接受顺序。后继单元的新控制项和双引擎路径受条件编译门控。

同一函数，第 3/3 段。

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

本轮最多启动可获得设备接受信用的下一项，不把软件排队等同于硬件发布。发布失败时保留队列和已经取得的引用，等待下一次真实进度。函数返回只表示已处理当前可处理项，调用者仍须核目标尾序终态。

### 流查询

`kernel/stream.c` 的 `tu_stream_query` 通过 accepted/retired 边界判断本流是否仍有工作，查询本身不销毁对象。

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

Query 读取已记录的当前 Stream 状态，并以接受/退休边界判是否仍有工作。返回 NOT_READY 时并不等于设备 Ring 已满，返回终态也不自动销毁 Stream。需要驱动进度的同步路径由调用者另行调用。

### 流同步

`kernel/stream.c` 的 `tu_stream_sync` 以调用时的 accepted tail 为目标推进设备，后续入队不会延长本次等待。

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
    status = tu_task_wait_gpu_stream(owner, handle, tail);
    --stream->internal_refs;
    return status;
}
```

同步以调用时已接受尾序为目标，循环推进设备和控制队列直至成功或错误。后续另一次接受不应无限扩大这次目标。活动故障不能被空 FIFO 的表象覆盖。

## Task 退出与受信清理

用户 Task 可以在队列仍有 WAIT 或已启动 Job 时退出，内核退出路径必须先撤队尾，再等待保留下来的执行前缀安静。页表与用户页要在这些引用结束以后才释放。

### 流取消所有者

`kernel/stream.c` 的 `tu_stream_cancel_owner` 逐流撤销该 owner 的未启动后缀，活动 Job 的 Module、Pin、BO 引用留到真实退休。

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
#if TU_UNIT >= 27
        if (card->copy_stream == stream)
            keep = 1U;
#endif
#if TU_UNIT >= 23
        stream->closing = true;
        tu_stream_cancel_suffix(stream, keep, TU_UAPI_CANCELLED, true);
#else
#if TU_UNIT >= 22
        u64 canceled_first = keep < stream->count ?
                             stream->fifo[(stream->head + keep) %
                                          TU_STREAM_FIFO_CAPACITY].tail : 0;
#endif
        for (u32 j = keep; j < stream->count; ++j) {
            u32 index = (stream->head + j) % TU_STREAM_FIFO_CAPACITY;

#if TU_UNIT >= 22
            tu_stream_cancel_entry(&stream->fifo[index]);
#else
            if (tu_module_job_cancel(stream->fifo[index].job) != TU_UAPI_OK)
                return TU_UAPI_EXECUTION;
#endif
        }
#if TU_UNIT >= 22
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

按 owner 扫描 Stream，把仍排队的项从正确后缀撤销，并禁止该 owner 再接受新工作。已开始 Job 保持在活动槽里，不能用取消标志抢先归还模块、Pin 或 BO。撤回 WAIT 与作业时逐项释放其软件引用；后续单元的 FREE 取消计数不是 U23 的验收值。仍在执行的前缀等实际 poll/reap 后才能归还 Context。若无法确认设备静止，退出须保留相关对象而不能回收用户物理页。

### 流所有者静止

`kernel/stream.c` 的 `tu_stream_owner_quiet` 同时检查该 owner 的 FIFO 和活动作业，任一引用仍在就禁止释放 Task 页。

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

检查 owner 的所有 Stream 与活动作业是否已经静止，不只数 FIFO 项。仍有设备进度或对象引用时返回否，防止 Task 页被早归还。它是清理门禁，不替代 Job 的成功数值或错误验证。

### 流移除所有者

`kernel/stream.c` 的 `tu_stream_drop_owner` 在取消和静止确认后撤销句柄、归还 Context，仍有作业时保留对象并报 BUSY。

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

完成取消与安静验证后撤销 owner 的 Stream 句柄和 Context 引用。若仍有未退作业，返回 BUSY 而保留对象，不能擦掉故障现场。重复退出也不能从已经无效的槽位再次退引用。

### 任务释放

`kernel/task.c` 的 `tu_task_release` 先收口异步 Stream 及其依赖，才处理 Context、BO 和映射等后续资源。

同一函数，第 1/2 段。

> **示意片段**：说明 Task 退出先取消排队工作，再等待引用归零并回收资源。

```c
void tu_task_release(TuTask *task)
{
    if (!task)
        return;
#if TU_UNIT >= 21
    /* No owner may release CPU pages while either Task still owns a Job. */
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot)
        if (!tu_stream_owner_quiet(&tu_tasks[slot]))
            panic("tutorial peer Stream cleanup not quiet");
#endif
#if TU_UNIT >= 20
    if (tu_bo_owner_preflight(task) != TU_UAPI_OK)
        panic("tutorial private DMA remains unquiet");
#endif
#if TU_UNIT >= 18
    /* Borrowed handles do not replace the real per-object owner teardown. */
    while (task->current_depth)
        task->current_contexts[--task->current_depth] = 0;
#endif
#if TU_UNIT >= 17
    if (tu_gpu_vm_async_cancel_owner(task) != TU_UAPI_OK)
        panic("tutorial async bind cleanup not quiet");
#if TU_UNIT >= 22
    if (tu_event_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Event cleanup not quiet");
#endif
#if TU_UNIT >= 21
    if (tu_stream_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Stream cleanup not quiet");
#endif
#if TU_UNIT >= 24
    if (tu_pin_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial host pin cleanup not quiet");
#endif
#if TU_UNIT >= 20
    if (tu_module_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Module cleanup not quiet");
#endif
    if (tu_fence_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial fence cleanup not quiet");
#endif
#if TU_UNIT >= 29
    if (tu_pool_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Pool cleanup not quiet");
#endif
#if TU_UNIT >= 14
    if (tu_gpu_vm_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial GPUVM owner cleanup not quiet");
#endif
#if TU_UNIT >= 13
    if (tu_gpuva_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial GPUVA owner cleanup still referenced");
#endif
#if TU_UNIT >= 12
    if (tu_bo_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial BO owner cleanup not quiet");
#endif
#if TU_UNIT >= 11
    tu_context_drop_owner(task);
#endif
```

Task 退出先收口异步 Stream 和依赖它的对象，再处理 Context、BO、映射等资源。错误或仍活动的引用不允许跳过前面的生命周期检查。较高单元条件分支继续增加资源类别，不应倒称 U23 已具备 Pool。

同一函数，第 2/2 段。

```c
#if TU_UNIT >= 19
    tu_primary_drop_owner(task);
#endif
#if TU_UNIT >= 24
    for (u32 i = 0; i < TU_TASK_PAGE_LIMIT; ++i)
        if (task->pin_refs[i])
            panic("tutorial Task page remains pinned");
#endif
    while (task->page_count)
        dma_free_pages(&task->pages[--task->page_count]);
    task->user_table.root_ppn.value = 0;
    task->trap = NULL;
    task->state = TU_TASK_UNUSED;
}
```

完成对象清理后才验证页 Pin 引用并归还用户页表、ELF、栈等物理页。即便 CPU 不再运行，已经接受的 DMA 也可能仍访问这些页。无法确认静止时必须保留 owner 资源。

## 公开请求与退出后的身份

用户只通过请求结构选择自己的 Stream；系统调用不是直接修改内核 FIFO 指针。销毁和取消之后的旧代句柄应可检测地失效。

### 流句柄请求

`kernel/uapi.c` 的 `tu_stream_handle_request` 按 Query、Sync、Destroy 或 Cancel 检查用户页权限，并始终传入受信 Task 作为 owner。

```c
static TuS64 tu_stream_handle_request(TuTask *task, u64 address,
                                       u64 operation)
{
    TuStreamHandle request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    if (operation == TU_UAPI_STREAM_DESTROY)
        return tu_stream_destroy(task, request.stream);
    if (operation == TU_UAPI_STREAM_QUERY)
        return tu_stream_query(task, request.stream);
#if TU_UNIT >= 23
    if (operation == TU_UAPI_STREAM_CANCEL_QUEUED)
        return tu_stream_cancel_queued(task, request.stream);
#endif
    return tu_stream_sync(task, request.stream);
}
```

分发入口先核请求头和用户地址的可读/可写要求，再根据操作选择 Query、Sync、Destroy 或 Cancel。它把受信 Task 作为 owner 传入，不能接受用户伪造的内核 Stream 指针。失败不应给出新 Stream 句柄。

### 流销毁

`kernel/stream.c` 的 `tu_stream_destroy` 要求 FIFO、活动 Job 和引用全部静止，成功后旧代句柄不能命中新槽。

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

销毁前确认 FIFO、活动作业及引用已静止，不能用公开句柄失效来取消设备写入。成功后槽位代际变化，使旧句柄不能误中后来创建的 Stream。仍有待完成工作时保留对象并返回失败。

### 用户程序运行入口

`kernel/task.c` 的 `tu_run_user_unit` 为两份真实用户程序建立独立 owner、页表和栈，让退出测试进入各自的取消路径。

同一函数，第 1/4 段。

```c
int tu_run_user_unit(u32 unit)
{
    const u8 *start, *end;
    u32 exited = 0;
    u32 turns = 0;
    int result = 0;
    u64 saved_sie = r_sstatus() & SSTATUS_SIE;

    if (unit == 10U) {
        start = tu_user_u10_start;
        end = tu_user_u10_end;
    }
#if TU_UNIT >= 11
    else if (unit == 11U) {
        start = tu_user_u11_start;
        end = tu_user_u11_end;
    }
#endif
#if TU_UNIT >= 12
    else if (unit == 12U) {
        start = tu_user_u12_start;
        end = tu_user_u12_end;
    }
#endif
#if TU_UNIT >= 13
    else if (unit == 13U) {
        start = tu_user_u13_start;
        end = tu_user_u13_end;
    }
#endif
#if TU_UNIT >= 14
    else if (unit == 14U) {
        start = tu_user_u14_start;
        end = tu_user_u14_end;
    }
#endif
#if TU_UNIT >= 16
    else if (unit == 16U) {
        start = tu_user_u16_start;
        end = tu_user_u16_end;
    }
#endif
#if TU_UNIT >= 17
    else if (unit == 17U) {
        start = tu_user_u17_start;
        end = tu_user_u17_end;
    }
#endif
#if TU_UNIT >= 18
    else if (unit == 18U) {
        start = tu_user_u18_start;
        end = tu_user_u18_end;
    }
#endif
#if TU_UNIT >= 19
    else if (unit == 19U) {
        start = tu_user_u19_start;
        end = tu_user_u19_end;
    }
#endif
```

调度准备为两真实用户程序建立各自 owner、页表和栈，不能把两个身份合并。U23 退出案例必须让内核看到真实 Task 返回，才会进入 owner 级取消路径。后继阶段的用户 ELF 选择受条件编译保护。

同一函数，第 2/4 段。

> **示意片段**：说明用户单元的 Task 创建、运行与退出由同一入口收口。

```c
#if TU_UNIT >= 20
    else if (unit == 20U) {
        start = tu_user_u20_start;
        end = tu_user_u20_end;
    }
#endif
#if TU_UNIT >= 21
    else if (unit == 21U) {
        start = tu_user_u21_start;
        end = tu_user_u21_end;
    }
#endif
#if TU_UNIT >= 22
    else if (unit == 22U) {
        start = tu_user_u22_start;
        end = tu_user_u22_end;
    }
#endif
#if TU_UNIT >= 23
    else if (unit == 23U) {
        start = tu_user_u23_start;
        end = tu_user_u23_end;
    }
#endif
#if TU_UNIT >= 24
    else if (unit == 24U) {
        start = tu_user_u24_start;
        end = tu_user_u24_end;
    }
#endif
#if TU_UNIT >= 25
    else if (unit == 25U) {
        start = tu_user_u25_start;
        end = tu_user_u25_end;
    }
#endif
#if TU_UNIT >= 26
    else if (unit == 26U) {
        start = tu_user_u26_start;
        end = tu_user_u26_end;
    }
#endif
#if TU_UNIT >= 29
    else if (unit == 27U) {
        start = tu_user_u27_start;
        end = tu_user_u27_end;
    }
#endif
#if TU_UNIT >= 30
    else if (unit == 28U) {
        start = tu_user_u28_start;
        end = tu_user_u28_end;
    }
#endif
#if TU_UNIT >= 27
    else if (unit == 29U) {
        start = tu_user_u29_start;
        end = tu_user_u29_end;
    }
#endif
```

调度期间一个 Task 的 WAIT_GPU 可让出 CPU，另一个 Task 仍可使自身 Stream 前进。Task A 退出不应撤销 Task B 已接受的工作。等待对象结果要靠受信前缀，而非假定 IRQ 一到所有流都完成。

同一函数，第 3/4 段。

```c
    else {
        return -1;
    }
    if (end <= start)
        return -1;
    tu_yield_count = 0;
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
        if (tu_task_prepare(&tu_tasks[slot], slot, start,
                            (size_t)(end - start)) != 0) {
#if TU_UNIT >= 26
            tu_puts("TU USER PREPARE FAIL unit=");
            tu_print_dec(unit);
            tu_puts(" slot=");
            tu_print_dec(slot);
            tu_puts(" pages=");
            tu_print_dec(tu_tasks[slot].page_count);
            tu_puts("\n");
#endif
            result = -1;
            goto cleanup;
        }
    }
#if TU_UNIT >= 21
    if (unit >= 21U) {
        result = tu_run_user_unit21(unit, &exited);
    } else
#endif
    while (exited < TU_TASK_CAPACITY && turns++ < 64U) {
        for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
            TuTask *task = &tu_tasks[slot];

            if (task->state != TU_TASK_READY)
                continue;
            task->state = TU_TASK_RUNNING;
            tu_running = task;
            __switch((TaskContext *)&tu_scheduler_context,
                     (TaskContext *)&task->switch_context);
            tu_running = NULL;
#if TU_UNIT >= 17
            if (task->state == TU_TASK_EXITED &&
                tu_gpu_vm_async_cancel_owner(task) != TU_UAPI_OK)
                result = -1;
            if (tu_fence_progress() != TU_UAPI_OK)
                result = -1;
#endif
            if (task->state == TU_TASK_EXITED) {
                if (task->exit_status) {
                    tu_puts("TU USER EXIT FAIL unit=");
                    tu_print_dec(unit);
                    tu_puts(" slot=");
                    tu_print_dec(slot);
                    tu_puts(" exit_status=");
                    tu_print_dec(task->exit_status);
                    tu_puts("\n");
                    result = -1;
                }
                ++exited;
            }
        }
    }
```

超时和调度失败保留其错误结果，不可转成成功退出码。两个 Task 的退出状态、yield 和设备数值都须分别受检。退出后的 owner 清理应先与设备静止建立因果关系。

同一函数，第 4/4 段。

```c
    {
        int scheduler_result = result;
        bool final_gate_failed = (exited != TU_TASK_CAPACITY ||
                                  tu_yield_count < TU_TASK_CAPACITY);

        if (final_gate_failed)
            result = -1;
#if TU_UNIT >= 26
        if (final_gate_failed || scheduler_result != 0) {
            tu_puts("TU USER UNIT DIAG unit=");
            tu_print_dec(unit);
            tu_puts(" exited=");
            tu_print_dec(exited);
            tu_puts(" yields=");
            tu_print_dec(tu_yield_count);
            tu_puts(" scheduler=");
            tu_print_hex((u64)(u32)scheduler_result);
            for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
                tu_puts(" slot=");
                tu_print_dec(slot);
                tu_puts(" state=");
                tu_print_dec(tu_tasks[slot].state);
                tu_puts(" exit=");
                tu_print_hex((u64)(u32)tu_tasks[slot].exit_status);
            }
            tu_puts("\n");
        }
#endif
    }
cleanup:
    /* No Task is running: only now may its user PT, trap and stack data go. */
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot)
        tu_task_release(&tu_tasks[slot]);
    w_sstatus(r_sstatus() & ~SSTATUS_SIE);
    w_stvec((u64)tu_irq_entry);
    if (saved_sie)
        w_sstatus(r_sstatus() | SSTATUS_SIE);
    return result;
}
```

最后恢复陷入入口和内核调度状态，不把旧 Task 的用户页给新 owner。若设备还在访问，页释放必须失败或延后。失败路径诊断只说明发生了什么，不能代替原断言。

## 验证边界与复现

`tests/units/u23.c` 在正常设备进展下分别见证排队后缀取消、已开始作业到达终态、重复取消保持引用数，以及 owner 退出后容量复用。`tests/user/u23.c` 通过两个真实 Task 的系统调用验证跨任务隔离。受信测试补充检查内部取消和资源回收，两类入口覆盖不同边界。

四条命令分别运行 reference 与自行实现的 development，单卡和六卡日志不能互相借用。当前聚焦页不包含整文件替换块；历史整文件重放只能解释旧快照，不能从此页自动生成新的 development 源码。

```sh
make -C examples/tutorial run UNIT=23 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=23 PROFILE=reference DEVICES=6
make -C examples/tutorial run UNIT=23 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=23 PROFILE=development DEVICES=6
```

取消边界是未开始队尾可撤回、已开始头部须等待真实完成，Task 退出沿同一设备 quiet 与引用释放顺序推进。Event 前缀、Module、BO 和 Stream 的持有者分别在对应终态归还，不因队列长度变零就提前释放。[U24](24-host-pinning.md) 把用户页固定成异步 Host Copy 的来源或目的，使这个寿命规则进一步覆盖 DMA 正在访问的 Task 页。
