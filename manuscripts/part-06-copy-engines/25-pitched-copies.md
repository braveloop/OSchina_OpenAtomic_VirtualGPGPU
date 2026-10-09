# U25：带行跨度的异步二维复制

[U24](../part-05-asynchronous-runtime/24-host-pinning.md) 已让 Pin lease 随异步 Host Copy 保持用户页有效；U25 将复制扩为带源、目标 pitch 的二维行数据。每行只搬运 `width_bytes`，接受前完整核算首字节偏移、末行跨度与整数溢出，padding 不得被写入。请求进入 Stream FIFO 后，Pin、BO 和 Context 引用持续到所有行及设备分段安全终结。

本章 op46 `TuCopy2DAsync` 接收 104 字节私有请求，分别验证二维 pitch、方向、边界与异步寿命。共享文件中的 D2D、Pool 和双引擎分支由各自后续 `TU_UNIT` 启用。`tests/user/u25.c` 发起实际请求，`tests/units/u25.c` 提供受信边界输入；下文沿相同对象与票据解释两条路径。

## 源码文件与输入边界

CopyJob 持有形状、行列进度与租约；Stream 只决定 FIFO 先后；Pin 将用户虚址跨度对应到固定物理页。下面链接到当前完整实现，页面代码按函数定位。

- `kernel/copy.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/copy.c>`
- `kernel/copy.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/copy.h>`
- `kernel/stream.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/stream.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`
- `kernel/pin.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/pin.c>`

输入请求整 104 字节只需用户页可读，但 D2H 目标 Pin 必须声明可写。Pin 固定页的物理寿命与 DMA 权限，不锁住 CPU 数据；调用方在异步结束前不得改 H2D 源或提前读取 D2H 目标。

## 接受前验证行形状和资源

先计算首偏移到最后一行有效字节的完整跨度，再取得 Pin 与 BO backing。只检查第一行会让末行越界，先入队再检查则会破坏接受序号和引用配对。

### 复制作业准备形状

`kernel/copy.c` 的 `tu_copy_job_prepare_shape` 校验宽高、pitch 和末行跨度的溢出；形状不合法时不借 Pin 或 BO。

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

请求须有非零宽、高，两个 pitch 不小于有效宽度，方向和 reserved 在私有合同内。以 `height-1` 计算最后一行之前的跨度，并分别检查乘法和加法溢出。检查失败不获取任何对象，也不产生可轮询 Job。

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

形状通过后取得同 owner 的 Context，再按方向取得 READ 或 WRITE Pin 与 BO 完整跨度租约。全跨度包括行间 padding，边界须覆盖最后一行。Job 槽不足时按逆序退回引用，不推进 Stream 尾序。成功保存偏移、宽高、pitch、设备和 epoch，产生代际句柄。Job 仍是 PREPARED，未提交 DMA。后继 D2D 与 Pool 条件分支不属于 U25。

### 复制作业准备二维

`kernel/copy.c` 的 `tu_copy_job_prepare_2d` 保留二维宽高与 pitch 并复用形状检查，成功仅交付待入队的 Job 句柄。

```c
int tu_copy_job_prepare_2d(TuTask *owner, const TuCopy2DAsync *request,
                           u64 *handle, u32 *device)
{
    return tu_copy_job_prepare_shape(owner, request, handle, device);
}
```

二维受信入口复用统一形状准备函数，仍保持本章独立的宽高和 pitch。它返回 Job 句柄与设备，让 Stream 负责是否有接受容量。准备成功不等于数据已移动；后续入队失败要取消 PREPARED Job 以退引用。

### 复制二维异步请求

`kernel/uapi.c` 的 `tu_copy_2d_async_request` 先按 104 字节结构与可读用户页复制请求，再交给受信 Stream 入口。

```c
static TuS64 tu_copy_2d_async_request(TuTask *task, u64 address)
{
    TuCopy2DAsync request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.reserved || request.direction > TU_BO_COPY_D2H)
        return TU_UAPI_INVALID;
    return tu_stream_copy_2d_async(task, &request);
}
```

UAPI 先按确切结构长度和用户页读取许可复制 104 字节请求，再调用受信 Stream 入口。输出字段不是此 op 的一部分，不要求整页可写。无效 header 或跨页不可读请求在 Job 准备前被拒绝。

## Stream 接受与逐段提交

FIFO 接受建立同 Stream 的先后关系，但真实 DMA 可能被前驱作业或物理 Ring 容量阻塞。CopyJob 只提交当前行中能覆盖的连续 Pin 段，不能一次假定跨页 GPA 连续。

### 流复制请求接纳

`kernel/stream.c` 的 `tu_stream_copy_accept` 核 Task、Context 和 FIFO 容量，入队失败时取消已准备的 CopyJob 并退引用。

```c
static int tu_stream_copy_accept(TuTask *owner, u64 context, u64 handle,
                                  const TuCopyAsync *linear,
                                  const TuCopy2DAsync *rectangle
#if TU_UNIT >= 26
                                  , const TuCopyD2DAsync *device_copy
#endif
                                  )
{
    TuStream *stream;
    TuStreamCard *card;
    u64 job;
    u32 device;
    u32 index;
    int status;

#if TU_UNIT >= 26
    if ((!!linear + !!rectangle + !!device_copy) != 1)
#else
    if ((!linear && !rectangle) || (linear && rectangle))
#endif
        return TU_UAPI_INVALID;
    stream = tu_stream_owned(owner, handle);
    if (!stream || stream->context_handle != context)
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
#if TU_UNIT >= 26
    status = device_copy ? tu_copy_job_prepare_d2d(owner, device_copy,
                                                    &job, &device) :
             rectangle ? tu_copy_job_prepare_2d(owner, rectangle,
                                                 &job, &device) :
                         tu_copy_job_prepare(owner, linear, &job, &device);
#elif TU_UNIT >= 25
    status = rectangle ? tu_copy_job_prepare_2d(owner, rectangle,
                                                &job, &device) :
                         tu_copy_job_prepare(owner, linear, &job, &device);
#else
    status = tu_copy_job_prepare(owner, linear, &job, &device);
#endif
    if (status != TU_UAPI_OK)
        return status;
    if (device != stream->device) {
        tu_copy_job_cancel(job);
        return TU_UAPI_STALE;
    }
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    stream->fifo[index] = (TuStreamEntry){job, ++stream->accepted_tail,
                                         ++card->next_order, NULL,
                                         TU_STREAM_ENTRY_COPY};
    ++stream->count;
    return TU_UAPI_OK;
}
```

接受入口先核 Stream 与请求 Context 同属该 Task，再调用 Job 准备取得引用。FIFO 满或关闭时不能留下一个脱离队列的 PREPARED Job；接受成功才增加软件尾序。后继阶段的整体 Context closing 检查不改变 U25 原先顺序。

### 流复制二维异步

`kernel/stream.c` 的 `tu_stream_copy_2d_async` 将原始二维形状交给共用接纳逻辑，返回 OK 只说明 FIFO 已接受。

```c
int tu_stream_copy_2d_async(TuTask *owner, const TuCopy2DAsync *request)
{
    if (!request)
        return TU_UAPI_INVALID;
    return tu_stream_copy_accept(owner, request->context, request->stream,
                                  NULL, request
#if TU_UNIT >= 26
                                  , NULL
#endif
                                  );
}
```

此薄入口把 104 字节形状请求交给共用 Stream 接受逻辑。复制方向、宽高和 pitch 在此前 UAPI 复制后保持不变，不由 Stream 重写为线性拷贝。返回 OK 只表示 Job 被接受，仍须 Sync/Event 判终态。

### 下一复制分段提交

`kernel/copy.c` 的 `tu_copy_job_submit_next` 以 row、column 和各自 pitch 计算 Host/BO 偏移，再限制本次 DMA 不越过页边界。

```c
static int tu_copy_job_submit_next(TuCopyJob *job)
{
    TuContext *current;
    u64 gpa;
    u32 chunk;
    int status;

    status = tu_context_acquire(job->owner, job->context_handle, &current);
    if (status != TU_UAPI_OK)
        return status == TU_UAPI_NOT_READY ? TU_UAPI_EXECUTION : status;
    if (current != job->context ||
        tu_context_resource_epoch(current) != job->resource_epoch)
        status = TU_UAPI_STALE;
    tu_context_put(current);
    if (status != TU_UAPI_OK)
        return status;
#if TU_UNIT >= 26
    if (job->device_copy) {
        u64 source = job->source.address + job->copied;
        u64 destination = job->destination.address + job->copied;
        u64 left = job->width_bytes - job->copied;
        u64 src_page = TU_GPUVA_GRANULARITY -
                       (source & (TU_GPUVA_GRANULARITY - 1U));
        u64 dst_page = TU_GPUVA_GRANULARITY -
                       (destination & (TU_GPUVA_GRANULARITY - 1U));
        u32 bytes = left < TU_DMA_PAGE_BYTES ? (u32)left :
                    TU_DMA_PAGE_BYTES;

        if (bytes > src_page)
            bytes = (u32)src_page;
        if (bytes > dst_page)
            bytes = (u32)dst_page;
        status = tu_bo_copy_submit_d2d(&job->source.lease,
                                         &job->destination.lease,
                                         source, destination, bytes,
                                         tu_context_slot(job->context),
                                         &job->segment);
        if (status == TU_UAPI_OK)
            job->segment_bytes = bytes;
        return status;
    }
#endif
    status = tu_pin_segment(job->pin,
                             job->pin_offset + job->row * job->host_pitch +
                             job->column,
                             job->width_bytes - job->column, &gpa, &chunk);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_copy_submit(&job->lease,
                               job->row * job->bo_pitch + job->column,
                               gpa, chunk,
                               job->direction == TU_BO_COPY_D2H,
                               &job->segment);
    if (status == TU_UAPI_OK)
        job->segment_bytes = chunk;
    return status;
}
```

每次先核 Context identity 与 epoch，避免旧 Job 在新对象上继续提交。Host 路径按 `host_offset + row*host_pitch + column` 取得 Pin 当前 GPA 片段。BO 侧按自身 pitch 定位同一有效列。DMA 只覆盖当前宽度剩余字节和真实物理连续段。已接受段保存字节数供终态推进，未接受时不能越过 padding。后继 D2D 分支不属于 U25 Host Pin 路径。

### 复制作业启动

`kernel/copy.c` 的 `tu_copy_job_start` 从 PREPARED 提交首段，设备受理后才置 RUNNING；提交失败保存终态错误。

```c
int tu_copy_job_start(u64 handle)
{
    TuCopyJob *job = tu_copy_job_get(handle);
    int status;

    if (!job || job->state != TU_COPY_PREPARED)
        return TU_UAPI_STALE;
    status = tu_copy_job_submit_next(job);
    if (status == TU_UAPI_OK)
        job->state = TU_COPY_RUNNING;
#if TU_UNIT >= 27
    else if (status == TU_UAPI_BUSY)
        return TU_UAPI_BUSY; /* Accepted Job keeps all refs and FIFO order. */
#endif
    else {
        job->result = status;
        job->state = TU_COPY_TERMINAL; /* No descriptor was accepted. */
    }
    return TU_UAPI_OK;
}
```

启动把 PREPARED Job 的首段提交给设备，接纳成功才变 RUNNING。提交前失败转入终态并保存错误，首段完成计数保持零。U25 按当前单引擎窗口收口；后续双引擎阶段在容量 BUSY 时保留 Job 引用以待重试。

## 分段退休、取消与寿命

每个已发布段要等设备真实终态，成功才推进列位置；列到宽度边界才转下一行。错误的首个段不能被后续段的成功掩盖，未证明静止时必须留住资源。

### 复制作业轮询

`kernel/copy.c` 的 `tu_copy_job_poll` 等当前段设备票据到终态后才推进有效字节，未静止时继续持有 Job、Pin 和 BO。

同一函数，第 1/2 段。

```c
int tu_copy_job_poll(u64 handle)
{
    TuCopyJob *job = tu_copy_job_get(handle);
    int status;

    if (!job)
        return TU_UAPI_STALE;
    if (job->state == TU_COPY_TERMINAL)
        return job->result;
    if (job->state != TU_COPY_RUNNING)
        return TU_UAPI_INVALID;
#if TU_UNIT >= 27
    if (!job->segment.submitted) {
        status = tu_copy_job_submit_next(job);
        if (status == TU_UAPI_OK || status == TU_UAPI_BUSY)
            return TU_UAPI_NOT_READY;
        if (job->device_copy)
            tu_gpu_vm_copy_poison(job->context);
        job->result = status;
        job->state = TU_COPY_TERMINAL;
        return status;
    }
    status = tu_ring_poll_engine(job->segment.ring,
                                 &job->segment.engine_ticket);
#else
    if (!job->segment.submitted)
        return TU_UAPI_INVALID;
    status = tu_ring_poll(job->segment.ring, job->segment.seqno);
#endif
    if (status == TU_UAPI_NOT_READY)
        return status;
    if (status != TU_UAPI_OK && status != TU_UAPI_EXECUTION &&
        status != TU_UAPI_STALE)
        return TU_UAPI_NOT_READY; /* Unknown quiet retains every owner. */
    job->segment.quiet = true; /* Poll terminal implies device quiet. */
    job->segment.submitted = false; /* Whole Job still owns the BO lease. */
#if TU_UNIT >= 26
    if (job->device_copy) {
        if (status == TU_UAPI_OK) {
            job->copied += job->segment_bytes;
            if (job->copied < job->width_bytes) {
                status = tu_copy_job_submit_next(job);
                if (status == TU_UAPI_OK)
                    return TU_UAPI_NOT_READY;
#if TU_UNIT >= 27
                if (status == TU_UAPI_BUSY)
                    return TU_UAPI_NOT_READY;
#endif
            }
        }
        if (status != TU_UAPI_OK)
            tu_gpu_vm_copy_poison(job->context);
        job->result = status;
        job->state = TU_COPY_TERMINAL;
        return status;
    }
#endif
    if (status == TU_UAPI_OK) {
        job->column += job->segment_bytes;
        if (job->column == job->width_bytes) {
```

轮询当前段的设备票据，尚未就绪时保留 Job、Pin 和 BO。只有终态才记下该段静止并允许推进有效字节，未知静止错误不能当作可回收状态。后继双引擎票据分支受 `TU_UNIT>=27` 保护。

同一函数，第 2/2 段。

```c
            job->column = 0;
            ++job->row;
        }
        if (job->row < job->height) {
            status = tu_copy_job_submit_next(job);
            if (status == TU_UAPI_OK)
                return TU_UAPI_NOT_READY;
#if TU_UNIT >= 27
            if (status == TU_UAPI_BUSY)
                return TU_UAPI_NOT_READY;
#endif
        }
    }
    job->result = status;
    job->state = TU_COPY_TERMINAL;
    return status;
}
```

成功段把 column 加上实搬字节，到 `width_bytes` 才归零并增加 row。未到最后一行就按各自 pitch 寻找下一段；行间空隙从不作为有效数据提交。错误使 Job 进入 TERMINAL，并保留最先真实失败的结果。

### 复制作业回收

`kernel/copy.c` 的 `tu_copy_job_reap` 只处理 TERMINAL Job，交付结果并配对释放 Pin、BO 与 Context 引用。

```c
int tu_copy_job_reap(u64 handle, int *result)
{
    TuCopyJob *job = tu_copy_job_get(handle);

    if (!job || !result || job->state != TU_COPY_TERMINAL)
        return TU_UAPI_INVALID;
    *result = job->result;
    tu_copy_job_release(job);
    return TU_UAPI_OK;
}
```

只有 TERMINAL Job 才能读出最终状态并释放 Pin、BO 与 Context 引用。软件 Query 见到设备静止不意味着资源已由另一处自动回收。重复 reap 通过失效句柄拒绝，避免二次 put。

### 复制作业取消

`kernel/copy.c` 的 `tu_copy_job_cancel` 仅撤销 PREPARED Job 的资源，RUNNING 状态还需经过真实 poll/reap。

```c
int tu_copy_job_cancel(u64 handle)
{
    TuCopyJob *job = tu_copy_job_get(handle);

    if (!job)
        return TU_UAPI_STALE;
    if (job->state != TU_COPY_PREPARED)
        return TU_UAPI_BUSY;
    tu_copy_job_release(job);
    return TU_UAPI_OK;
}
```

取消只适用于尚未开始的 PREPARED Job，此时尚无设备段需要等待。RUNNING Job 仍持租约，返回 BUSY 而不是早退 Pin 页。真正活动工作必须走 poll/reap 终态。

### 流取消条目

`kernel/stream.c` 的 `tu_stream_cancel_entry` 按队列项种类归还软件引用，已启动的 Copy 留在活动槽等待完成。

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

队列取消按入口种类调用 Job 的可取消路径并归还软件引用。已启动 Copy 仍在活动槽，不会被清尾动作转为已完成。后继 FREE token 的取消逻辑独立，不可拿它解释 U25。

## 双 Task 与完整数值边界

真正的用户路径要证明 H2D、D2H 各行有效字节正确，两个 pitch 的 padding 与前后 guard 原值不变。非连续 GPA 必须由 Pin 分段处理，不能在测试中拿 CPU memcpy 替设备做载荷。

### 任务释放

`kernel/task.c` 的 `tu_task_release` 先收口已接受的异步复制；Pin、BO 或 Context 仍被借用时不能归还 Task 页。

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

Task 退出先让已接受的异步 Job 和 Stream 走到可安全清理状态。仍有 Pin、BO 或 Context 引用时不能先归还用户页，故障后的未知静止尤其如此。后继 Pool 分支受版本门控。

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

对象依赖退出之后再检查每页 pin 引用，并归还用户 ELF、栈及页表页。用户主动 yield 不取消 DMA，也不锁住其 CPU 源缓冲；同步前修改源是调用者的竞态。两真实 Task 的退出码和资源基线应分别核验。

### 流同步

`kernel/stream.c` 的 `tu_stream_sync` 以调用时接受尾序为目标推进 Copy 直至最后一段终结，并把 Job 错误传回用户。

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

Sync 以调用时的已接受尾序为目标推进当前 Stream，等最后一段 Copy 真正结束。返回错误必须体现发生故障的 Job，不可因 FIFO 看似空闲而报成功。只有完成后用户才可安全读 D2H 目标并检查 guard。

## 验证边界与复现

固定形状 4109×3 使用不等的源、BO pitch 和首偏移，另有 73×5 小形状；应逐行比较有效载荷，并逐字核对所有 padding/guard。受信非连续 GPA 片段证明 DMA 逐页走 Pin；拒绝无效方向、reserved、溢出、只读输出和 foreign/旧代身份时，接受尾序与设备 tail 不得变化。

四条命令分别运行 reference 和自行实现的 development。当前页只含关键完整函数，不能交给历史整文件重放器自动生成当前 development 树；完整文件下载和清单给出核对路径。旧冻结日志不自动证明此聚焦版已实跑，BUILD 也不能替代实际单卡与六卡运行。

```sh
make -C examples/tutorial run UNIT=25 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=25 PROFILE=reference DEVICES=6
make -C examples/tutorial run UNIT=25 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=25 PROFILE=development DEVICES=6
```

源与目标 pitch 分别决定下一行地址，真实 Copy 仍按设备接受的物理段退休；用户缓冲区的并发 CPU 修改不由 Pin lease 自动串行化。每行的有效字节、padding 守卫和总范围在接受时核对，任何分段失败保留已完成前缀并按原引用寿命清理。[U26](26-device-to-device-copy.md) 把两端都改为同一卡的 GPUVA，由设备各自翻译源和目的。
