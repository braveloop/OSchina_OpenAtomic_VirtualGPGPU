# U24：固定用户页与异步 Host Copy

[U23](23-resource-lifetimes.md) 已要求在途作业 quiet 后才归还其引用；U24 将同一规则用于真实 U 态页和异步 Host Copy。Pin 注册先验证 owner、页范围与读写权限，生成受限 lease，再把用户页解析为设备可搬运的 guest 物理段。`pin.h/.c` 与 HostCopy 路径持有这些页到 Copy 完成或取消安全收口，不能让 Task 退出或 Unpin 提前回收。

## 注册 USER 页

当前完整源码：{download}`pin.h <../../examples/tutorial/reference/kernel/pin.h>`、{download}`pin.c <../../examples/tutorial/reference/kernel/pin.c>`。本章 Pin 绑定 RVOS Task 的 USER 页、逐页 GPA 与在途 DMA 引用，按 owner 退出和设备 quiet 回收。

### 页锁定注册等接口声明

`kernel/pin.h` 第 1–21 行声明 `tu_pin_register` 等注册、注销、借用和逐页分段入口；作业引用未退时，Task 不能释放固定页。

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

### 页锁定所有权

`kernel/pin.c` 第 21–36 行的 `tu_pin_owned` 同时检查句柄槽、generation 与 owner tuple，防止旧 Task 句柄命中新 Pin。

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

### 页锁定处置

`kernel/pin.c` 第 37–51 行的 `tu_pin_dispose` 逐个递减真实 USER 页的 pin_refs，计数无误后才释放注册槽。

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

### 页锁定注册（上段）

`kernel/pin.c` 第 52–88 行的 `tu_pin_register` 上段先查 VA 跨度、访问位和每页 USER 权限，不提前发布半注册句柄。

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

### 页锁定注册（下段）

`kernel/pin.c` 第 89–126 行的 `tu_pin_register` 下段确认所有页的引用上界，再一起增加 pin_refs 并交付代际句柄。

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

### 页锁定注销

`kernel/pin.c` 第 127–138 行的 `tu_pin_unregister` 只接受原 owner 的当前句柄；CopyJob 仍借用时返回 BUSY。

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

### 页锁定获取

`kernel/pin.c` 第 139–159 行的 `tu_pin_acquire` 检查完整 offset 范围及 H2D 读或 D2H 写权限，全部通过才增加 uses。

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

### 页锁定归还

`kernel/pin.c` 第 160–166 行的 `tu_pin_put` 与成功借用逐次配对，引用下溢会 panic，不能静默注销仍被使用的页。

```c
void tu_pin_put(TuHostPin *pin)
{
    if (!pin || !pin->active || !pin->uses)
        panic("tutorial host pin use underflow");
    --pin->uses;
}

```

put 与每一次成功的 acquire 配对，不能重复调用。引用不足时 panic 保留诊断，而不是绕过错误继续销毁注册。最终 Job 退役才会触发这一动作。

### 页锁定分段

`kernel/pin.c` 第 167–187 行的 `tu_pin_segment` 用注册时冻结的页表返回当前 GPA 和页内 chunk，不假设连续 UVA 对应连续 GPA。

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

### 页锁定移除所有者

`kernel/pin.c` 第 188–202 行的 `tu_pin_drop_owner` 先拒绝仍被 Job 借用的 Pin，再按 owner 槽和代际释放闲置注册。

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

### 用户页

`kernel/usercopy.c` 第 3–20 行的 `tu_user_page` 在同一叶 PTE 检查 V、U、读写位及非法 W 无 R 组合，返回物理页基址。

```c
static int tu_user_page(PageTable *table, u64 address, u8 flags,
                        u64 *physical_page)
{
    PageTableEntry *entry = find_pte(
        table, floor_virts(virt_addr_from_size_t(address)));
    u64 required = PTE_V | PTE_U | flags;
    u64 physical;

    if (!entry || (entry->bits & required) != required ||
        !(entry->bits & (PTE_R | PTE_X)) ||
        ((entry->bits & PTE_W) && !(entry->bits & PTE_R)))
        return -1;
    physical = (entry->bits >> 10) << PAGE_SIZE_BITS;
    if (physical < KERNBASE || physical > PHYSTOP - PAGE_SIZE)
        return -1;
    *physical_page = physical;
    return 0;
}
```

叶 PTE 的 V、U 和所需读写位在一个入口统一判断。W 无 R 等非法叶组合直接拒绝。返回的是受信的物理页基址，不是用户可写的页表指针。

### 用户解析页

`kernel/usercopy.c` 第 22–31 行的 `tu_user_resolve_page` 校验 flags 和 MAXVA 后复用 `tu_user_page`，让 Pin 与用户复制共用权限判断。

```c
#if TU_UNIT >= 24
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

U24 提供薄的页解析入口供 Pin 注册复用。它先校验 flags 和 MAXVA，再调用同一 PTE 逻辑。没有另一份独立的 walk 实现需要保持同步。

### 用户访问

`kernel/usercopy.c` 第 33–47 行的 `tu_user_access` 对请求的每一页做权限预检，跨页结构后半页无权时整次请求失败。

```c
int tu_user_access(PageTable *table, u64 address, size_t bytes, u8 flags)
{
    u64 end, unused;

    if (!table || (flags & ~(PTE_R | PTE_W)) || address >= MAXVA ||
        bytes > MAXVA - address)
        return -1;
    end = address + bytes;
    for (u64 page = PGROUNDDOWN(address); page < end;
         page += PAGE_SIZE) {
        if (tu_user_page(table, page, flags, &unused) != 0)
            return -1;
    }
    return 0;
}
```

完整请求 span 必须逐页通过权限检查。即使 UAPI 请求结构跨页，后半页不可写也会让整次输出预检失败。此函数不搬运 payload。

### 复制已校验

`kernel/usercopy.c` 第 49–75 行的 `tu_copy_validated` 在完整预检后按页余量复制，每段重新解析物理页，不能把连续 VA 当连续 GPA。

```c
/* User mappings stay owned by the selected Task for the whole syscall. */
static int tu_copy_validated(PageTable *table, void *kernel_buffer,
                             u64 user_address, size_t bytes, bool to_user)
{
    u8 *kernel_bytes = kernel_buffer;

    while (bytes) {
        u64 physical_page;
        size_t offset = user_address & (PAGE_SIZE - 1U);
        size_t chunk = PAGE_SIZE - offset;

        /* tu_user_access already validated every page and permission. */
        if (tu_user_page(table, user_address, 0, &physical_page) != 0)
            return -1;
        if (chunk > bytes)
            chunk = bytes;
        if (to_user)
            memcpy((void *)(physical_page + offset), kernel_bytes, chunk);
        else
            memcpy(kernel_bytes, (const void *)(physical_page + offset),
                   chunk);
        user_address += chunk;
        kernel_bytes += chunk;
        bytes -= chunk;
    }
    return 0;
}
```

预检后按页余量移动内核与用户缓冲。每一段再次解析其当前物理页，避免把 VA 连续误认成 GPA 连续。整个请求的权限已在拷贝前统一确认。

### 用户缓冲区双向复制

`kernel/usercopy.c` 第 77–95 行的 `tu_copy_from_user` 先核读权，`tu_copy_to_user` 先核写权，两者再共用逐页搬运逻辑。

```c
int tu_copy_from_user(PageTable *table, void *destination,
                      u64 source, size_t bytes)
{
    if ((!destination && bytes) ||
        tu_user_access(table, source, bytes, PTE_R) != 0)
        return -1;
    return tu_copy_validated(table, destination, source, bytes, false);
}

int tu_copy_to_user(PageTable *table, u64 destination,
                    const void *source, size_t bytes)
{
    if ((!source && bytes) ||
        tu_user_access(table, destination, bytes, PTE_W) != 0)
        return -1;
    return tu_copy_validated(table, (void *)source, destination, bytes,
                             true);
}
```

from_user 先要求读取权限，to_user 先要求写入权限。两者都复用相同的逐页搬运 helper。Pin 的异步 payload 不经过这里提前复制。

## CopyJob 的整项寿命

当前完整源码：{download}`copy.c <../../examples/tutorial/reference/kernel/copy.c>`。

### 复制作业准备形状（上段）

`kernel/copy.c` 第 80–125 行的 `tu_copy_job_prepare_shape` 上段计算整项 Host/BO 跨度，并依 Context、Pin、BO lease 顺序借资源。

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
```

准备时计算整项 host 与 BO 的覆盖跨度，检验方向和 Context。按 Context、Pin、BO lease 的次序借资源，失败时逆序归还。只检首个 4KiB 片段会漏掉后面跨页和容量错误。

### 复制作业准备形状（下段）

`kernel/copy.c` 第 126–171 行的 `tu_copy_job_prepare_shape` 下段在资源齐备后占 Job 槽并建立 Context hold，此时尚无 DMA 提交。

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

### 复制作业准备

`kernel/copy.c` 第 173–192 行的 `tu_copy_job_prepare` 将一维请求归一化成 height=1 的形状，复用后续二维 Copy 准备。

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

U24 的一维请求归一化为 height=1 的内部 Copy 形状。宽度、两个 pitch 与 bytes 对齐成同一单行跨度。后续二维章节复用核心，但不改变一维原有 UAPI。

### 下一复制分段提交

`kernel/copy.c` 第 289–345 行的 `tu_copy_job_submit_next` 重新核 Context/epoch，借 Pin 的真实页内 GPA 后提交一个受界 DMA 段。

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

下一段先核 Context 身份和资源 epoch，再通过 Pin 得到真实页内 GPA。BO lease 保持覆盖全 Job，段提交不重复借公开 BO。U27 新引擎分支仍只提交一个受界 DMA 片段。

### 复制作业启动

`kernel/copy.c` 第 347–366 行的 `tu_copy_job_start` 只启动 PREPARED Job；首段受理后才进入 RUNNING，确定错误则记录终态。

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

start 只能从 PREPARED 转入 RUNNING。首次描述符若未被硬件接纳，确定错误直接记入终态；虚拟设备提交回压会保留重试状态。它不会把软件已接受的整项作业回滚成未接受。

### 复制作业轮询（上段）

`kernel/copy.c` 第 368–407 行的 `tu_copy_job_poll` 上段读真实段票据，设备尚未静止时继续持有 Pin 与 BO 引用。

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
```

poll 先读取真实段票据或旧 ring 序号；不能确认该段已停止访问时继续持有 Pin 与 BO。U27 的提交回压不等于执行故障，保存同段以待重试。确认成功、执行错误或代际失效后才转成可收获的终态。

### 复制作业轮询（下段）

`kernel/copy.c` 第 408–444 行的 `tu_copy_job_poll` 下段在段成功后推进列、行与 copied 字节，并在需要时提交下一页。

```c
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

段成功后推进 column、row 与累计 copied 字节，必要时提交下一页段。完整 Job 才会报告结果，已完成的数据前缀不会事务式撤回。卡内 D2D 故障另会标记相关 Context 的保守状态。

### 复制作业回收

`kernel/copy.c` 第 446–455 行的 `tu_copy_job_reap` 只收获 TERMINAL Job，随后配对归还 Pin、BO lease 与 Context hold。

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

### 复制作业取消

`kernel/copy.c` 第 457–467 行的 `tu_copy_job_cancel` 只取消尚未启动的 PREPARED Job，RUNNING 项继续持有 DMA 资源。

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

### BO复制租约获取

`kernel/bo.c` 第 499–512 行的 `tu_bo_copy_lease_get` 先核 BO 全范围，再增加强引用和传输引用供整个 Job 复用。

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

### BO复制获取

`kernel/bo.c` 第 514–542 行的 `tu_bo_copy_acquire` 只借 owner/Context 匹配的 PUBLIC BO，私有 CODE 与 PARAM 角色不可走 HostCopy。

```c
int tu_bo_copy_acquire(TuTask *owner, TuContext *context, u64 handle,
                       u64 offset, u64 bytes, TuBoCopyLease *lease)
{
    TuBo *bo;
#if TU_UNIT >= 29
    int status;
#endif

    if (!owner || !context || !lease || !bytes)
        return TU_UAPI_INVALID;
    *lease = (TuBoCopyLease){0};
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->role != TU_BO_ROLE_PUBLIC
#if TU_UNIT >= 29
        && bo->role != TU_BO_ROLE_POOL
#endif
        )
        return TU_UAPI_BUSY;
#if TU_UNIT >= 29
    if (bo->role == TU_BO_ROLE_POOL) {
        status = tu_pool_span_check(bo->pool, context, offset, bytes);
        if (status != TU_UAPI_OK)
            return status;
    }
#endif
    return tu_bo_copy_lease_get(bo, offset, bytes, lease);
}
```

公开借用只允许 PUBLIC BO；后续 Pool BO 还要通过活块 span 检查。私有 CODE、PARAM 角色不能借 HostCopy 入口。owner 和 Context 也必须与 BO 真实归属相符。

### BO复制提交

`kernel/bo.c` 第 627–663 行的 `tu_bo_copy_submit` 对每段复核 offset、GPA 与 4 KiB 描述符上限，提交后保存真实设备票据。

```c
int tu_bo_copy_submit(TuBoCopyLease *lease, u64 relative_offset,
                      u64 guest_phys, u32 bytes, bool from_vram,
                      TuBoTransfer *transfer)
{
    u64 seqno;
    int status;
#if TU_UNIT >= 27
    TuEngineTicket ticket = {0};
#endif

    if (!lease || !lease->active || !lease->bo || !transfer || !bytes ||
        bytes > TU_DMA_PAGE_BYTES || relative_offset > lease->bytes ||
        bytes > lease->bytes - relative_offset ||
        guest_phys < KERNBASE || guest_phys >= PHYSTOP ||
        bytes > PHYSTOP - guest_phys ||
        bytes > TU_DMA_PAGE_BYTES - (guest_phys & (TU_DMA_PAGE_BYTES - 1U)))
        return TU_UAPI_INVALID;
#if TU_UNIT >= 27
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
#if TU_UNIT >= 27
    transfer->engine_ticket = ticket;
#endif
    return TU_UAPI_OK;
}
```

每段重新核相对 offset、GPA 和 4KiB 描述符界限，再提交硬件 DMA。当前 U27 分支保存 Copy engine 票据，旧分支使用全局序号。这里不等待设备，也不调用隐式 Reset。

### BO复制释放

`kernel/bo.c` 第 665–673 行的 `tu_bo_copy_release` 仅对活动 lease 配对递减 references 与 transfer_refs，最后清零 lease。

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

## 参考与开发版运行

U24 的单/六卡运行分别验证用户页权限、跨页分段、在途 Unpin/Task 退出与真实 Copy 数值；reference 与 development 各自按实际构建和串口判定。异步失败可留下已完成的数据前缀，未完成 lease 要等设备 quiet 后归还。[U25](../part-06-copy-engines/25-pitched-copies.md) 在同一 Pin、BO 和 Stream 寿命上增加二维行跨度和逐行地址计算。
