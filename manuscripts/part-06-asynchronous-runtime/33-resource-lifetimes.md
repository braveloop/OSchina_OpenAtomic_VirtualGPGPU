# 第33章：异步资源回收与取消实现

配套程序：U32；运行时使用 `UNIT=32`。

[U31](32-events.md) 已让 WAIT 捕获 Event 的固定前缀；U32 处理取消或 Task 退出时这些引用怎样收口。尚未开始的队尾可撤回，已经开始的 Kernel 或 Copy 仍持有设备引用，必须到 quiet 终态才可归还。Stream FIFO 同时包含作业和 WAIT 控制项，取消要逐项释放捕获的前缀、对象持有和软件序号，而不能只修改 tail。

本章沿 Stream 条目的接受、执行、取消、退休追踪引用；固定输入位于 `tests/user/u32.c` 和 `tests/units/u32.c`。Pool FREE 已由前驱 U18 接入；双引擎分支由后续 `TU_HAS_UNIT_36` 启用。下文标为“示意片段”的旧 `TU_UNIT` 条件仅说明历史结构，现行源码以 `TU_HAS_UNIT_xx` 为准。

## 源码文件与输入边界

取消语义横跨 Stream 队列、模块/复制作业和 Task 退出；完整文件可核对未展开的对象定义与条件编译。

- `kernel/stream.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/stream.c>`
- `kernel/module.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/module.c>`
- `kernel/copy.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/copy.c>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`

取消成功不证明 GPU 工作已停止，`Query` 也不能代替真实终态。

## 接受队列和可取消后缀

FIFO 每项都有自己取得的引用和接受尾序。取消只选仍在队列中的后缀，正在执行的头部仍由原 Job 负责退引用。

[U30](31-streams.md) 已给出异步启动及 [U31](32-events.md) 的 WAIT 接纳；本章从已接受队列中的单项取消开始。accepted_tail 记录受理顺序，取消只撤回尚未启动的队尾，并不把设备正在执行的头项当成可释放资源。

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
#if TU_UNIT >= 32
    else if (entry->kind == TU_STREAM_ENTRY_FREE)
        tu_pool_free_async_cancel(&entry->free);
#endif
#if TU_UNIT >= 26
    else if (entry->kind == TU_STREAM_ENTRY_COPY) {
        if (tu_copy_job_cancel(entry->job) != TU_UAPI_OK)
            panic("tutorial queued Copy cancel failed");
    }
#endif
    else if (tu_module_job_cancel(entry->job) != TU_UAPI_OK)
        panic("tutorial queued Job cancel failed");
}
```

单项取消按其真实种类释放模块、复制、Event 快照或前驱 Pool FREE 引用。它不触碰已经提交给设备执行的作业终态，也不能凭关闭队列就释放设备仍访问的 backing。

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
#if TU_HAS_UNIT_36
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

控制 WAIT 与设备 Job 的原有退休状态机见 [U30](31-streams.md)。本章的取消路径只在依赖成功时让 WAIT 后续作业启动；依赖失败须记入等待方 Stream 的错误边界并取消后缀。已开始的 Kernel/Copy 继续等待真实设备终态和 quiet，才可退还租约。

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

按 owner 扫描 Stream，把仍排队的项从正确后缀撤销，并禁止该 owner 再接受新工作。已开始 Job 保持在活动槽里，不能用取消标志抢先归还模块、Pin 或 BO。撤回 WAIT 与作业时逐项释放其软件引用；后续单元的 FREE 取消计数不是 U32 的验收值。仍在执行的前缀等实际 poll/reap 后才能归还 Context。若无法确认设备静止，退出须保留相关对象而不能回收用户物理页。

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

Task 退出的通用页释放顺序沿用 [U25](../part-05-vm-context-management/26-vm-bind-transactions.md)。本章先对 owner 的 Stream 撤销未启动后缀，再等待活动头 quiet，最后才能清 Event、Module、BO 与用户页；任一阶段 BUSY 都须保留真实引用。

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
#if TU_HAS_UNIT_32
    if (operation == TU_UAPI_STREAM_CANCEL_QUEUED)
        return tu_stream_cancel_queued(task, request.stream);
#endif
    return tu_stream_sync(task, request.stream);
}
```

分发入口先核请求头和用户地址的可读/可写要求，再根据操作选择 Query、Sync、Destroy 或 Cancel。它把受信 Task 作为 owner 传入，不能接受用户伪造的内核 Stream 指针。失败不应给出新 Stream 句柄。

Stream 销毁与双 Task 调度沿用 [U30](31-streams.md) 的身份和前缀规则。旧句柄失效不代表设备停止；Task A 的取消不能撤销 Task B 已接受的工作，后续 slot 复用也必须经过 owner generation 验证。

## 验证边界与复现

`tests/units/u32.c` 在正常设备进展下分别见证排队后缀取消、已开始作业到达终态、重复取消保持引用数，以及 owner 退出后容量复用。`tests/user/u32.c` 通过两个真实 Task 的系统调用验证跨任务隔离。受信测试补充检查内部取消和资源回收，两类入口覆盖不同边界。

以下命令分别运行 reference 与自行实现的 development，并逐一核对单卡、六卡结果。

```sh
make -C examples/tutorial run UNIT=32 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=32 PROFILE=development DEVICES=6
```

取消边界是未开始队尾可撤回、已开始头部须等待真实完成，Task 退出沿同一设备 quiet 与引用释放顺序推进。Event 前缀、Module、BO 和 Stream 的持有者分别在对应终态归还，不因队列长度变零就提前释放。[U33](34-host-pinning.md) 把用户页固定成异步 Host Copy 的来源或目的，使这个寿命规则进一步覆盖 DMA 正在访问的 Task 页。

## 本章可重放的完整文件增量

本章扩展 Stream 取消、退出与资源寿命，不重置早期 FREE/Job/Event 的队列语义；所有旧断言继续由累计固定测试覆盖。

- {download}`kernel/stream.c <../../examples/tutorial/chapter_sources/u32/kernel/stream.c>`（替换）。
<!-- tu-source-file unit=32 path=kernel/stream.c source=examples/tutorial/chapter_sources/u32/kernel/stream.c mode=replace -->

- {download}`kernel/stream.h <../../examples/tutorial/chapter_sources/u32/kernel/stream.h>`（替换）。
<!-- tu-source-file unit=32 path=kernel/stream.h source=examples/tutorial/chapter_sources/u32/kernel/stream.h mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u32/kernel/task.c>`（替换）。
<!-- tu-source-file unit=32 path=kernel/task.c source=examples/tutorial/chapter_sources/u32/kernel/task.c mode=replace -->

- {download}`kernel/uapi.c <../../examples/tutorial/chapter_sources/u32/kernel/uapi.c>`（替换）。
<!-- tu-source-file unit=32 path=kernel/uapi.c source=examples/tutorial/chapter_sources/u32/kernel/uapi.c mode=replace -->
