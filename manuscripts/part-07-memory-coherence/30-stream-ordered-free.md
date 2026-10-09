# U30：Stream 有序异步释放 Pool 块

[U29](29-memory-pools.md) 的 Pool 用活位和代际 token 记录 64 KiB 块所有权；U30 把释放意图排成指定 Stream FIFO 中的 FREE 控制项。此前已接受的 Kernel、Copy 和 PARAM 上传须先终结，且块不再有活动使用，FREE 才清活位供后续 Alloc 复用相同 offset。取消控制项只撤回释放意图，原 owner 与块数据仍保留，Task 退出也须按此前前缀和引用寿命收口。

本章 op52 `TuPoolFreeAsync` 接收 48 字节私有请求，规定 FREE 排在所属 Stream 的已有工作之后。`tests/user/u30.c` 用两个真实 Task 检查正常路径，`tests/units/u30.c` 检查无进度窗口、取消和 owner-exit 清理。下文关键函数沿请求接纳、排队、退休和失败收尾解释 Pool token 的寿命。

## 源码文件与输入边界

Pool 管 block 活位和释放 token，Stream 管 FIFO 与依赖，Module/Copy/BO 的新生产请求须尊重 Context closing。以下完整文件链接用于按真实调用关系核对未展开的辅助代码。

- `kernel/pool.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/pool.c>`
- `kernel/pool.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/pool.h>`
- `kernel/stream.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/stream.c>`
- `kernel/stream.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/stream.h>`
- `kernel/module.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/module.c>`
- `kernel/copy.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/copy.c>`
- `kernel/bo.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/bo.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`

当前 `reference` 文件累积了更高阶段的分支；U30 只启用本级范围。关键函数片段不能重放为同名 `development` 整文件，读者须在对应路径实现完整依赖，随后用实际运行判断，而不是把参考代码粘回待实现桩。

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
bool tu_pool_context_closing(TuContext *context)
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

### 流等待事件

`kernel/stream.c` 的 `tu_stream_wait_event` 固定生产者旧前缀并将 WAIT 放进 FIFO，后面的 FREE 不能越过尚未完成的依赖。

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

跨流 WAIT 捕获生产者已接受前缀，不追随 Event 后续 Record。WAIT 占软件 FIFO 位置，阻止其后的 FREE 越过旧 Kernel。依赖对象与 Context 不匹配时拒绝且不推进接受尾序。

### 流退役控制项

`kernel/stream.c` 的 `tu_stream_retire_controls` 在 FIFO 头检查 WAIT 真实终态，依赖失败会记录到消费者 Stream 而非假报 FREE 成功。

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

控制项在 FIFO 头部先检查 WAIT 依赖终态，未完成时不启动后继释放。Event 前缀失败会沿消费者 Stream 记录错误，而不把 FREE 假作成功。处理过程保存引用，避免公开号销毁后读到悬空对象。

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

### 模块作业准备

`kernel/module.c` 的 `tu_module_job_prepare` 在接受新作业前检查 Context 是否 pending FREE，防止不透明参数读集越过关闭意图。

同一函数，第 1/2 段。

> **示意片段**：说明 FREE 入队前固定 Module 作业持有的 BO/VA 引用。

```c
int tu_module_job_prepare(TuTask *owner, u64 context_handle,
                          u64 function_handle, const void *params,
                          u32 param_bytes, u32 grid, u32 block,
                          u32 shared_bytes, u64 *job_handle, u32 *device)
{
    TuModule *module;
    TuModuleJob *job = NULL;
    TuContext *context;
    u32 generation;
    int status;

    if (!owner || !job_handle || !device || (!params && param_bytes) ||
        !grid || grid > 16U || block < 32U || block > 128U ||
        (block & 31U) || shared_bytes > 4096U)
        return TU_UAPI_INVALID;
    module = tu_module_owned(owner, function_handle, true);
    if (!module || module->context_handle != context_handle)
        return TU_UAPI_STALE;
    if (param_bytes != module->param_bytes)
        return TU_UAPI_INVALID;
    if (module->poisoned)
        return TU_UAPI_EXECUTION;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context != module->context ||
        tu_context_resource_epoch(context) != module->resource_epoch) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
#if TU_UNIT >= 30
    if (tu_pool_context_closing(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    if (!module->workspace || !module->workspace->active ||
        module->uses == ~0U) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    for (u32 i = 0; i < TU_MODULE_JOB_CAPACITY; ++i)
        if (!tu_module_jobs[i].active &&
            tu_module_jobs[i].generation != ~0U) {
            job = &tu_module_jobs[i];
            break;
        }
    if (!job) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    status = tu_gpu_vm_hold_begin(context);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
    generation = job->generation + 1U;
    *job = (TuModuleJob){0};
    job->generation = generation;
    job->owner = owner;
```

ModuleJob 接受前取得 Context、代码与参数等所需引用，并检查其是否已有 pending FREE。新提交若可能读取被关闭 Context 的不透明参数，必须先返回 BUSY，不留半上传的 PARAM。旧 Job 已接受则持有自己的 workspace 与输入租约。

同一函数，第 2/2 段。

```c
    job->module = module;
    job->context = context;
    job->context_handle = context_handle;
    job->param_bytes = param_bytes;
    job->grid = grid;
    job->block = block;
    job->shared = shared_bytes;
    job->state = TU_MODULE_JOB_PREPARED;
    job->active = true;
    if (param_bytes)
        memcpy(job->params, params, param_bytes);
    ++module->uses;
    *device = tu_context_device(context);
    *job_handle = ((u64)generation << 32) |
                  (u32)(job - tu_module_jobs + 1U);
    return TU_UAPI_OK;
}
```

成功的旧 Job 后续按原次序先上传 PARAM，再提交真实 RV32 Kernel；FREE 排队不取消这个前缀。容量回压只暂缓虚拟设备描述符发布，不能重复上传已经确认完成的 PARAM。结果仍靠真实执行和 Event 前缀观察。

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

Task 退出通过 owner 清理入口取消残留排队项，计数只在真正取消活动 FREE token 时变化。已开始的 Copy 继续到安全终态，随后归还 Pin/BO。受信入口测试直接触发取消并检查 token，真实用户 Task 测试经退出路径检查同一资源终态；两类证据分别记录。

## Pool 复用与资源错误边界

真正的 Free 终态后可在同一 Pool 重新分配，backing 地址可相同但 block 句柄代际不同。新请求在待释放期间被拒绝，旧活动引用不会因软件排队而提前消失。

### 内存池分配

`kernel/pool.c` 的 `tu_pool_alloc` 从空闲位图取 64 KiB 块并更新代际，pending FREE 不会把仍占位的块提前暴露。

```c
int tu_pool_alloc(TuTask *owner, u64 handle, u64 bytes, u64 *block,
                  u64 *bo, u64 *bo_offset, u64 *gpu_va)
{
    TuPool *pool = tu_pool_owned(owner, handle);
    int status;

    if (!block || !bo || !bo_offset || !gpu_va || bytes != TU_POOL_BLOCK_BYTES)
        return TU_UAPI_INVALID;
    *block = *bo = *bo_offset = *gpu_va = 0;
    if (!pool || tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
#if TU_UNIT >= 30
    if (pool->pending_free)
        return TU_UAPI_BUSY;
#endif
    status = tu_pool_quiet(pool);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < pool->block_count; ++i) {
        TuPoolBlock *entry = &pool->blocks[i];

        if (entry->active || entry->generation == ~0U)
            continue;
        ++entry->generation;
        entry->active = true;
        *block = ((u64)entry->generation << 32) |
                 ((u32)(pool - tu_pools) * TU_POOL_BLOCK_CAPACITY +
                  i + 1U);
        *bo = pool->bo;
        *bo_offset = (u64)i * TU_POOL_BLOCK_BYTES;
        *gpu_va = pool->gpu_va + *bo_offset;
        return TU_UAPI_OK;
    }
    return TU_UAPI_NO_MEMORY;
}
```

分配从真实空闲位图选择一个 64 KiB 块，按该块代际产生新 handle。pending FREE 时不应绕过 closing 门禁重新拿到被占位的块。成功返还同 Pool backing 中的 BO、offset 和 GPUVA，容量满返回 NO_MEMORY。

### 内存池释放

`kernel/pool.c` 的 `tu_pool_free` 要求 owner、Pool 与 block generation 均匹配，活动执行或异步 pending 时返回 BUSY。

```c
int tu_pool_free(TuTask *owner, u64 handle, u64 block)
{
    TuPool *pool = tu_pool_owned(owner, handle);
    TuPoolBlock *entry;
    u32 slot = (u32)block;
    u32 pool_slot;
    u32 local_slot;
    int status;

    if (!pool || tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    if (!slot || slot > TU_POOL_CAPACITY * TU_POOL_BLOCK_CAPACITY)
        return TU_UAPI_STALE;
    --slot;
    pool_slot = slot / TU_POOL_BLOCK_CAPACITY;
    local_slot = slot % TU_POOL_BLOCK_CAPACITY;
    if (pool_slot != (u32)(pool - tu_pools) ||
        local_slot >= pool->block_count)
        return TU_UAPI_STALE;
    entry = &pool->blocks[local_slot];
    if (!entry->active || entry->generation != (u32)(block >> 32))
        return TU_UAPI_STALE;
#if TU_UNIT >= 30
    if (pool->pending_free || entry->closing)
        return TU_UAPI_BUSY;
#endif
    status = tu_pool_quiet(pool);
    if (status != TU_UAPI_OK)
        return status;
    entry->active = false;
    return TU_UAPI_OK;
}
```

同步释放仍要求同 owner、同 Pool 与有效 block generation，活动执行或异步 pending 时返回 BUSY。只有确认可安全归还才清活位。不同 Pool 的首块即便本地索引相同，也不能把外池 handle 当作本池块。

### 复制作业准备形状

`kernel/copy.c` 的 `tu_copy_job_prepare_shape` 核所有行的 Pin/BO 跨度，并在新接受前检查 Context closing，防止绕过待执行 FREE。

同一函数，第 1/2 段。

```c
static int tu_copy_job_prepare_shape(TuTask *owner,
                                     const TuCopy2DAsync *request,
                                     u64 *handle, u32 *device)
{
    TuCopyJob *job = NULL;
    TuContext *context;
    TuHostPin *pin;
    TuBoCopyLease lease;
    u64 host_span;
    u64 bo_span;
    u64 rows;
    u32 access;
    int status;

    if (!owner || !request || !handle || !device || !request->width_bytes ||
        !request->height || request->host_pitch < request->width_bytes ||
        request->bo_pitch < request->width_bytes || request->reserved ||
        request->direction > TU_BO_COPY_D2H)
        return TU_UAPI_INVALID;
    rows = request->height - 1U;
    if (rows > (~0ULL - request->width_bytes) / request->host_pitch ||
        rows > (~0ULL - request->width_bytes) / request->bo_pitch)
        return TU_UAPI_INVALID;
    host_span = rows * request->host_pitch + request->width_bytes;
    bo_span = rows * request->bo_pitch + request->width_bytes;
    if (request->host_offset > ~0ULL - host_span ||
        request->bo_offset > ~0ULL - bo_span)
        return TU_UAPI_INVALID;
    *handle = 0;
    status = tu_context_acquire(owner, request->context, &context);
    if (status != TU_UAPI_OK)
        return status;
#if TU_UNIT >= 30
    if (tu_pool_context_closing(context)) {
        status = TU_UAPI_BUSY;
        goto put_context;
    }
#endif
    access = request->direction == TU_BO_COPY_H2D ?
             TU_HOST_ACCESS_READ : TU_HOST_ACCESS_WRITE;
    status = tu_pin_acquire(owner, request->pin, request->host_offset,
                             host_span, access, &pin);
    if (status != TU_UAPI_OK)
        goto put_context;
    status = tu_bo_copy_acquire(owner, context, request->bo,
                                request->bo_offset, bo_span, &lease);
    if (status != TU_UAPI_OK)
        goto put_pin;
    for (u32 i = 0; i < TU_COPY_JOB_CAPACITY; ++i)
        if (!tu_copy_jobs[i].active &&
            tu_copy_jobs[i].generation != ~0U) {
            job = &tu_copy_jobs[i];
            break;
        }
    if (!job) {
        status = TU_UAPI_NO_MEMORY;
        goto put_lease;
    }
    status = tu_gpu_vm_copy_hold_begin(context);
    if (status != TU_UAPI_OK)
```

Host Copy 准备先检查所有行有效数据的完整 Pin/BO 跨度，避免仅首行合法却末行越界。取得 Context 后的新接受还要检查整个 Context 的 closing，故即使目标 BO 不在待释放块内，也保守拒绝。已接受的旧 Job 不会在此重新准备。

同一函数，第 2/2 段。

```c
        goto put_lease;
    u32 generation = job->generation + 1U;

    *job = (TuCopyJob){0};
    job->generation = generation;
    job->owner = owner;
    job->context = context;
    job->pin = pin;
    job->lease = lease;
    job->context_handle = request->context;
    job->pin_offset = request->host_offset;
    job->width_bytes = request->width_bytes;
    job->height = request->height;
    job->host_pitch = request->host_pitch;
    job->bo_pitch = request->bo_pitch;
    job->resource_epoch = tu_context_resource_epoch(context);
    job->device = tu_context_device(context);
    job->direction = request->direction;
    job->state = TU_COPY_PREPARED;
    job->active = true;
    *device = job->device;
    *handle = ((u64)generation << 32) |
              (u32)(job - tu_copy_jobs + 1U);
    return TU_UAPI_OK;
put_lease:
    tu_bo_copy_release(&lease);
put_pin:
    tu_pin_put(pin);
put_context:
    tu_context_put(context);
    return status;
}
```

取得 Pin、BO lease 和 CopyJob 槽位后才可能排入 Stream。失败按逆序退还临时引用，不推进软件尾序或设备 tail。旧 Job 的后续分段仍用原租约继续运行，直到真实终态才能被 reap。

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
#if TU_UNIT >= 20
    if (bo->role != TU_BO_ROLE_PUBLIC
#if TU_UNIT >= 29
        && bo->role != TU_BO_ROLE_POOL
#endif
        ) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
#if TU_UNIT >= 29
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
#if TU_UNIT >= 30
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

### 任务释放

`kernel/task.c` 的 `tu_task_release` 先撤未启动队列项、再等活动 Job 与 Pool 引用静止，未知静止时保留可追踪对象。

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

Task 退出先撤回未开始的队列项，再等待已开始 Job 与 Pool 相关引用达到安全终态。pending FREE 的 token 在队列终态时收口，公开 Pool block 在引用静止后销毁。静止状态未知的对象继续保留，错误结果区分可重试与需收口的终态。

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

资源依赖收口后才检查 pinrefs 与用户页，最后归还 ELF、栈和页表物理页。Task 停止调度后，已接纳的 DMA 仍持有 Pin 引用；设备静止并释放这些引用后，退出路径才归还物理页。受信固定测试和两真实用户 Task 分别核对取消、完成与回收结果。

## 验证边界与复现

受信固定程序先接受真实 Kernel 而暂不推进，再由另一 Stream 排 WAIT 与 FREE；旧 Kernel 的 PARAM 上传、RV32 数值、Event 终态必须先发生。新的 Kernel、线性/二维/D2D Copy 与 BO Copy 在 closing 期间应被拒绝且 tail 不变，FREE 成功后同 offset 可复用但句柄代际更新。另一个窗口应证明 CancelQueued 或 owner-exit 实际取消 token 时旧块仍活着。

用户每卡两真实 Task 各必经 live-resource yield；正常 FREE 退休与退出取消的实际计数由各自观察窗口合并核对，不假定每个 Task 都必然留下排队 token。四条命令分别运行 reference 与自行实现的 development 的一、六卡；历史旧版的通过日志不能代替当前聚焦页的运行。此页也不能通过整文件重放自动生成当前 development 树。

```sh
make -C examples/tutorial run UNIT=30 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=30 PROFILE=reference DEVICES=6
make -C examples/tutorial run UNIT=30 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=30 PROFILE=development DEVICES=6
```

U30 的 FREE 控制项只在所属 Stream 的前缀完成、块不再被引用时退休；此后 Pool bitmap 和 token 代际才允许复用。若 FREE 被取消，原块仍归原 owner，已接受的前序作业也继续按原票据完成。[U31](31-managed-address-space.md) 在这个 Context/BO/GPUVA 对象体系上建立 CPU 与 GPU 同数值地址的 Managed 块，并显式记录初始 CPU 所有权。
