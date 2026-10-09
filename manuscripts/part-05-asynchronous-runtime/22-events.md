# U22：Event 捕获 Stream 前缀与跨流等待

[U21](21-streams.md) 已区分 Stream 接受前缀与真实退休，U22 将 Record 当时的前缀固定为 Event 的可引用快照。另一条 Stream 可以等待该前缀再接续自己的作业；随后重录 Event 不改写已经捕获的等待目标。Query、Sync 与清理都按 owner、Context 和代际解析 Event/Stream，引用持续到等待控制项退休。

下列代码选取当前参考文件里的完整关键函数，保留真实 `TU_UNIT` 条件分支。固定请求结构由 `support/tu_uapi.h` 提供，用户与受信检查分别在 `tests/user/u22.c`、`tests/units/u22.c`；本页片段不能拼成同名完整源文件。

## 源码文件与输入边界

Event 对象负责句柄与快照寿命，Stream 对象负责已接受序号及等待队列，Task 调度只决定 CPU 何时再观察依赖。完整参考文件可直接下载核对未展开的调用者。

- `kernel/event.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/event.c>`
- `kernel/stream.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/stream.c>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`
- `kernel/primary.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/primary.c>`

这些链接给出当前 `reference` 完整文件，供逐个追踪 Event 创建、记录、查询和等待。U22 构建启用本级及前驱条件分支。Pool 与双引擎路径在更高单元接入，按对应单元的门禁另行验收。

## Event记录与引用

Event 属于创建它的 Task 和 Context，Record 只捕获某 Stream 当时的接受前缀。公开句柄可以销毁，而已被 WAIT 持有的快照仍要活到依赖退休。

### 事件创建

`kernel/event.c` 的 `tu_event_create` 验证 Context 归属并分配带代际的 Event 槽，创建本身不向设备提交工作。

```c
int tu_event_create(TuTask *owner, u64 context_handle, u64 *handle)
{
    TuEvent *event = NULL;
    TuContext *context;
    u32 generation;
    int status;

    if (!owner || !handle)
        return TU_UAPI_INVALID;
    *handle = 0;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_EVENT_CAPACITY; ++i)
        if (!tu_events[i].active && tu_events[i].generation != ~0U) {
            event = &tu_events[i];
            break;
        }
    if (!event) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    generation = event->generation + 1U;
    *event = (TuEvent){0};
    event->generation = generation;
    event->owner = owner;
    event->context = context;
    event->context_handle = context_handle;
    event->resource_epoch = tu_context_resource_epoch(context);
    event->owner_slot = owner->slot;
    event->owner_generation = owner->generation;
    event->device = tu_context_device(context);
    event->active = true;
    *handle = tu_event_handle(event);
    return TU_UAPI_OK;
}
```

创建先验证 Context 归属并取得对象槽，生成带代际的 Event 句柄。它不向设备提交命令，也不把未完成的 Stream 变为完成。槽位耗尽须返回容量错误，不能覆盖仍被快照引用的 Event。

### 事件记录

`kernel/event.c` 的 `tu_event_record` 核对 Event 与 Stream 的 Task/Context 身份，再固定本次已接受的尾序快照。

> **示意片段**：示意 Event record 将目标序号绑定到当前 Task 和 Stream。

```c
int tu_event_record(TuTask *owner, u64 handle, u64 stream)
{
    TuEvent *event = tu_event_owned(owner, handle);
    TuEventSnapshot *snapshot = NULL;
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_EVENT_SNAPSHOT_CAPACITY; ++i)
        if (!tu_snapshots[i].active) {
            snapshot = &tu_snapshots[i];
            break;
        }
    if (!snapshot)
        return TU_UAPI_NO_MEMORY;
    *snapshot = (TuEventSnapshot){0};
    status = tu_stream_prefix_capture(owner, stream, event->context,
                                       &snapshot->prefix);
    if (status != TU_UAPI_OK)
        return status;
    snapshot->refs = 1;
    snapshot->active = true;
    /* Empty or already retired prefixes do not pin the source Stream. */
    (void)tu_event_wait_result(snapshot);
    TuEventSnapshot *old = event->latest;

    event->latest = snapshot;
    if (old)
        tu_event_snapshot_put(old);
    return TU_UAPI_OK;
}
```

Record 先核 Event 与 Stream 属于同一 Task、同一 Context，再取得已接受前缀快照。快照包含该次记录的 Stream 身份及尾序，后来的提交不能回填到旧记录。若捕获失败，原 Event 状态保持可辨，不能留下半引用。

### 事件快照归还

`kernel/event.c` 的 `tu_event_snapshot_put` 配对释放 WAIT 或查询持有的旧前缀引用，让原 Stream 在其他消费者退出后得以清理。

```c
void tu_event_snapshot_put(TuEventSnapshot *snapshot)
{
    if (!snapshot || !snapshot->active || !snapshot->refs)
        panic("tutorial Event snapshot reference underflow");
    if (--snapshot->refs)
        return;
    tu_stream_prefix_put(&snapshot->prefix);
    snapshot->active = false;
}
```

快照引用在 WAIT 或查询不再需要时配对释放，使原 Stream 有机会退出。释放的是记录时抓取的依赖，不是提交新的设备工作。若仍有另一个消费者，不能只因当前调用完成就回收整条 Stream。

### 事件销毁

`kernel/event.c` 的 `tu_event_destroy` 使公开句柄失效，但已接受 WAIT 持有的独立快照仍可等待原前缀。

```c
int tu_event_destroy(TuTask *owner, u64 handle)
{
    TuEvent *event = tu_event_owned(owner, handle);

    if (!event)
        return TU_UAPI_STALE;
    if (event->latest) {
        tu_event_snapshot_put(event->latest);
        event->latest = NULL;
    }
    tu_context_put(event->context);
    event->context = NULL;
    event->active = false;
    return TU_UAPI_OK;
}
```

销毁使公开 Event 句柄失效，并按剩余快照引用决定对象何时可回收。已接受的 WAIT 保存独立快照，不靠日后重新查公开句柄。foreign 或旧代句柄不能借同槽复用销毁新对象。

## Stream 前缀与等待结果

前缀查询使用软件接受序号和记录的失败边界，不能把物理 Ring 空闲当作此前所有作业成功。WAIT 是 Stream FIFO 中的控制项，不占用一条新的计算描述符。

### 流前缀捕获

`kernel/stream.c` 的 `tu_stream_prefix_capture` 保存捕获瞬间的 accepted tail 与强引用，后续新提交不会扩大这份依赖。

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

捕获时先解析 Stream owner 与代际，再保存指定已接受尾序和强引用。未曾接受的尾序不能被造成本次依赖；失败须归还已经取得的 Context 引用。这个前缀固定在捕获瞬间，不跟着后续 Stream 提交增长。

### 流前缀轮询

`kernel/stream.c` 的 `tu_stream_prefix_poll` 只检查快照尾序是否已退休，并把该前缀的首个错误返回给 Event 或 WAIT。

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

轮询只对捕获的尾序检查已退休结果；未到达时报告尚未就绪。前缀内的首个错误会阻止伪成功，Reset 换代也不能把旧依赖解释为新代作业。终态让 Event/WAIT 有依据退引用。

### 流等待事件

`kernel/stream.c` 的 `tu_stream_wait_event` 取得 Event 快照引用后按 FIFO 插入 WAIT，身份或容量失败不会推进本流尾序。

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

接受 WAIT 前校验 owner、Context 及 FIFO 容量，并为依赖保留快照引用。WAIT 的位置在本 Stream 已接受作业之后，新工作只能排在它后面。容量或身份失败不应推进本 Stream 尾序。

### 流同步

`kernel/stream.c` 的 `tu_stream_sync` 只等待本流已接受的目标尾序，进度和错误均来自真实设备与 FIFO 控制项。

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

同步等待本 Stream 已接受的目标尾序，而不是等待另一卡或所有 Stream。轮询进度来自真实设备与 FIFO 控制项，错误最终按自身作业前缀返回。它不替用户释放 Event 或销毁 Stream。

## Event请求与CPU等待

UAPI 先复制并核对用户请求，才进入受信对象函数；设备和调度器都不能直接信任用户指针。CPU 等待可交出运行机会，但不能把 yield 当作 Event 完成。

### 事件创建请求

`kernel/uapi.c` 的 `tu_event_create_request` 验请求头和输出页权限，再把受信入口创建的 Event 句柄按 wire 格式写回。

```c
static TuS64 tu_event_create_request(TuTask *task, u64 address)
{
    TuEventCreate request;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.reserved || request.event)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_event_create(task, request.context, &handle);
    if (status != TU_UAPI_OK)
        return status;
    request.event = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        if (tu_event_destroy(task, handle) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}
```

创建请求校验头部、输入长度及输出页权限，再调用受信 Event 创建。创建出的句柄按 wire 格式写回，错误路径不能捏造有效句柄。用户页的内容不作为内核 Event 表直接存储。

### 事件流请求

`kernel/uapi.c` 的 `tu_event_stream_request` 先复制完整可读请求，再让 Event/Stream 入口核对 Record 或 Wait 的对象身份。

> **示意片段**：说明 Event UAPI 将请求分派到 record、wait 和查询并验证状态。

```c
static TuS64 tu_event_stream_request(TuTask *task, u64 address,
                                      u64 operation)
{
    TuEventStreamOp request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    if (operation == TU_UAPI_EVENT_RECORD)
        return tu_event_record(task, request.event, request.stream);
    return tu_event_stream_wait(task, request.event, request.stream);
}
```

带 Stream 的 Record 或 Wait 请求先获得完整可读结构，再交由 Event/Stream 入口核身份。只读输入页足以提交请求，后续对象引用由内核持有。非法用户指针在对象状态改变前被拒绝。

### 事件查询

`kernel/event.c` 的 `tu_event_query` 读取记录时固定的快照，返回未就绪或原有终态，不让后续提交改写查询目标。

```c
int tu_event_query(TuTask *owner, u64 handle)
{
    TuEvent *event = tu_event_owned(owner, handle);
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    return event->latest ? tu_event_wait_result(event->latest) : TU_UAPI_OK;
}
```

Query 使用当前 Event 快照得到 NOT_READY、成功或既有失败，不会推动接受序号。记录后新提交不应改变旧快照的查询目标。旧代 Event 身份无效时必须报告 stale，而不是命中复用槽。

### 事件同步

`kernel/event.c` 的 `tu_event_sync` 在合法推进设备进度的同时等待同一 Event 前缀，终态错误按依赖原样返回。

```c
int tu_event_sync(TuTask *owner, u64 handle)
{
    TuEvent *event = tu_event_owned(owner, handle);
    TuEventSnapshot *snapshot;
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    snapshot = event->latest;
    if (!snapshot)
        return TU_UAPI_OK;
    tu_event_snapshot_get(snapshot);
    status = tu_task_wait_gpu_event(owner, snapshot);
    tu_event_snapshot_put(snapshot);
    return status;
}
```

同步循环只等待同一 Event 已记录的前缀，并在等待期间推进合法设备进度。终态错误必须原样反映依赖失败，不能以 CPU 循环次数作为成功条件。返回后公开 Event 仍由调用方决定何时销毁。

### 任务等待GPU事件

`kernel/task.c` 的 `tu_task_wait_gpu_event` 保存受信 Event 快照，依赖未就绪时让出 CPU，结束或退出时退还引用。

```c
int tu_task_wait_gpu_event(TuTask *task, TuEventSnapshot *snapshot)
{
    if (!snapshot)
        return TU_UAPI_INVALID;
    return tu_task_wait_gpu(task, TU_WAIT_EVENT, 0, 0, snapshot);
}
```

Task 等待保存的是受信 Event 快照，而非可随时被用户重写的指针。调度器在依赖未就绪时切换到其他可运行 Task，再对原快照观察终态。取消或退出须归还这份快照引用。

## 取消复位与退出

只要 Event 快照仍指向旧 Stream 前缀，清理就有明确依赖次序。Reset 不得把已接受但尚未退休的 WAIT 悄悄改写成新 Context 的成功。

### 流退役控制项

`kernel/stream.c` 的 `tu_stream_retire_controls` 只在 WAIT 前缀有真实终态后推进本流头序，防止后续作业越过依赖。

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

控制项只在对应前缀真实完成或失败后退休；WAIT 的依赖尚未就绪时，后续本流作业不能越过。处理时保存当前 Stream 与前缀引用，避免 Event 公开号先被销毁造成悬空读取。检查失败边界后才能选择是否推进本流头序。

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

依赖终态确定后移除 FIFO 头，并配对释放快照引用。失败沿本 Stream 的错误边界传播，后续提交不能让旧失败重新变成成功。此处的 FREE 控制项在 [U30](../part-07-memory-coherence/30-stream-ordered-free.md) 接入异步释放语义；U22 当前只验收 Event 依赖。

### 事件作用域预检

`kernel/event.c` 的 `tu_event_scope_preflight` 同时数公开 Event 与仍存活的快照引用，未安全退休的依赖会阻止清理。

```c
int tu_event_scope_preflight(TuContext *context)
{
    for (u32 i = 0; i < TU_EVENT_CAPACITY; ++i) {
        TuEvent *event = &tu_events[i];

        if (event->active && event->context == context &&
            event->latest &&
            tu_event_wait_result(event->latest) == TU_UAPI_NOT_READY)
            return TU_UAPI_BUSY;
    }
    return TU_UAPI_OK;
}
```

Context 范围清理先检查仍活动的 Event 与快照引用，不能仅数公开句柄。任何依赖尚未安全退休时返回忙碌，避免页表或 Stream 先被释放。它只预检，不自行 Reset 设备。

### 主上下文作用域复位

`kernel/primary.c` 的 `tu_primary_scope_reset` 对目标 Context 的 Stream 与 Event 做静止预检，任一依赖仍忙时停止 Reset 清理。

同一函数，第 1/2 段。

> **示意片段**：说明 primary Context 作用域重置时释放旧引用并使旧句柄失效。

```c
static int tu_primary_scope_reset(TuTask *owner, u32 device,
                                   TuPrimaryRecord *record)
{
    TuContext *context;
    int status = tu_context_validate_identity(owner, record->handle,
                                               &context);

    if (status != TU_UAPI_OK)
        return status;
    if (tu_context_primary_poisoned(context))
        return TU_UAPI_EXECUTION;
    if (tu_context_resource_epoch(context) == ~(u64)0)
        return TU_UAPI_NO_MEMORY;
    status = TU_UAPI_OK;
#if TU_UNIT >= 22
    status = tu_event_scope_preflight(context);
#endif
#if TU_UNIT >= 21
    if (status == TU_UAPI_OK)
        status = tu_stream_scope_preflight(context);
#endif
#if TU_UNIT >= 20
    if (status == TU_UAPI_OK)
        status = tu_module_scope_preflight(context);
#endif
#if TU_UNIT >= 29
    if (status == TU_UAPI_OK)
        status = tu_pool_scope_preflight(context);
#endif
    if (status == TU_UAPI_OK)
        status = tu_fence_scope_preflight(context);
    if (status == TU_UAPI_OK)
        status = tu_gpu_vm_scope_preflight(context);
    if (status == TU_UAPI_OK)
        status = tu_bo_scope_preflight(context);
#if TU_UNIT >= 21
    if (status == TU_UAPI_OK && tu_stream_device_busy(device))
        status = TU_UAPI_BUSY;
#endif
    if (status == TU_UAPI_OK)
        status = tu_primary_card_quiet(context);
    if (status != TU_UAPI_OK)
        return status;
    /* No physical Reset, owner-wide sweep, progress, or recovery path. */
#if TU_UNIT >= 21
#if TU_UNIT >= 22
    status = tu_event_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
    status = tu_stream_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
#if TU_UNIT >= 20
    status = tu_module_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
    status = tu_fence_scope_drop(context);
```

Primary Reset 从 Context 所属资源做静止预检，Stream 与 Event 依赖需要按顺序退还。若某项不能证明安静，调用方收到失败而非强行丢弃引用。后继版本增加 Pool 等类别，本章只启用已到阶段的分支。

同一函数，第 2/2 段。

```c
#if TU_UNIT >= 29
    if (status == TU_UAPI_OK)
        status = tu_pool_scope_drop(context);
#endif
    if (status == TU_UAPI_OK)
        status = tu_gpu_vm_scope_drop(context);
    if (status == TU_UAPI_OK)
        status = tu_gpuva_scope_drop(context);
    if (status == TU_UAPI_OK)
        status = tu_bo_scope_drop(context);
    if (status != TU_UAPI_OK) {
        tu_context_primary_poison(context);
        return TU_UAPI_EXECUTION;
    }
    return tu_context_primary_deactivate(context);
}
```

预检通过后才逐类清理 Context 的 VM、BO 与同步对象，然后更新可观察的 primary 状态。重置目标卡不能修改其他 Task 的 Context 或别卡代际。失败时不能宣称目标范围已全部归还。

### 任务释放

`kernel/task.c` 的 `tu_task_release` 先收口 Task 已接受的 Stream/Event 工作，再归还 owner 页与相关资源引用。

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

Task 退出先处理它已经接受的 Stream 与 Event 工作，依赖未完时不能提前归还 owner 页。清理顺序由对象引用决定，而不是简单按创建顺序逆序释放。较高阶段的 Pool 分支依条件编译启用。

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

对象退尽后再检查 pin 引用并回收用户页表、ELF 与栈。仍被设备或 Event 快照访问的页必须保留，不能因用户 Task 已不再运行就重新分配。失败路径应保持可检测的未完成状态。

## 验证边界与复现

固定检查应分别见证 Record 捕获旧前缀、后续同流提交不倒灌、跨流 WAIT 阻止后续作业、销毁公开号后快照仍可正确终结，以及两真实 Task 的独立 Context。单卡与六卡必须分别检查设备身份和数值，不能把一条等待循环当作 Event 完成证据。

下列 reference 与 development 命令分别构建并运行；后者要求自行实现同名文件。聚焦页没有整文件重放标记，历史 `replay_docs.py` 不会由这里自动生成当前 development 树。日志属于其实际源码快照，不可把此前冻结版本的 PASS 移到此页。

```sh
make -C examples/tutorial run UNIT=22 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=22 PROFILE=reference DEVICES=6
make -C examples/tutorial run UNIT=22 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=22 PROFILE=development DEVICES=6
```

Event 是固定 Stream 前缀的可共享观察点，WAIT 是带引用的队列依赖，二者都须等对应前缀真正退休才报告完成。重录 Event 不改变已经排队的 WAIT，销毁或 Task 退出也不能提前丢掉仍被引用的 Stream。[U23](23-resource-lifetimes.md) 在这个引用模型上区分未开始队尾的可取消项与已经在设备上运行的头部。
