# 第35章：二维Pitch异步复制实现

配套程序：U34；运行时使用 `UNIT=34`。

[U33](../part-06-asynchronous-runtime/34-host-pinning.md) 已让 Pin lease 随异步 Host Copy 保持用户页有效；U34 将复制扩为带源、目标 pitch 的二维行数据。每行只搬运 `width_bytes`，接受前完整核算首字节偏移、末行跨度与整数溢出，padding 不得被写入。请求进入 Stream FIFO 后，Pin、BO 和 Context 引用持续到所有行及设备分段安全终结。

op46 `TuCopy2DAsync` 接收 104 字节私有请求；`tests/user/u34.c` 发起实际请求，`tests/units/u34.c` 提供受信边界输入。Pool/FREE 已在前驱 U17/U18 接入，D2D 与双引擎分别由后续 U35/U36 接入；当前源码按 `TU_HAS_UNIT_xx` 能力门控，下文带旧 `TU_UNIT` 的示意片段不能用作现行编译条件。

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
#if TU_HAS_UNIT_18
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

形状通过后取得同 owner 的 Context，再按方向取得 READ 或 WRITE Pin 与 BO 完整跨度租约。全跨度包括行间 padding，边界须覆盖最后一行。Job 槽不足时按逆序退回引用，不推进 Stream 尾序。成功保存偏移、宽高、pitch、设备和 epoch，产生代际句柄。Job 仍是 PREPARED，未提交 DMA。后继 U35 的 D2D 分支不属于 U34；Pool 活块检查则来自前驱 U17。

```c
int tu_copy_job_prepare_2d(TuTask *owner, const TuCopy2DAsync *request,
                           u64 *handle, u32 *device)
{
    return tu_copy_job_prepare_shape(owner, request, handle, device);
}
```

二维受信入口复用统一形状准备函数，仍保持本章独立的宽高和 pitch。它返回 Job 句柄与设备，让 Stream 负责是否有接受容量。准备成功不等于数据已移动；后续入队失败要取消 PREPARED Job 以退引用。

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

```c
static int tu_stream_copy_accept(TuTask *owner, u64 context, u64 handle,
                                  const TuCopyAsync *linear,
                                  const TuCopy2DAsync *rectangle
#if TU_HAS_UNIT_35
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

#if TU_HAS_UNIT_35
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
#if TU_HAS_UNIT_35
    status = device_copy ? tu_copy_job_prepare_d2d(owner, device_copy,
                                                    &job, &device) :
             rectangle ? tu_copy_job_prepare_2d(owner, rectangle,
                                                 &job, &device) :
                         tu_copy_job_prepare(owner, linear, &job, &device);
#elif TU_HAS_UNIT_34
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

接受入口先核 Stream 与请求 Context 同属该 Task，再调用 Job 准备取得引用。FIFO 满或关闭时不能留下一个脱离队列的 PREPARED Job；接受成功才增加软件尾序。后继阶段的整体 Context closing 检查不改变 U34 原先顺序。

```c
int tu_stream_copy_2d_async(TuTask *owner, const TuCopy2DAsync *request)
{
    if (!request)
        return TU_UAPI_INVALID;
    return tu_stream_copy_accept(owner, request->context, request->stream,
                                  NULL, request
#if TU_HAS_UNIT_35
                                  , NULL
#endif
                                  );
}
```

此薄入口把 104 字节形状请求交给共用 Stream 接受逻辑。复制方向、宽高和 pitch 在此前 UAPI 复制后保持不变，不由 Stream 重写为线性拷贝。返回 OK 只表示 Job 被接受，仍须 Sync/Event 判终态。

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
#if TU_HAS_UNIT_35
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

每次先核 Context identity 与 epoch，避免旧 Job 在新对象上继续提交。Host 路径按 `host_offset + row*host_pitch + column` 取得 Pin 当前 GPA 片段。BO 侧按自身 pitch 定位同一有效列。DMA 只覆盖当前宽度剩余字节和真实物理连续段。已接受段保存字节数供终态推进，未接受时不能越过 padding。后继 D2D 分支不属于 U34 Host Pin 路径。

逐段 `submit_next` 和 Job 首段启动沿用 [U33](../part-06-asynchronous-runtime/34-host-pinning.md) 的 CopyJob 状态机。U34 的新增参数是两端各自的 pitch 与行数：每段同时受当前行剩余有效字节、页边界和 DMA 上限约束，padding 不能作为有效数据搬运。

## 分段退休、取消与寿命

每个已发布段要等设备真实终态，成功才推进列位置；列到宽度边界才转下一行。错误的首个段不能被后续段的成功掩盖，未证明静止时必须留住资源。

### 复制作业轮询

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
#if TU_HAS_UNIT_36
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
#if TU_HAS_UNIT_35
    if (job->device_copy) {
        if (status == TU_UAPI_OK) {
            job->copied += job->segment_bytes;
            if (job->copied < job->width_bytes) {
                status = tu_copy_job_submit_next(job);
                if (status == TU_UAPI_OK)
                    return TU_UAPI_NOT_READY;
#if TU_HAS_UNIT_36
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

轮询当前段的设备票据，尚未就绪时保留 Job、Pin 和 BO。只有终态才记下该段静止并允许推进有效字节，未知静止错误不能当作可回收状态。后继双引擎票据分支受 `TU_HAS_UNIT_36` 保护。

```c
            job->column = 0;
            ++job->row;
        }
        if (job->row < job->height) {
            status = tu_copy_job_submit_next(job);
            if (status == TU_UAPI_OK)
                return TU_UAPI_NOT_READY;
#if TU_HAS_UNIT_36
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

整项 `reap` 与取消按 [U33](../part-06-asynchronous-runtime/34-host-pinning.md) 配对归还 Pin、BO 和 Context 引用，不能因某一行结束就提前释放下一行仍需的资源。错误仅保证已退休的物理前缀可观察，未完成行不能标成成功。下段保留旧排序时期的取消结构示意；其中的 `TU_UNIT` 条件不是当前源码的能力门控。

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

队列取消按入口种类调用 Job 的可取消路径并归还软件引用。已启动 Copy 仍在活动槽，不会被清尾动作转为已完成。前驱 U18 的 FREE token 取消有独立寿命条件，不可拿它解释 U34 的 Copy 终态。

## 双 Task 与完整数值边界

真正的用户路径要证明 H2D、D2H 各行有效字节正确，两个 pitch 的 padding 与前后 guard 原值不变。非连续 GPA 必须由 Pin 分段处理，不能在测试中拿 CPU memcpy 替设备做载荷。

Task 退出与 Stream Sync 分别沿用 [U25](../part-05-vm-context-management/26-vm-bind-transactions.md)、[U30](../part-06-asynchronous-runtime/31-streams.md) 的收口次序。两 Task 各自的用户页须等本作业最后一段真实终结才可回收；同步等待捕获的本流尾序并传回失败状态。

## 验证边界与复现

固定形状 4109×3 使用不等的源、BO pitch 和首偏移，另有 73×5 小形状；应逐行比较有效载荷，并逐字核对所有 padding/guard。受信非连续 GPA 片段证明 DMA 逐页走 Pin；拒绝无效方向、reserved、溢出、只读输出和 foreign/旧代身份时，接受尾序与设备 tail 不得变化。

以下命令分别运行 reference 与自行实现的 development，单卡和六卡都须核对数值与守卫。

```sh
make -C examples/tutorial run UNIT=34 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=34 PROFILE=development DEVICES=6
```

源与目标 pitch 分别决定下一行地址，真实 Copy 仍按设备接受的物理段退休；用户缓冲区的并发 CPU 修改不由 Pin lease 自动串行化。每行的有效字节、padding 守卫和总范围在接受时核对，任何分段失败保留已完成前缀并按原引用寿命清理。[U35](36-device-to-device-copy.md) 把两端都改为同一卡的 GPUVA，由设备各自翻译源和目的。

## 本章可重放的完整文件增量

本章在 U33 线性 Copy 基础上加入 pitch 与二维边界检查；只替换真实变化的累计文件，不用旧顺序片段覆盖 Managed 或 FREE。

- {download}`kernel/copy.c <../../examples/tutorial/chapter_sources/u34/kernel/copy.c>`（替换）。
<!-- tu-source-file unit=34 path=kernel/copy.c source=examples/tutorial/chapter_sources/u34/kernel/copy.c mode=replace -->

- {download}`kernel/copy.h <../../examples/tutorial/chapter_sources/u34/kernel/copy.h>`（替换）。
<!-- tu-source-file unit=34 path=kernel/copy.h source=examples/tutorial/chapter_sources/u34/kernel/copy.h mode=replace -->

- {download}`kernel/stream.c <../../examples/tutorial/chapter_sources/u34/kernel/stream.c>`（替换）。
<!-- tu-source-file unit=34 path=kernel/stream.c source=examples/tutorial/chapter_sources/u34/kernel/stream.c mode=replace -->

- {download}`kernel/stream.h <../../examples/tutorial/chapter_sources/u34/kernel/stream.h>`（替换）。
<!-- tu-source-file unit=34 path=kernel/stream.h source=examples/tutorial/chapter_sources/u34/kernel/stream.h mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u34/kernel/task.c>`（替换）。
<!-- tu-source-file unit=34 path=kernel/task.c source=examples/tutorial/chapter_sources/u34/kernel/task.c mode=replace -->

- {download}`kernel/uapi.c <../../examples/tutorial/chapter_sources/u34/kernel/uapi.c>`（替换）。
<!-- tu-source-file unit=34 path=kernel/uapi.c source=examples/tutorial/chapter_sources/u34/kernel/uapi.c mode=replace -->
