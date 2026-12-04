# 第34章：Host Pin与异步DMA实现

配套程序：U33；运行时使用 `UNIT=33`。

[U32](33-resource-lifetimes.md) 已要求在途作业 quiet 后才归还其引用；U33 将同一规则用于真实 U 态页和异步 Host Copy。Pin 注册先验证 owner、页范围与读写权限，生成受限 lease，再把用户页解析为设备可搬运的 guest 物理段。`pin.h/.c` 与 HostCopy 路径持有这些页到 Copy 完成或取消安全收口，不能让 Task 退出或 Unpin 提前回收。

## 注册 USER 页

当前完整源码：{download}`pin.h <../../examples/tutorial/reference/kernel/pin.h>`、{download}`pin.c <../../examples/tutorial/reference/kernel/pin.c>`。本章 Pin 绑定 RVOS Task 的 USER 页、逐页 GPA 与在途 DMA 引用，按 owner 退出和设备 quiet 回收。

```c
#ifndef RVOS_TUTORIAL_PIN_H
#define RVOS_TUTORIAL_PIN_H

#include "task.h"

#define TU_PIN_CAPACITY 16U
#define TU_PIN_PAGE_LIMIT 32U

typedef struct TuHostPin TuHostPin;

int tu_pin_register(TuTask *owner, u64 user_va, u64 bytes,
                    u32 access, u64 *handle);
int tu_pin_unregister(TuTask *owner, u64 handle);
int tu_pin_acquire(TuTask *owner, u64 handle, u64 offset, u64 bytes,
                   u32 required_access, TuHostPin **out);
void tu_pin_put(TuHostPin *pin);
int tu_pin_segment(TuHostPin *pin, u64 offset, u64 remaining,
                   u64 *gpa, u32 *chunk);
int tu_pin_drop_owner(TuTask *owner);

#endif
```

Pin 接口把注册、注销、借用和逐页分段拆成受信动作。句柄编码槽位与代际，lookup 再核对 Task owner；注册时的 GPA 由内核验证用户映射后逐页取得。Task 退出回收已无作业引用的 Pin，在途引用则等 DMA 静止后释放。

```c
static TuHostPin *tu_pin_owned(TuTask *owner, u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuHostPin *pin;

    if (!owner || !slot || slot > TU_PIN_CAPACITY || !generation)
        return NULL;
    pin = &tu_pins[slot - 1U];
    if (!pin->active || pin->generation != generation ||
        pin->owner_slot != owner->slot ||
        pin->owner_generation != owner->generation)
        return NULL;
    return pin;
}

```

句柄查找核对槽号、generation 与 owner tuple。旧 Task 的同数值 handle 不会命中新的 Pin。这个函数只给出受信内核指针，不增加作业 uses。

```c
static void tu_pin_dispose(TuHostPin *pin)
{
    TuTask *owner = pin->owner;

    for (u32 i = 0; i < pin->page_count; ++i) {
        u32 index = pin->page_indices[i];

        if (index >= owner->page_count || !owner->pin_refs[index])
            panic("tutorial host pin reference underflow");
        --owner->pin_refs[index];
    }
    pin->owner = NULL;
    pin->active = false;
}

```

dispose 对每个实际 Task USER 页索引递减 pin_refs。计数下溢直接 panic，不能继续释放物理页。最后才把注册槽标记为空闲。

```c
int tu_pin_register(TuTask *owner, u64 user_va, u64 bytes,
                    u32 access, u64 *handle)
{
    TuHostPin *pin = NULL;
    u64 first, end;
    u64 pages;
    u32 count;

    if (!owner || !handle || !bytes || user_va >= MAXVA ||
        bytes > MAXVA - user_va ||
        (access != TU_HOST_ACCESS_READ &&
         access != (TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE)))
        return TU_UAPI_INVALID;
    *handle = 0;
    first = PGROUNDDOWN(user_va);
    end = PGROUNDDOWN(user_va + bytes - 1U);
    pages = (end - first) / PAGE_SIZE + 1U;
    if (pages > TU_PIN_PAGE_LIMIT)
        return TU_UAPI_INVALID;
    count = (u32)pages;
    for (u32 i = 0; i < TU_PIN_CAPACITY; ++i) {
        TuHostPin *other = &tu_pins[i];

        if (other->active && other->owner_slot == owner->slot &&
            other->owner_generation == owner->generation &&
            user_va < other->user_va + other->bytes &&
            other->user_va < user_va + bytes)
            return TU_UAPI_BUSY;
        if (!pin && !other->active && other->generation != ~0U)
            pin = other;
    }
    if (!pin)
        return TU_UAPI_NO_MEMORY;
    for (u32 i = 0; i < count; ++i) {
        u64 physical;
        u32 index;
        u8 flags = access & TU_HOST_ACCESS_WRITE ? PTE_W : PTE_R;
```

注册先检查 VA 跨度、访问位以及最多覆盖的 4KiB 页数。对每个叶 PTE 要求真实 USER 权限，且物理页必须属于同一 Task。此时只是预检，不发布半注册句柄。

```c

        if (tu_user_resolve_page(&owner->user_table,
                                  first + (u64)i * PAGE_SIZE,
                                  flags, &physical) != 0)
            return TU_UAPI_FAULT;
        for (index = 0; index < owner->page_count; ++index)
            if (owner->pages[index].phys_addr == physical &&
                owner->page_kind[index] == TU_PAGE_USER)
                break;
        if (index == owner->page_count)
            return TU_UAPI_FAULT;
        u32 same_page = 1U;

        for (u32 prior = 0; prior < i; ++prior)
            if (pin->page_indices[prior] == index)
                ++same_page;
        if (owner->pin_refs[index] > ~0U - same_page)
            return TU_UAPI_NO_MEMORY;
        pin->physical_pages[i] = physical;
        pin->page_indices[i] = index;
    }
    for (u32 i = 0; i < count; ++i)
        ++owner->pin_refs[pin->page_indices[i]];
    pin->generation++;
    pin->owner = owner;
    pin->owner_slot = owner->slot;
    pin->owner_generation = owner->generation;
    pin->user_va = user_va;
    pin->bytes = bytes;
    pin->page_count = count;
    pin->access = access;
    pin->uses = 0;
    pin->active = true;
    *handle = ((u64)pin->generation << 32) |
              (u32)(pin - tu_pins + 1U);
    return TU_UAPI_OK;
}

```

每个物理页的引用上界都检查后，才成组增加 pin_refs 并写出新代际句柄。两个不重叠 UVA 范围可以落到同一 owned GPA，但各自增加引用。任何预检失败都不留下部分已固定页面。

```c
int tu_pin_unregister(TuTask *owner, u64 handle)
{
    TuHostPin *pin = tu_pin_owned(owner, handle);

    if (!pin)
        return TU_UAPI_STALE;
    if (pin->uses)
        return TU_UAPI_BUSY;
    tu_pin_dispose(pin);
    return TU_UAPI_OK;
}

```

注销只接受原 owner 的当前代际句柄。仍被 CopyJob 使用时返回 BUSY，而不是强行归还页引用。uses 为零才调用实际 dispose。

```c
int tu_pin_acquire(TuTask *owner, u64 handle, u64 offset, u64 bytes,
                   u32 required_access, TuHostPin **out)
{
    TuHostPin *pin = tu_pin_owned(owner, handle);

    if (!out || !bytes || (required_access != TU_HOST_ACCESS_READ &&
                           required_access != TU_HOST_ACCESS_WRITE))
        return TU_UAPI_INVALID;
    *out = NULL;
    if (!pin)
        return TU_UAPI_STALE;
    if ((pin->access & required_access) != required_access ||
        offset > pin->bytes || bytes > pin->bytes - offset)
        return TU_UAPI_INVALID;
    if (pin->uses == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++pin->uses;
    *out = pin;
    return TU_UAPI_OK;
}

```

借用检查整个 offset+bytes 位于注册范围内，并匹配 H2D 所需 READ 或 D2H 所需 WRITE。只有全部条件通过才增加 uses。只读 Pin 不会因输出方向而被静默升级为可写。

```c
void tu_pin_put(TuHostPin *pin)
{
    if (!pin || !pin->active || !pin->uses)
        panic("tutorial host pin use underflow");
    --pin->uses;
}

```

put 与每一次成功的 acquire 配对，不能重复调用。引用不足时 panic 保留诊断，而不是绕过错误继续销毁注册。最终 Job 退役才会触发这一动作。

```c
int tu_pin_segment(TuHostPin *pin, u64 offset, u64 remaining,
                   u64 *gpa, u32 *chunk)
{
    u64 position;
    u32 index;
    u32 in_page;

    if (!pin || !pin->active || !pin->uses || !gpa || !chunk ||
        !remaining || offset >= pin->bytes || remaining > pin->bytes - offset)
        return TU_UAPI_INVALID;
    position = (pin->user_va & (PAGE_SIZE - 1U)) + offset;
    index = (u32)(position / PAGE_SIZE);
    in_page = (u32)(position & (PAGE_SIZE - 1U));
    if (index >= pin->page_count)
        return TU_UAPI_EXECUTION;
    *gpa = pin->physical_pages[index] + in_page;
    *chunk = remaining < PAGE_SIZE - in_page ?
             (u32)remaining : (u32)(PAGE_SIZE - in_page);
    return TU_UAPI_OK;
}

```

segment 根据注册时冻结的逐页 GPA 表计算当前 host offset。返回的 chunk 限于当前物理页，连续 UVA 不代表连续 GPA。后续 BO submit 还要核一次 DMA 命令跨度。

```c
int tu_pin_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_PIN_CAPACITY; ++i)
        if (tu_pins[i].active && tu_pins[i].owner_slot == owner->slot &&
            tu_pins[i].owner_generation == owner->generation &&
            tu_pins[i].uses)
            return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_PIN_CAPACITY; ++i)
        if (tu_pins[i].active && tu_pins[i].owner_slot == owner->slot &&
            tu_pins[i].owner_generation == owner->generation)
            tu_pin_dispose(&tu_pins[i]);
    return TU_UAPI_OK;
}
```

Task 退出先拒绝仍被 Job 持有的注册，再逐个释放闲置 Pin。所有权同时匹配 slot 和 generation。此时 Task 页面才能通过最后的 pin_refs 检查。

## 统一页表权限

当前完整源码：{download}`usercopy.c <../../examples/tutorial/reference/kernel/usercopy.c>`。

用户页的 Sv39 查找与读写许可由 [U12](../part-03-user-address-objects/13-user-gpu-uapi.md) 的用户页检查、copy helper 承担。U33 只新增 `tu_user_resolve_page` 把已校验的用户地址落实到当前 Task 的物理页，再由 PinRecord 固定整段页集；失败必须归还已经取得的 pin 引用。

```c
int tu_user_resolve_page(PageTable *table, u64 address, u8 flags,
                         u64 *physical_page)
{
    if (!table || !physical_page || address >= MAXVA ||
        (flags & ~(PTE_R | PTE_W)))
        return -1;
    return tu_user_page(table, address, flags, physical_page);
}
#endif
```

U33 提供薄的页解析入口供 Pin 注册复用。它先校验 flags 和 MAXVA，再调用同一 PTE 逻辑。没有另一份独立的 walk 实现需要保持同步。

`tu_user_check`、`tu_user_copy_checked` 与双向用户缓冲区复制继续沿用 [U12](../part-03-user-address-objects/13-user-gpu-uapi.md) 的权限和跨页规则。Pin 不授予额外写权限：H2D 读取仍按用户页 R 许可，D2H 写入仍按 W 许可；真正的 CopyJob 在下一节持有这些页直到整项终结。

## CopyJob 的整项寿命

当前完整源码：{download}`copy.c <../../examples/tutorial/reference/kernel/copy.c>`。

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
```

准备时计算整项 host 与 BO 的覆盖跨度，检验方向和 Context。按 Context、Pin、BO lease 的次序借资源，失败时逆序归还。只检首个 4KiB 片段会漏掉后面跨页和容量错误。

```c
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

取得全部资源后才分配作业槽并开始 Context execution hold。代际句柄和冻结请求字段只在完整准备成功时发布。此刻没有 DMA 提交，用户缓冲仍须保持方向允许的访问直到终态。

```c
int tu_copy_job_prepare(TuTask *owner, const TuCopyAsync *request,
                        u64 *handle, u32 *device)
{
    TuCopy2DAsync shape;

    if (!request)
        return TU_UAPI_INVALID;
    shape = (TuCopy2DAsync){.context = request->context,
                            .pin = request->pin,
                            .host_offset = request->host_offset,
                            .bo = request->bo,
                            .bo_offset = request->bo_offset,
                            .width_bytes = request->bytes,
                            .height = 1,
                            .host_pitch = request->bytes,
                            .bo_pitch = request->bytes,
                            .direction = request->direction,
                            .reserved = request->reserved};
    return tu_copy_job_prepare_shape(owner, &shape, handle, device);
}
```

U33 的一维请求归一化为 height=1 的内部 Copy 形状。宽度、两个 pitch 与 bytes 对齐成同一单行跨度。后续二维章节复用核心，但不改变一维原有 UAPI。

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

下一段先核 Context 身份和资源 epoch，再通过 Pin 得到真实页内 GPA。BO lease 保持覆盖全 Job，段提交不重复借公开 BO。U36 新引擎分支仍只提交一个受界 DMA 片段。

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
#if TU_HAS_UNIT_36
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

start 只能从 PREPARED 转入 RUNNING。首次描述符若未被硬件接纳，确定错误直接记入终态；虚拟设备提交回压会保留重试状态。它不会把软件已接受的整项作业回滚成未接受。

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
```

poll 先读取真实段票据或旧 ring 序号；不能确认该段已停止访问时继续持有 Pin 与 BO。U36 的提交回压不等于执行故障，保存同段以待重试。确认成功、执行错误或代际失效后才转成可收获的终态。

```c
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

段成功后推进 column、row 与累计 copied 字节，必要时提交下一页段。完整 Job 才会报告结果，已完成的数据前缀不会事务式撤回。卡内 D2D 故障另会标记相关 Context 的保守状态。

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

只有终态才能 reap 并向调用者交付结果。资源释放函数成对归还 Pin、BO lease 与 Context hold。未知安静不能通过 reap 绕过静止证明。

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

取消只接受未启动的 PREPARED 作业。RUNNING 项即使后续段尚未提交，也不能丢掉已经开始的 DMA 引用。成功取消才把整个准备资源逆序释放。

## BO lease 与分段 DMA

当前完整源码：{download}`bo.c <../../examples/tutorial/reference/kernel/bo.c>`。

```c
static int tu_bo_copy_lease_get(TuBo *bo, u64 offset, u64 bytes,
                                TuBoCopyLease *lease)
{
    int status = tu_bo_dma_span_check(bo, offset, bytes);

    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_dma_ref_get(bo);
    if (status != TU_UAPI_OK)
        return status;
    *lease = (TuBoCopyLease){bo, &tu_bo_rings[bo->device], offset,
                             bytes, true};
    return TU_UAPI_OK;
}
```

BO span 先做全范围检查，再增加 BO 强引用与传输引用。lease 保存物理 BO 和 Ring 指针，供每段复用。Job 终态前 BO 销毁必须被引用门挡住。

```c
int tu_bo_copy_acquire(TuTask *owner, TuContext *context, u64 handle,
                       u64 offset, u64 bytes, TuBoCopyLease *lease)
{
    TuBo *bo;
#if TU_HAS_UNIT_17
    int status;
#endif

    if (!owner || !context || !lease || !bytes)
        return TU_UAPI_INVALID;
    *lease = (TuBoCopyLease){0};
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->role != TU_BO_ROLE_PUBLIC
#if TU_HAS_UNIT_17
        && bo->role != TU_BO_ROLE_POOL
#endif
        )
        return TU_UAPI_BUSY;
#if TU_HAS_UNIT_17
    if (bo->role == TU_BO_ROLE_POOL) {
        status = tu_pool_span_check(bo->pool, context, offset, bytes);
        if (status != TU_UAPI_OK)
            return status;
    }
#endif
    return tu_bo_copy_lease_get(bo, offset, bytes, lease);
}
```

公开借用允许 PUBLIC BO；已在 U17 引入的 Pool BO 还要通过活块 span 检查。私有 CODE、PARAM 角色不能借 HostCopy 入口。owner 和 Context 也必须与 BO 真实归属相符。

```c
int tu_bo_copy_submit(TuBoCopyLease *lease, u64 relative_offset,
                      u64 guest_phys, u32 bytes, bool from_vram,
                      TuBoTransfer *transfer)
{
    u64 seqno;
    int status;
#if TU_HAS_UNIT_36
    TuEngineTicket ticket = {0};
#endif

    if (!lease || !lease->active || !lease->bo || !transfer || !bytes ||
        bytes > TU_DMA_PAGE_BYTES || relative_offset > lease->bytes ||
        bytes > lease->bytes - relative_offset ||
        guest_phys < KERNBASE || guest_phys >= PHYSTOP ||
        bytes > PHYSTOP - guest_phys ||
        bytes > TU_DMA_PAGE_BYTES - (guest_phys & (TU_DMA_PAGE_BYTES - 1U)))
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_36
    status = tu_bo_submit_dma_engine(lease->bo,
                                     lease->offset + relative_offset,
                                     guest_phys, bytes, from_vram, &ticket);
    seqno = ticket.global_seq;
#else
    status = tu_bo_submit_dma(lease->bo, lease->offset + relative_offset,
                              guest_phys, bytes, from_vram, &seqno);
#endif
    if (status != TU_UAPI_OK)
        return status;
    *transfer = (TuBoTransfer){.bo = lease->bo,
                               .ring = lease->ring,
                               .seqno = seqno,
                               .submitted = true};
#if TU_HAS_UNIT_36
    transfer->engine_ticket = ticket;
#endif
    return TU_UAPI_OK;
}
```

每段重新核相对 offset、GPA 和 4KiB 描述符界限，再提交硬件 DMA。当前 U36 分支保存 Copy engine 票据，旧分支使用全局序号。这里不等待设备，也不调用隐式 Reset。

```c
void tu_bo_copy_release(TuBoCopyLease *lease)
{
    if (!lease || !lease->active || !lease->bo ||
        !lease->bo->references || !lease->bo->transfer_refs)
        panic("tutorial BO Copy lease underflow");
    --lease->bo->references;
    --lease->bo->transfer_refs;
    *lease = (TuBoCopyLease){0};
}
```

release 只在仍活跃的 lease 上递减 references 与 transfer_refs。下溢会 panic 并保留错误现场，避免继续改写引用账本。正常释放后清零 lease，使重复释放可被识别。

## 独立运行与边界

```sh
make -C examples/tutorial run UNIT=33 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=33 PROFILE=development DEVICES=6
```

单卡和六卡分别核对用户页 R/W 权限、PinRecord 引用与整项 CopyJob 的真实结果。异步失败可留下已完成的数据前缀，未完成 lease 要等设备 quiet 后归还。实际标记须由当次运行取得；[U34](../part-07-copy-engines/35-pitched-copies.md) 在同一 Pin、BO 和 Stream 寿命上增加二维行跨度和逐行地址计算。

## 正式工程对照

上述 `tu_pin_*` 固定程序演示 Task USER 页的租用、逐页 GPA 与 CopyJob 归还。正式 RVOS GPGPU 工程在 `rscvos/os/drivers/gpu/rvos/gpgpu_umd.c` 另有 HostAlloc、HostRegister 和跨 Context 共享路径；两套源码各自有明确对象边界。下表把读者在固定程序中学到的“页在 DMA 结束前不能释放”接到正式工程的对象关系。

| 对象 | 所有权与作用 |
|---|---|
| `TgpuKmdHostMemory` | 每个 Context 自己的 Host handle、用户 VA、`inflight`、`graph_refs` |
| `TgpuHostBacking` | 同一 Task 连续物理页的共享身份、附着数、最近 writer 与 readers |
| `TgpuHostCompletion` | 跨 Stream、跨卡仍稳定的完成点，保留前项索引及终态 |

HostAlloc 在用户 Task 的 Sv39 页表建立 CPU VA 映射，用实际 `2^order` 页数作为 backing 大小，region 的 size 仍是请求字节数。另一个 Context 可以对被这块连续物理区间完整包含的地址显式 HostRegister，得到自己的 handle；同一 Context 的 VA 重叠返回 BUSY，部分物理重叠、跨 Task 或与非连续 pin 页重叠不支持。普通独立非连续注册仍通过 staging 搬运。Host region 满 16 项返回 NO_MEMORY；全局 backing 上限 128 项，completion 上限 512 项，每个 backing 最多保留 32 个未完成 readers，后几种容量耗尽返回 BUSY，且不会发布半个请求。

`rscvos/os/drivers/gpu/rvos/gpgpu_umd.c` 的 `host_backing_detach()` 在最后一个引用撤销时执行以下分支：

```c
    if (backing->active && backing->attachments &&
        !--backing->attachments) {
        for (u32 i = 0; i < backing->reader_count; i++) {
            host_completion_put_locked(backing->readers[i]);
        }
        host_completion_put_locked(backing->last_writer);
        old = *backing;
        memset(backing, 0, sizeof(*backing));
    }
```

`host_backing_attach()` 增加共享 backing 的附着数；每个 Context 的 handle 仍由自己的 region 表解释。显式 HostFree 在本 region 有 `inflight` 或 `graph_refs`，或分配型 backing 还有导入者时返回 BUSY。ContextDestroy 在自身作业静止后逐项 detach，允许别的 Context 继续保有导入；最后一次 detach 才撤分配型 CPU 映射并释放 DMA 页。已发布工作的 DMA 资源须等自己的 Fence 完成或设备可靠停机，上游依赖出错不能成为提前释放的理由。

H2D 由设备读取主存，D2H 由设备写入主存。对同一 backing，新读只等先前 writer，新写等 writer 与所有未完成 readers；两个早到的读 R0/R1 可以并行，W2 等它们完成，随后 R3/R4/R5 等 W2 完成。这个顺序按整个 backing 保守建立，不承诺不同字节区间并行；依赖引用稳定的 completion 索引，不按设备编号或跨卡 seqno 比大小。ready 检查发现前项失败会使后项终结，后项不会发布 Ring 命令。

`host_access_reserve_locked()` 的完整找槽和失败分支在同一源码文件中，先尝试回收已成功完成的记录：

```c
    for (u32 attempt = 0; attempt < 2U && !free_index; attempt++) {
        for (u16 i = 1; i <= TGPU_MAX_HOST_COMPLETIONS; i++) {
            if (!host_completions[i].active) {
                free_index = i;
                break;
            }
        }
        if (!free_index && !attempt) host_prune_success_frontiers_locked();
    }
    if (!free_index) {
        spin_unlock_irqrestore(&host_backing_lock, flags);
        return TGPU_ERROR_BUSY;
    }
```

`host_admission_lock` 串行化跨 Context 的预留到软件队列发布，`host_backing_lock` 保护 backing 和 completion；两把锁都只覆盖短期登记，持锁不等 GPU。每卡另有 `ring_submit_lock` 管本卡 descriptor 与 doorbell，不能凭它推导跨卡主存顺序。成功终态可在容量紧张时回收；第 513 次成功记录可能使用被回收的槽，512 笔真实未完成工作占满时则返回 BUSY。Graph 在 Launch 按 backing 去重，任一 D2H 将该 backing 聚合为 writer，首 work 等图外前项，末 work 标记完成，避免图内自依赖。

普通 CPU load/store 不被上述 GPU Copy 登记自动追踪，也没有新增 cache flush、PTE trap 或 IOMMU 规则。CPU 读主存前须等待已有 GPU 写，CPU 写前须等待已有 GPU 读写，并在 CPU 访问期间排除有冲突的新 GPU 提交。这不是所有 GPUVA 或 BO 的通用自动同步；普通 UAPI 版本和操作形状也未变化，`RVOS_SHARED_HOST_FIXTURE` 下的 HOLD 等控制仅用于编译保护的测试入口。

## 本章可重放的完整文件增量

本章加入 HostPin 与线性 Copy，沿同一 BO/VM/Stream 引用与 DMA quiet 规则运行；U18 FREE 和先前 Managed 状态仍保留。

- {download}`kernel/bo.c <../../examples/tutorial/chapter_sources/u33/kernel/bo.c>`（替换）。
<!-- tu-source-file unit=33 path=kernel/bo.c source=examples/tutorial/chapter_sources/u33/kernel/bo.c mode=replace -->

- {download}`kernel/bo.h <../../examples/tutorial/chapter_sources/u33/kernel/bo.h>`（替换）。
<!-- tu-source-file unit=33 path=kernel/bo.h source=examples/tutorial/chapter_sources/u33/kernel/bo.h mode=replace -->

- {download}`kernel/copy.c <../../examples/tutorial/chapter_sources/u33/kernel/copy.c>`（新建）。
<!-- tu-source-file unit=33 path=kernel/copy.c source=examples/tutorial/chapter_sources/u33/kernel/copy.c mode=create -->

- {download}`kernel/copy.h <../../examples/tutorial/chapter_sources/u33/kernel/copy.h>`（新建）。
<!-- tu-source-file unit=33 path=kernel/copy.h source=examples/tutorial/chapter_sources/u33/kernel/copy.h mode=create -->

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u33/kernel/gpu_vm.c>`（替换）。
<!-- tu-source-file unit=33 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u33/kernel/gpu_vm.c mode=replace -->

- {download}`kernel/gpu_vm.h <../../examples/tutorial/chapter_sources/u33/kernel/gpu_vm.h>`（替换）。
<!-- tu-source-file unit=33 path=kernel/gpu_vm.h source=examples/tutorial/chapter_sources/u33/kernel/gpu_vm.h mode=replace -->

- {download}`kernel/pin.c <../../examples/tutorial/chapter_sources/u33/kernel/pin.c>`（新建）。
<!-- tu-source-file unit=33 path=kernel/pin.c source=examples/tutorial/chapter_sources/u33/kernel/pin.c mode=create -->

- {download}`kernel/pin.h <../../examples/tutorial/chapter_sources/u33/kernel/pin.h>`（新建）。
<!-- tu-source-file unit=33 path=kernel/pin.h source=examples/tutorial/chapter_sources/u33/kernel/pin.h mode=create -->

- {download}`kernel/stream.c <../../examples/tutorial/chapter_sources/u33/kernel/stream.c>`（替换）。
<!-- tu-source-file unit=33 path=kernel/stream.c source=examples/tutorial/chapter_sources/u33/kernel/stream.c mode=replace -->

- {download}`kernel/stream.h <../../examples/tutorial/chapter_sources/u33/kernel/stream.h>`（替换）。
<!-- tu-source-file unit=33 path=kernel/stream.h source=examples/tutorial/chapter_sources/u33/kernel/stream.h mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u33/kernel/task.c>`（替换）。
<!-- tu-source-file unit=33 path=kernel/task.c source=examples/tutorial/chapter_sources/u33/kernel/task.c mode=replace -->

- {download}`kernel/task.h <../../examples/tutorial/chapter_sources/u33/kernel/task.h>`（替换）。
<!-- tu-source-file unit=33 path=kernel/task.h source=examples/tutorial/chapter_sources/u33/kernel/task.h mode=replace -->

- {download}`kernel/uapi.c <../../examples/tutorial/chapter_sources/u33/kernel/uapi.c>`（替换）。
<!-- tu-source-file unit=33 path=kernel/uapi.c source=examples/tutorial/chapter_sources/u33/kernel/uapi.c mode=replace -->

- {download}`kernel/usercopy.c <../../examples/tutorial/chapter_sources/u33/kernel/usercopy.c>`（替换）。
<!-- tu-source-file unit=33 path=kernel/usercopy.c source=examples/tutorial/chapter_sources/u33/kernel/usercopy.c mode=replace -->

- {download}`kernel/usercopy.h <../../examples/tutorial/chapter_sources/u33/kernel/usercopy.h>`（替换）。
<!-- tu-source-file unit=33 path=kernel/usercopy.h source=examples/tutorial/chapter_sources/u33/kernel/usercopy.h mode=replace -->
