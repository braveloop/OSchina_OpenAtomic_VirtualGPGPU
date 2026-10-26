# 第32章：Event与跨Stream同步实现

配套程序：U31；运行时使用 `UNIT=31`。

[U30](31-streams.md) 已让 Stream 给每个接收的作业分配递增尾序；“接受前缀”指截至某个尾序已被该 Stream 接收的全部作业。U31 在 Event Record 时保存当时的 Stream 身份和尾序，因此记录之后新提交的作业不属于这次 Event。另一条 Stream 可把 WAIT 控制项排入自己的 FIFO，只有这份旧前缀成功完成后，才允许执行 WAIT 后面的作业。若等待结果是错误，内核把错误记入等待方 Stream，并取消 WAIT 后面尚未执行的队列项。重录或销毁公开 Event 句柄都不改变已排队 WAIT 持有的快照；Query、Sync 与清理仍需按 owner、Context 和代际核对对象。

下列关键函数保留真实 `TU_HAS_UNIT_xx` 能力条件分支。固定请求结构由 `support/tu_uapi.h` 提供，用户与受信检查分别在 `tests/user/u31.c`、`tests/units/u31.c`。

## 源码文件与输入边界

Event 对象负责句柄与快照寿命，Stream 对象负责已接受序号及等待队列，Task 调度只决定 CPU 何时再观察依赖。完整参考文件可直接下载核对未展开的调用者。

- `kernel/event.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/event.c>`
- `kernel/stream.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/stream.c>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`
- `kernel/primary.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/primary.c>`

完整 `reference` 文件可逐个追踪 Event 创建、记录、查询和等待；Pool FREE 已在前驱 U18 接入，双引擎路径由后续 `TU_HAS_UNIT_36` 接入。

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

Record 先核 Event 与 Stream 属于同一 Task、同一 Context，再把 Stream 当前已接受的末尾序号写进新快照并取得 Stream 引用。这个序号划定了本次记录要等待的作业集合，记录后继续提交的命令会得到更高序号，不算入旧 Event。若 Event 原来已有记录，成功替换 latest 后才释放旧快照；已经由 WAIT 单独引用的旧快照仍有效。捕获失败时保持旧记录并归还本次临时引用，避免留下没有可等待目标的 Event。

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

Stream 前缀的捕获和轮询已在 [U30](31-streams.md) 展开：Record 固定当时的 `accepted_tail`，Query 只检查该尾序以前的退休结果。U31 独有的是 Event 持有这份不可变快照；后续同流提交不会进入旧记录，销毁公开号也不会撤销已排队 WAIT 的强引用。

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

WAIT 控制项的 FIFO 退休沿用 [U30](31-streams.md)；依赖前缀成功时才移除 WAIT 并允许后续作业启动。若前缀失败，错误写入等待方 Stream，后缀尚未开始的项被取消并配对释放引用。仅仅到达任意终态不能放行后续作业。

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

Primary 作用域复位与 Task 退出仍复用 [U28](../part-05-vm-context-management/29-runtime-primary-context.md)、[U25](../part-05-vm-context-management/26-vm-bind-transactions.md) 的依赖清理顺序。U31 先退 Event 快照和 Stream 持有；任何在途 WAIT 或设备引用未 quiet 时，不能提前释放 owner 页、BO 或 Context。

## 验证边界与复现

固定检查应分别见证 Record 捕获旧前缀、后续同流提交不倒灌、跨流 WAIT 阻止后续作业、销毁公开号后快照仍可正确终结，以及两真实 Task 的独立 Context。单卡与六卡必须分别检查设备身份和数值，不能把一条等待循环当作 Event 完成证据。

以下命令分别运行 reference 与自行实现的 development；按当次源码和设备配置核对上述断言。

```sh
make -C examples/tutorial run UNIT=31 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=31 PROFILE=development DEVICES=6
```

Event 是固定 Stream 前缀的可共享观察点，WAIT 是带引用的队列依赖，二者都须等对应前缀真正退休才报告完成。重录 Event 不改变已经排队的 WAIT，销毁或 Task 退出也不能提前丢掉仍被引用的 Stream。[U32](33-resource-lifetimes.md) 在这个引用模型上区分未开始队尾的可取消项与已经在设备上运行的头部。

## 本章可重放的完整文件增量

本章在同一 Stream 队列中增添 Event 记录和等待，既有 FREE 与 Module Job 的前缀结果、取消和资源引用继续累计。

- {download}`kernel/event.c <../../examples/tutorial/chapter_sources/u31/kernel/event.c>`（新建）。
<!-- tu-source-file unit=31 path=kernel/event.c source=examples/tutorial/chapter_sources/u31/kernel/event.c mode=create -->

- {download}`kernel/event.h <../../examples/tutorial/chapter_sources/u31/kernel/event.h>`（新建）。
<!-- tu-source-file unit=31 path=kernel/event.h source=examples/tutorial/chapter_sources/u31/kernel/event.h mode=create -->

- {download}`kernel/primary.c <../../examples/tutorial/chapter_sources/u31/kernel/primary.c>`（替换）。
<!-- tu-source-file unit=31 path=kernel/primary.c source=examples/tutorial/chapter_sources/u31/kernel/primary.c mode=replace -->

- {download}`kernel/stream.c <../../examples/tutorial/chapter_sources/u31/kernel/stream.c>`（替换）。
<!-- tu-source-file unit=31 path=kernel/stream.c source=examples/tutorial/chapter_sources/u31/kernel/stream.c mode=replace -->

- {download}`kernel/stream.h <../../examples/tutorial/chapter_sources/u31/kernel/stream.h>`（替换）。
<!-- tu-source-file unit=31 path=kernel/stream.h source=examples/tutorial/chapter_sources/u31/kernel/stream.h mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u31/kernel/task.c>`（替换）。
<!-- tu-source-file unit=31 path=kernel/task.c source=examples/tutorial/chapter_sources/u31/kernel/task.c mode=replace -->

- {download}`kernel/task.h <../../examples/tutorial/chapter_sources/u31/kernel/task.h>`（替换）。
<!-- tu-source-file unit=31 path=kernel/task.h source=examples/tutorial/chapter_sources/u31/kernel/task.h mode=replace -->

- {download}`kernel/uapi.c <../../examples/tutorial/chapter_sources/u31/kernel/uapi.c>`（替换）。
<!-- tu-source-file unit=31 path=kernel/uapi.c source=examples/tutorial/chapter_sources/u31/kernel/uapi.c mode=replace -->
