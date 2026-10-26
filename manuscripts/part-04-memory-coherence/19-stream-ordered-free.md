# 第19章：Stream有序内存释放实现

配套程序：U18；运行时使用 `UNIT=18`。

[U17](18-memory-pools.md) 的 Pool 用活位和代际 token 记录 64 KiB 块所有权；U18 把释放意图排成同一 Stream FIFO 中的 FREE 控制项。本章只引入 Stream 的 owner、Context、FIFO、进度与退出基础，不提前启用后续 Kernel、Copy、Event 或 PARAM 工作类型。已有 Ring/BO DMA 引用仍可让队首 FREE 等待；即便后一项自己的块已空闲，也不得越过队首回收。取消控制项只撤回释放意图，原 owner 与块数据仍保留。

本章 op52 `TuPoolFreeAsync` 接收 48 字节私有请求。基础验收 `tests/units/u18_free_base.c` 用两个独立 Pool/BO 与真实在途 DMA 引用检查队首阻塞、后项不越序、释放后顺序退休及退出取消；原 `tests/units/u18.c`、`tests/user/u18.c` 的完整 Runtime 综合断言保留，待 U37 具备相应生产者后累计运行。下文保留重排前参考实现的部分摘录，含后续工作类型与旧编号条件，不能逐字当作 U18 可重放整文件；本章准确的阶段文件在末尾下载清单。

## 源码文件与输入边界

Pool 管 block 活位和释放 token，Stream 管 FIFO 与依赖；U18 先接入 BO/VM 的真实 in-flight 判定和 Context closing。以下最终参考文件链接只用于对照完整演进，阶段构建以末尾增量清单为准。

- `kernel/pool.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/pool.c>`
- `kernel/pool.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/pool.h>`
- `kernel/stream.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/stream.c>`
- `kernel/stream.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/stream.h>`
- `kernel/module.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/module.c>`
- `kernel/copy.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/copy.c>`
- `kernel/bo.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/bo.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`

后续 `TU_UNIT` 分支只在对应阶段启用；本章以 U18 条件编译范围和实际运行结果为准。

## 创建待执行释放意图

Pool 在受信入口验证 owner、Context、Pool 与 block 代际，随后设置 pending/closing 并生成 token。此时 block 仍活着，不返还 backing，也没有设备执行 hold。

### 内存池释放异步准备

`kernel/pool.c` 的 `tu_pool_free_async_prepare` 核 owner、Context、代际和活块后建立待释放 token，此时仍保留 block.active。

```c
int tu_pool_free_async_prepare(TuTask *owner, u64 context_handle,
                                u64 pool_handle, u64 block_handle,
                                TuPoolFreeToken *token)
{
    TuPool *pool = tu_pool_owned(owner, pool_handle);
    TuPoolBlock *entry;
    TuContext *context;
    u32 slot = (u32)block_handle;
    u32 index;
    int status;

    if (!token)
        return TU_UAPI_INVALID;
    *token = (TuPoolFreeToken){0};
    if (!pool || pool->context_handle != context_handle ||
        tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    if (pool->poisoned)
        return TU_UAPI_EXECUTION;
    if (!slot || slot > TU_POOL_CAPACITY * TU_POOL_BLOCK_CAPACITY)
        return TU_UAPI_STALE;
    --slot;
    if (slot / TU_POOL_BLOCK_CAPACITY != (u32)(pool - tu_pools))
        return TU_UAPI_STALE;
    index = slot % TU_POOL_BLOCK_CAPACITY;
    if (index >= pool->block_count)
        return TU_UAPI_STALE;
    entry = &pool->blocks[index];
    if (!entry->active || entry->generation != (u32)(block_handle >> 32))
        return TU_UAPI_STALE;
    if (entry->closing)
        return TU_UAPI_BUSY;
    if (pool->pending_free == ~0U)
        return TU_UAPI_NO_MEMORY;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context != pool->context ||
        tu_context_resource_epoch(context) != pool->resource_epoch) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    ++pool->pending_free;
    entry->closing = true;
    *token = (TuPoolFreeToken){pool, context, owner, pool_handle,
                               block_handle, pool->resource_epoch,
                               pool->device_generation, index, true};
    return TU_UAPI_OK;
}
```

准备入口先核 Pool 与 block 属于同一 owner、同一 Context、同一代际，且块确实活动。成功仅保留控制 token 并标记待释放，块的 active 位此刻不清。已有 pending 或执行 hold 会拒绝新意图，避免两次释放同一块。

### 内存池上下文关闭中

`kernel/pool.c` 的 `tu_pool_context_closing` 检查整个 Context 是否有 pending FREE；新 Kernel 或 Copy 接受因此保守返回 BUSY。

```c
bool tu_pool_context_closing(const TuContext *context)
{
    if (!context)
        return false;
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i)
        if (tu_pools[i].active && tu_pools[i].context == context &&
            tu_pools[i].pending_free)
            return true;
    return false;
}
```

查询的是整个 Context 是否已有待释放意图，而不只猜测新请求是否碰同一块。Kernel 参数读集不透明，因此新的 Kernel 或 Copy 接受要保守拒绝。此前已经接受的 PARAM 上传和 Copy 段仍可继续到终态。

### 流内存池释放异步

`kernel/stream.c` 的 `tu_stream_pool_free_async` 把释放 token 排进本流 FIFO，容量或身份失败时撤销意图与引用。

```c
int tu_stream_pool_free_async(TuTask *owner,
                               const TuPoolFreeAsync *request)
{
    TuStream *stream;
    TuStreamCard *card;
    TuPoolFreeToken token = {0};
    TuStreamEntry *entry;
    u32 index;
    int status;

    if (!request)
        return TU_UAPI_INVALID;
    stream = tu_stream_owned(owner, request->stream);
    if (!stream || stream->context_handle != request->context)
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
    status = tu_pool_free_async_prepare(owner, request->context,
                                         request->pool, request->block,
                                         &token);
    if (status != TU_UAPI_OK)
        return status;
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    entry = &stream->fifo[index];
    *entry = (TuStreamEntry){0};
    entry->free = token;
    entry->tail = ++stream->accepted_tail;
    entry->order = ++card->next_order;
    entry->kind = TU_STREAM_ENTRY_FREE;
    ++stream->count;
    return TU_UAPI_OK;
}
```

Stream 入口把受信 token 排进自身 FIFO，建立与此前工作同一尾序关系。FIFO 容量或身份失败时须取消准备意图并退引用，不能留下关闭但无队列项的块。返回 OK 只表示已接受，并不表示块已变空闲。

### 内存池释放异步请求

`kernel/uapi.c` 的 `tu_pool_free_async_request` 从只读用户页取完整 48 字节请求，校验后转交受信 Stream 入口。

```c
static TuS64 tu_pool_free_async_request(TuTask *task, u64 address)
{
    TuPoolFreeAsync request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_stream_pool_free_async(task, &request);
}
```

公开 op52 只读取完整 48 字节结构，校验 header 后转交受信 Stream 入口。请求没有输出字段，合法只读用户页不应因缺 W 被拒绝。用户可指定的是自己的 Context、Stream、Pool 和 block 句柄，而非内部 token 指针。

## WAIT FREE旧作业

其他 Stream 的 WAIT 可以先引用生产者 Event，再在本流排 FREE。等待未满足时物理 Ring tail 不应因 FREE 自己增长；旧 Kernel 真正上传 PARAM 并执行后，依赖才允许控制项退休。

### 等待既有前缀

FREE 作为 Stream 控制项继承已排队 WAIT/Event 的前缀；Event 的记录快照及跨流等待由 [U31](../part-06-asynchronous-runtime/32-events.md) 的 `tu_stream_wait_event` 处理。这里的关键是退役时不能越过尚未完成的前缀。

### 流退役控制项

`kernel/stream.c` 的 `tu_stream_retire_controls` 在 FIFO 头检查 WAIT 真实终态，依赖失败会记录到消费者 Stream 而非假报 FREE 成功。

同一函数，第 1/2 段。

此块超过 60 行，FIFO 头依赖、错误前缀和 FREE token 退休共用同一段控制流，不能拆开后分别判断。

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
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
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
```

控制项在 FIFO 头部先检查 WAIT 依赖终态，未完成时不启动后继释放。Event 前缀失败会沿消费者 Stream 记录错误，而不把 FREE 假作成功。处理过程保存引用，避免公开号销毁后读到悬空对象。

同一函数，第 2/2 段。

```c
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

FREE token 到达头部后调用 Pool 的真实 poll；块仍被执行 hold 使用时保持未就绪。只有安全终态才退休 FIFO 控制项并配对放掉 token 和 Context 引用。后续同流工作从软件头序得到放行，不借物理 Ring 假造执行。

### 内存池释放异步轮询

`kernel/pool.c` 的 `tu_pool_free_async_poll` 核 token、代际与设备静止，执行引用全退后才清 block.active 并允许复用。

```c
int tu_pool_free_async_poll(TuPoolFreeToken *token)
{
    TuPool *pool;
    TuPoolBlock *entry;

    if (!token || !token->active || !token->pool)
        return TU_UAPI_INVALID;
    pool = token->pool;
    if (!pool->active || tu_pool_handle(pool) != token->pool_handle ||
        pool->context != token->context || pool->owner != token->owner ||
        token->block_index >= pool->block_count || !pool->pending_free)
        return TU_UAPI_NOT_READY;
    entry = &pool->blocks[token->block_index];
    if (!entry->active || !entry->closing ||
        entry->generation != (u32)(token->block_handle >> 32))
        return TU_UAPI_NOT_READY;
    if (tu_pool_ring_quiet(pool, true) &&
        !tu_gpu_vm_external_busy(pool->context) &&
        tu_bo_pool_quiet(pool->owner, pool->context, pool->bo,
                          pool) == TU_UAPI_OK) {
        tu_pool_free_async_cancel(token);
        return TU_UAPI_STALE; /* Reset retired only this FREE intent. */
    }
    if (pool->poisoned || tu_pool_epoch(pool) != TU_UAPI_OK ||
        pool->resource_epoch != token->resource_epoch ||
        !tu_pool_ring_quiet(pool, false) ||
        tu_pool_quiet(pool) != TU_UAPI_OK)
        return TU_UAPI_NOT_READY;
    entry->active = false;
    tu_pool_free_async_cancel(token);
    return TU_UAPI_OK;
}
```

轮询先核 token 所属 Pool、block 和设备代际，再判断是否已确认静止且无执行引用。成功才将块标记为空闲，允许新 `Alloc` 重用同一 backing offset。若故障后无法确认设备静止，保持意图和引用，不用隐式 Reset 清场。

### 已接纳作业的引用

`tu_module_job_prepare` 在 [U29](../part-06-asynchronous-runtime/30-module-kernel-arguments.md) 解释 Kernel 作业引用。FREE 接纳后，旧 Job 仍按原顺序完成；Context closing 只阻止新的 Kernel/Copy 接纳，不撤销已持有的引用。

## 取消 token 和保留原块

CancelQueued 对排队 FREE 可撤销意图，重复调用不能双重释放。它与 Kernel 已启动后的取消规则不同：旧 Kernel 继续到终态，Pool block 仍由原 owner 持有。

### 内存池释放异步取消

`kernel/pool.c` 的 `tu_pool_free_async_cancel` 清 pending/closing 并退 token 引用，却保留原块的 active、handle 和内容。

```c
void tu_pool_free_async_cancel(TuPoolFreeToken *token)
{
    TuPool *pool;

    if (!token || !token->active)
        return;
    pool = token->pool;
    if (!pool || !pool->pending_free ||
        token->block_index >= pool->block_count ||
        !pool->blocks[token->block_index].closing)
        panic("tutorial Pool FREE token underflow");
    pool->blocks[token->block_index].closing = false;
    --pool->pending_free;
    tu_context_put(token->context);
    *token = (TuPoolFreeToken){0};
}
```

取消清除 pending/closing 并配对退 token 引用，但不改 block.active。原 block handle、内容与 offset 仍属于创建者，可再次使用或显式同步 Free。取消不是成功执行 FREE，也不交接给其他 owner。

### 流取消条目

`kernel/stream.c` 的 `tu_stream_cancel_entry` 对 FREE 撤销意图与队列引用，对 WAIT 退 Event 快照；活动 Job 继续执行。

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

针对 FREE 的分支只撤意图与队列引用；WAIT 则退对应 Event 快照。已启动 Kernel 和 Copy 不走此可取消队尾分支，仍保留设备引用。各项一次一退，避免重复 CancelQueued 造成引用下溢。

### 流取消后缀

`kernel/stream.c` 的 `tu_stream_cancel_suffix` 裁剪未启动的 FIFO 后缀，FREE token 退场后原 Pool 块仍保持活动。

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

按 FIFO 保留前缀裁剪尚未开始的项，不把 active Job 从设备里抹去。FREE token 被移除后 Pool 仍有活动 block，后续 Sync 须见证原前缀真实结束。再次裁剪同一队尾没有第二份 token 可 put。

### 流取消所有者

`kernel/stream.c` 的 `tu_stream_cancel_owner` 在 Task 退出时按 owner 撤销剩余 FREE token，已开始的 Copy 等真实终态再退 Pin/BO。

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

Task 退出通过 owner 清理入口取消残留排队项，计数只在真正取消活动 FREE token 时变化。已开始的 Copy 继续到安全终态，随后归还 Pin/BO。受信入口测试直接触发取消并检查 token，真实用户 Task 测试经退出路径检查同一资源终态；两类证据分别记录。

## Pool 复用与资源错误边界

真正的 Free 终态后可在同一 Pool 重新分配，backing 地址可相同但 block 句柄代际不同。新请求在待释放期间被拒绝，旧活动引用不会因软件排队而提前消失。

### Pool 复用边界

[U17](18-memory-pools.md) 的 `tu_pool_alloc` 与 `tu_pool_free` 维持块活位、代际和 64 KiB 对齐。FREE 控制项尚未退休时，原块仍活着且 closing 拒绝新使用；退休完成后，同一 offset 可以复用，但旧 block token 必须 `STALE`。

### Copy 接纳边界

[U33](../part-06-asynchronous-runtime/34-host-pinning.md) 的 Pin 作业取得 Task 页引用；Copy 的 BO/Context 引用在原有接纳路径取得，本章增加 closing 检查。失败或取消 FREE 不会释放仍由旧 Copy 持有的页与块。

### BO 用户复制

`kernel/bo.c` 的 `tu_bo_copy_user` 建同步传输前检查 owner、Context、BO 和 closing；有待释放意图时不再发 DMA。

同一函数，第 1/2 段。

```c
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
        return TU_UAPI_FAULT;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
#if TU_HAS_UNIT_29
    if (bo->role != TU_BO_ROLE_PUBLIC
#if TU_HAS_UNIT_17
        && bo->role != TU_BO_ROLE_POOL
#endif
        ) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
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
    if (offset > bo->bytes || bytes > bo->bytes - offset) {
        tu_context_put(context);
        return TU_UAPI_INVALID;
    }
#if TU_HAS_UNIT_18
    if (tu_pool_context_closing(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    tu_context_put(context);
    while (done < bytes) {
        DmaBuffer page = {0};
        TuBoTransfer transfer = {0};
        u32 chunk = bytes - done < TU_DMA_PAGE_BYTES ?
                    (u32)(bytes - done) : TU_DMA_PAGE_BYTES;
```

公开 BO Copy 在建立同步传输之前检查 owner、Context、BO 与范围。若 Context 正有待执行 FREE，新生产传输返回 BUSY，不能绕过 Stream closing 直接发 DMA。拒绝前不增长设备接受序号。

同一函数，第 2/2 段。

```c
        if (dma_alloc_pages(0, &page) != 0)
            return TU_UAPI_NO_MEMORY;
        if (direction == TU_BO_COPY_H2D &&
            tu_copy_from_user(&owner->user_table, page.cpu_addr,
                              user_va + done, chunk) != 0) {
            dma_free_pages(&page);
            return TU_UAPI_FAULT;
        }
        status = tu_bo_transfer_begin(owner, context_handle, handle,
                                      offset + done, page.phys_addr, chunk,
                                      direction == TU_BO_COPY_D2H,
                                      &transfer);
        if (status != TU_UAPI_OK) {
            dma_free_pages(&page);
            return status;
        }
        status = tu_bo_transfer_wait(&transfer);
        if (!transfer.quiet) {
            transfer.bo->held_page = page;
            transfer.bo->quarantined = true;
            tu_puts("TU BO CLEANUP FAIL: DMA page retained\n");
            return TU_UAPI_EXECUTION;
        }
        if (status == TU_UAPI_OK && direction == TU_BO_COPY_D2H &&
            tu_copy_to_user(&owner->user_table, user_va + done,
                            page.cpu_addr, chunk) != 0)
            status = TU_UAPI_FAULT;
        tu_bo_transfer_end(&transfer);
        dma_free_pages(&page);
        if (status != TU_UAPI_OK)
            return status;
        done += chunk;
    }
    return TU_UAPI_OK;
}
```

此前已接受的传输保持自己的 backing 与 Pin 引用，直到设备确认不再访问。函数按真实设备结果结束复制，不能拿 CPU 写 payload 代替。Pool 块再分配复用同 offset 时，新 handle generation 是唯一有效身份。

## Reset、退出与实际门禁

故障代际可使旧 token 失效，但只有显式 Reset ACK 且设备确已静止时才能清理；未知静止的隔离路径仍保留对象。用户退出计数应区分正常 FREE 退休与 owner-exit 真取消两种终态。

### 内存池命令环静止

`kernel/pool.c` 的 `tu_pool_ring_quiet` 联合检查当前 Ring 代际和旧代 ACK，FIFO 空并不足以证明显存块安全。

```c
static bool tu_pool_ring_quiet(const TuPool *pool, bool new_generation)
{
    u32 device = tu_context_device(pool->context);
    TuRing *ring = tu_bo_device_ring(device);
    volatile u32 *regs;

    if (!ring || device >= tu_device_count ||
        ring->card != &tu_devices[device] ||
        (ring->generation != pool->device_generation) != new_generation)
        return false;
    regs = (volatile u32 *)ring->card->bar[0].addr;
    if (!regs || regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
                     ring->generation ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] ||
        regs[GPGPU_REG_RING_HEAD / sizeof(u32)] !=
            regs[GPGPU_REG_RING_TAIL / sizeof(u32)] ||
        (regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
         (GPGPU_STATUS_BUSY | GPGPU_STATUS_ERROR)))
        return false;
    mmio_acquire();
    return true;
}
```

Pool 的设备静止判断包含当前代际、Ring 状态和旧代已确认 ACK 的关系。不能仅凭软件 FIFO 空了便释放显存块。若无法确认设备静止，返回否并保留 token 与 backing。

### 流释放退役计数

`kernel/stream.c` 的 `tu_stream_free_retire_count` 只数真正执行并从 FIFO 头退役的 FREE，不包含取消项或 Kernel 完成。

```c
u64 tu_stream_free_retire_count(void)
{
    return tu_retired_frees;
}
```

计数只在 FREE 控制项成功执行并实际从 FIFO 头退休时递增。它不统计被取消的 token，也不把普通 Kernel 完成算作释放。与 owner-exit 取消计数相加时须限定相同测试窗口。

### 流退出取消释放计数

`kernel/stream.c` 的 `tu_stream_exit_cancel_free_count` 只数 owner 退出入口实际撤销的活动 FREE token，需按独立测试窗口核对。

```c
u64 tu_stream_exit_cancel_free_count(void)
{
    return tu_exit_cancel_frees;
}
```

计数只观察 owner 退出清理入口实际取消的活动 FREE token。受信 fixture 直接调用同一入口也会增加它，所以用户路径要在独立前后窗口核数。计数本身不证明 GPU 数值，仍须检查原 block 活性与引用。

### Task 退出

`reference/kernel/task.c::tu_task_release` 先取消未启动的 FREE 后缀，等待已接纳作业退出，再按 owner 清理 Pool。取消只清 pending/closing，不清块活位；由 owner 最终退役资源。

## 验证边界与复现

U18 基础固定程序先让第一个 Pool 的 BO 保持真实 DMA 引用，再将其 FREE 放入队首；第二个独立 Pool/BO 已可释放的 FREE 排在后面。进度查询须先报告未就绪且两块都未回收；引用退休后两项按 FIFO 顺序回收，复用时旧 token 仍失效。另一个窗口证明取消或 owner-exit 只撤回意图，绝不提前释放仍被 DMA 使用的 backing。后续完整综合程序才检查 Kernel/PARAM、Event、Copy/BO Copy 在 Stream closing 下的拒绝与资源终态，这些断言到 U37 仍原样累计执行。

以下命令分别运行 reference 与自行实现的 development 的一、六卡基础验收；未完成的 development 桩应如实失败，不能用参考版替代。

```sh
make -C examples/tutorial run UNIT=18 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=18 PROFILE=reference DEVICES=6
make -C examples/tutorial run UNIT=18 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=18 PROFILE=development DEVICES=6
```

U18 的 FREE 控制项只在所属 Stream 的前缀完成、块不再被引用时退休；此后 Pool bitmap 和 token 代际才允许复用。若 FREE 被取消，原块仍归原 owner。[U19](20-managed-address-space.md) 在这个 Context/BO/GPUVA 对象体系上建立 CPU 与 GPU 同数值地址的 Managed 块，并显式记录初始 CPU 所有权。

## U18 完整源码增量

以下文件只加入 FREE 控制项所需的 Stream 基础与 Pool/BO/VM 引用寿命接线。`stream.c/h` 是本章新编的 FREE-only FIFO 阶段文件，不是后续 Runtime Stream 的最终整文件快照；其余文件要求前章 U17 的准确 SHA-256。U18 不启用 Kernel、Copy、Event 或 PARAM 工作生产者，也不引入双引擎。

- {download}`kernel/stream.c <../../examples/tutorial/chapter_sources/u18/kernel/stream.c>`（新增）。
<!-- tu-source-file unit=18 path=kernel/stream.c source=examples/tutorial/chapter_sources/u18/kernel/stream.c mode=create -->

- {download}`kernel/stream.h <../../examples/tutorial/chapter_sources/u18/kernel/stream.h>`（新增）。
<!-- tu-source-file unit=18 path=kernel/stream.h source=examples/tutorial/chapter_sources/u18/kernel/stream.h mode=create -->

- {download}`kernel/pool.c <../../examples/tutorial/chapter_sources/u18/kernel/pool.c>`（替换）。
<!-- tu-source-file unit=18 path=kernel/pool.c source=examples/tutorial/chapter_sources/u18/kernel/pool.c mode=replace -->

- {download}`kernel/pool.h <../../examples/tutorial/chapter_sources/u18/kernel/pool.h>`（替换）。
<!-- tu-source-file unit=18 path=kernel/pool.h source=examples/tutorial/chapter_sources/u18/kernel/pool.h mode=replace -->

- {download}`kernel/bo.c <../../examples/tutorial/chapter_sources/u18/kernel/bo.c>`（替换）。
<!-- tu-source-file unit=18 path=kernel/bo.c source=examples/tutorial/chapter_sources/u18/kernel/bo.c mode=replace -->

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u18/kernel/gpu_vm.c>`（替换）。
<!-- tu-source-file unit=18 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u18/kernel/gpu_vm.c mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u18/kernel/task.c>`（替换）。
<!-- tu-source-file unit=18 path=kernel/task.c source=examples/tutorial/chapter_sources/u18/kernel/task.c mode=replace -->

- {download}`kernel/uapi.c <../../examples/tutorial/chapter_sources/u18/kernel/uapi.c>`（替换）。
<!-- tu-source-file unit=18 path=kernel/uapi.c source=examples/tutorial/chapter_sources/u18/kernel/uapi.c mode=replace -->
