# U26：卡内 D2D 的双端 GPUVA 映射与真实显存复制

[U25](25-pitched-copies.md) 已能沿 Copy Engine 搬运受检二维物理段；U26 将源和目的都表示为同一 Context、同一卡上的 GPUVA。内核分别持有两端映射与 BO，检查读、写权限、长度和别名边界，再由设备对两侧独立做真实翻译和显存复制。CopyJob 的引用持续到设备 quiet，任何段失败只报告已完成前缀；Reset 换代后旧票据不能命中新作业。

## CopyJob请求与分段

当前完整源码：{download}`copy.h <../../examples/tutorial/reference/kernel/copy.h>`、{download}`copy.c <../../examples/tutorial/reference/kernel/copy.c>`。

### 复制接口

`kernel/copy.h` 第 1–23 行保留 HostCopy 的一维、二维入口，并声明 D2D 准备接口；三者共用 Job 的启动、轮询和回收状态机。

```c
#ifndef RVOS_TUTORIAL_COPY_H
#define RVOS_TUTORIAL_COPY_H

#include "bo.h"

#define TU_COPY_JOB_CAPACITY 16U

int tu_copy_job_prepare(TuTask *owner, const TuCopyAsync *request,
                        u64 *job, u32 *device);
#if TU_UNIT >= 25
int tu_copy_job_prepare_2d(TuTask *owner, const TuCopy2DAsync *request,
                           u64 *job, u32 *device);
#endif
#if TU_UNIT >= 26
int tu_copy_job_prepare_d2d(TuTask *owner, const TuCopyD2DAsync *request,
                            u64 *job, u32 *device);
#endif
int tu_copy_job_start(u64 job);
int tu_copy_job_poll(u64 job);
int tu_copy_job_reap(u64 job, int *result);
int tu_copy_job_cancel(u64 job);

#endif
```

Copy 接口保留一维和二维 HostCopy，同时为 D2D 增加受信准备入口。Job 的 start、poll、reap 和 cancel 共享同一状态机。卡内 D2D 路径不创建新 FIFO 或独立引擎槽。

### 设备间复制准备（上段）

`kernel/copy.c` 第 203–243 行的设备间复制准备上段核两端 GPU VA 与长度，再以 R/W 权限分别借源、目标 VM 端点。

```c
int tu_copy_job_prepare_d2d(TuTask *owner, const TuCopyD2DAsync *request,
                            u64 *handle, u32 *device)
{
    TuVmCopyEndpoint source, destination;
    TuContext *context;
    TuCopyJob *job = NULL;
    u32 generation;
    int status;

    if (!owner || !request || !handle || !device || !request->bytes ||
        request->flags || request->reserved ||
        request->src_va < TU_GPUVA_FIRST ||
        request->dst_va < TU_GPUVA_FIRST ||
        request->src_va >= TU_GPUVA_LIMIT ||
        request->dst_va >= TU_GPUVA_LIMIT ||
        request->bytes > TU_GPUVA_LIMIT - request->src_va ||
        request->bytes > TU_GPUVA_LIMIT - request->dst_va)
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
    status = tu_gpu_vm_hold_begin(context);
    if (status != TU_UAPI_OK)
        goto put_context;
    status = tu_gpu_vm_copy_endpoint_acquire(owner, context, request->src_va,
                                             request->bytes, TU_VM_ACCESS_R,
                                             &source);
    if (status != TU_UAPI_OK)
        goto end_hold;
    status = tu_gpu_vm_copy_endpoint_acquire(owner, context, request->dst_va,
                                             request->bytes, TU_VM_ACCESS_W,
                                             &destination);
    if (status != TU_UAPI_OK)
        goto put_source;
```

请求先校验两个 GPU VA、非零长度与字段保留位，再取得所属 Context。VM execution hold 只在 Context 能提供当前有效映射时建立。源端按 R 权限借端点，目标端按 W 权限借端点。

### 设备间复制准备（下段）

`kernel/copy.c` 第 244–286 行的设备间复制准备下段比较实际物理区间，拒绝不同 VA 别名指向的重叠 backing。

```c
    if (source.physical < destination.physical + request->bytes &&
        destination.physical < source.physical + request->bytes) {
        status = TU_UAPI_INVALID;
        goto put_destination;
    }
    for (u32 i = 0; i < TU_COPY_JOB_CAPACITY; ++i)
        if (!tu_copy_jobs[i].active &&
            tu_copy_jobs[i].generation != ~0U) {
            job = &tu_copy_jobs[i];
            break;
        }
    if (!job) {
        status = TU_UAPI_NO_MEMORY;
        goto put_destination;
    }
    generation = job->generation + 1U;
    *job = (TuCopyJob){0};
    job->generation = generation;
    job->owner = owner;
    job->context = context;
    job->context_handle = request->context;
    job->source = source;
    job->destination = destination;
    job->width_bytes = request->bytes;
    job->height = 1;
    job->resource_epoch = tu_context_resource_epoch(context);
    job->device = tu_context_device(context);
    job->state = TU_COPY_PREPARED;
    job->device_copy = true;
    job->active = true;
    *device = job->device;
    *handle = ((u64)generation << 32) | (u32)(job - tu_copy_jobs + 1U);
    return TU_UAPI_OK;
put_destination:
    tu_gpu_vm_copy_endpoint_release(&destination);
put_source:
    tu_gpu_vm_copy_endpoint_release(&source);
end_hold:
    tu_gpu_vm_hold_end(context);
put_context:
    tu_context_put(context);
    return status;
}
```

两个端点都借到后，再比较各自实际物理 backing 的半开区间。重叠时拒绝，即便用户给的是不同 VA 别名。成功才发布带代际的 CopyJob；失败会逆序 put 两端与 Context hold。

### 下一段复制提交

`kernel/copy.c` 第 289–345 行从源、目标映射偏移定位下一段 D2D，并同时遵守两端 64 KiB 边界与 DMA 页上限。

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

Job 每次提交前验证原 Context 与 epoch。D2D 段取源、目的映射的物理偏移，并以两端 64KiB 边界及 DMA 页上限分段。所有段沿同一个 CopyJob 和 BO lease 生命周期推进。

### 复制作业启动

`kernel/copy.c` 第 347–366 行只让 PREPARED Job 提交首段；硬件回压时保留原作业，确定失败才写终态。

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

PREPARED 才能 start，提交硬件后转 RUNNING。提交回压保留整项作业以便重试，硬件未接纳不能凭空标完成。确定错误才写入终态结果。

### 复制作业轮询（上段）

`kernel/copy.c` 第 368–407 行的复制作业轮询上段读取真实 Ring/引擎票据，未静止时保留两端映射和 BO 引用。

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

poll 看本段实际 Ring 或私有引擎票据，不以软件 accepted tail 推测完成。未知静止保留源、目的映射和 BO 引用。新引擎 BUSY 只导致同段重试。

### 复制作业轮询（下段）

`kernel/copy.c` 第 408–444 行的复制作业轮询下段只在本段成功后推进位置；后续故障不回滚已写入的目标字节。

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

本段成功后更新当前位置，继续提交下一段直至整个 bytes 覆盖完。早期段可已写入目的 BO，后续故障不回滚这些字节。卡内 D2D 错误还会 poison Context，阻止失效映射被继续使用。

### 复制作业回收

`kernel/copy.c` 第 446–455 行等整项 Job 终态才交付结果并放开引用，收获动作不会隐式 Reset 设备。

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

整项 Job 终态后才交付结果并放开强引用。收获不是对硬件的隐式 Reset。仍未静止时返回 BUSY 并保留端点。

## 映射端点的异步引用

当前完整源码：{download}`gpu_vm.c <../../examples/tutorial/reference/kernel/gpu_vm.c>`。

### VM 端点获取

`kernel/gpu_vm.c` 第 406–465 行按 Context 查完整映射、owner 和读写权限，并分别持有映射与 BO lease。

```c
int tu_gpu_vm_copy_endpoint_acquire(TuTask *owner, TuContext *context,
                                     u64 address, u64 bytes, u32 access,
                                     TuVmCopyEndpoint *endpoint)
{
    TuVmSpace *space;

    if (!owner || !context || !endpoint || !bytes ||
        address < TU_VM_PAGE_BYTES || address >= 0x100000000ULL ||
        bytes > 0x100000000ULL - address ||
        (access != TU_VM_ACCESS_R && access != TU_VM_ACCESS_W))
        return TU_UAPI_INVALID;
    *endpoint = (TuVmCopyEndpoint){0};
    space = &tu_vm_spaces[tu_context_slot(context)];
    if (!space->allocated || !space->configured || !space->enabled ||
        space->context != context || space->unsafe || space->poisoned)
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        TuVmMapping *mapping = &tu_vm_mappings[i];
        u64 offset;
        int status;

        if (!mapping->active || mapping->context != context ||
            address < mapping->address ||
            address - mapping->address >= mapping->bytes)
            continue;
        if (mapping->owner_slot != owner->slot ||
            mapping->owner_generation != owner->generation)
            return TU_UAPI_STALE;
        offset = address - mapping->address;
        if (bytes > mapping->bytes - offset ||
            !(mapping->permissions & access))
            return TU_UAPI_INVALID;
        if (mapping->module_private)
            return TU_UAPI_BUSY;
#if TU_UNIT >= 29
        if (mapping->pool) {
            status = tu_pool_span_check(mapping->pool, context,
                                          address - mapping->address,
                                          bytes);
            if (status != TU_UAPI_OK)
                return status;
        }
#endif
        if (mapping->copy_refs == ~0U)
            return TU_UAPI_NO_MEMORY;
        status = tu_bo_copy_acquire_mapped(owner, context, mapping->bo,
                                           mapping->physical + offset,
                                           bytes, &endpoint->lease);
        if (status != TU_UAPI_OK)
            return status;
        ++mapping->copy_refs;
        endpoint->mapping = mapping;
        endpoint->address = address;
        endpoint->bytes = bytes;
        endpoint->physical = mapping->physical + offset;
        endpoint->active = true;
        return TU_UAPI_OK;
    }
    return TU_UAPI_INVALID;
}
```

端点查找先按 Context 精确筛选映射，再检查 owner、VA 覆盖和 R/W 权限。其他 Context 相同数值 VA 不会改变本 Context 的结果。映射与 BO lease 都有独立引用，确保异步使用期间不能拆除。

### VM 端点释放

`kernel/gpu_vm.c` 第 467–475 行先退 BO lease、再退映射 copy_refs，配对结束后清空端点结构。

```c
void tu_gpu_vm_copy_endpoint_release(TuVmCopyEndpoint *endpoint)
{
    if (!endpoint || !endpoint->active || !endpoint->mapping ||
        !endpoint->mapping->copy_refs)
        panic("tutorial VM Copy endpoint reference underflow");
    --endpoint->mapping->copy_refs;
    tu_bo_copy_release(&endpoint->lease);
    *endpoint = (TuVmCopyEndpoint){0};
}
```

释放端点先归还 BO lease，再归还映射 copy_refs。顺序与 acquire 配对，不能遗漏跨段保持的强引用。清空结构可让重复释放被及时识别。

### VM 复制失效

`kernel/gpu_vm.c` 第 477–484 行只将发生 D2D 故障的 Context 标为失效，不跨 Context 重置页表。

```c
void tu_gpu_vm_copy_poison(TuContext *context)
{
    u32 slot = tu_context_slot(context);

    if (slot < TU_VM_MAX_CONTEXTS &&
        tu_vm_spaces[slot].context == context)
        tu_vm_spaces[slot].poisoned = true;
}
```

故障后的 Context 标记只影响当前实际 Context。它不偷偷修复页表或重置 GPU。错误需等待显式恢复边界。

### VM 复制持有

`kernel/gpu_vm.c` 第 524–527 行为复制开启 VM 执行 hold；D2D 必须已有有效映射，HostCopy 才可走允许未映射的分支。

```c
int tu_gpu_vm_copy_hold_begin(TuContext *context)
{
    return tu_gpu_vm_hold_begin_inner(context, true);
}
```

HostCopy 可以在没有 VM 映射时占用当前 Context，但 D2D 必须要求已配置 VM。hold_begin_inner 统一检查 unsafe、poisoned 与 bind busy。成功后持有执行计数，配置变更必须等待它归零。

## BO 与设备物理搬运

当前完整源码：{download}`bo.c <../../examples/tutorial/reference/kernel/bo.c>`、{download}`tu_device.c <../../examples/tutorial/reference/device/tu_device.c>`。

### 映射 BO 租约

`kernel/bo.c` 第 545–579 行从已校验映射取得 BO，再核物理偏移和 owner/Context，Pool BO 还须落在单个活块内。

```c
int tu_bo_copy_acquire_mapped(TuTask *owner, TuContext *context, TuBo *bo,
                              u64 physical, u64 bytes, TuBoCopyLease *lease)
{
    u64 base;
#if TU_UNIT >= 29
    int status;
#endif

    if (!owner || !context || !bo || !lease || !bytes)
        return TU_UAPI_INVALID;
    *lease = (TuBoCopyLease){0};
    if (!bo->active || bo->context != context ||
        bo->owner_slot != owner->slot ||
        bo->owner_generation != owner->generation)
        return TU_UAPI_STALE;
    base = TU_BO_RESERVED_BYTES + bo->arena_offset;
    if (physical < base || physical - base > bo->bytes ||
        bytes > bo->bytes - (physical - base))
        return TU_UAPI_INVALID;
    if (bo->role != TU_BO_ROLE_PUBLIC
#if TU_UNIT >= 29
        && bo->role != TU_BO_ROLE_POOL
#endif
        )
        return TU_UAPI_BUSY;
#if TU_UNIT >= 29
    if (bo->role == TU_BO_ROLE_POOL) {
        status = tu_pool_span_check(bo->pool, context,
                                     physical - base, bytes);
        if (status != TU_UAPI_OK)
            return status;
    }
#endif
    return tu_bo_copy_lease_get(bo, physical - base, bytes, lease);
}
```

从已验证映射取得 BO，仍要核对物理偏移落在该 BO 的实际范围。POOL 角色另需单活块跨度检查。Context、owner 或 backing 代际不符不能创建 D2D lease。

### BO 设备间复制提交

`kernel/bo.c` 第 581–624 行在两端 lease 均有效时检查长度与物理重叠，再构造设备 D2D 命令和完成票据。

```c
int tu_bo_copy_submit_d2d(TuBoCopyLease *source, TuBoCopyLease *destination,
                            u64 source_va, u64 destination_va, u32 bytes,
                            u32 context_slot, TuBoTransfer *transfer)
{
    GPGPUCommand command = {0};
    u64 seqno;
#if TU_UNIT >= 27
    TuEngineTicket ticket = {0};
    int status;
#endif

    if (!source || !destination || !source->active ||
        !destination->active || !source->bo || !destination->bo ||
        source->ring != destination->ring || !transfer || !bytes ||
        bytes > TU_DMA_PAGE_BYTES || context_slot >= TU_VM_MAX_CONTEXTS ||
        source_va < TU_GPUVA_FIRST || destination_va < TU_GPUVA_FIRST ||
        source_va >= TU_GPUVA_LIMIT || destination_va >= TU_GPUVA_LIMIT ||
        bytes > TU_GPUVA_LIMIT - source_va ||
        bytes > TU_GPUVA_LIMIT - destination_va)
        return TU_UAPI_INVALID;
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_D2D;
    command.kernel_addr = source_va;
    command.kernel_args = destination_va;
    command.grid_dim[0] = bytes;
    command.flags = GPGPU_CMD_FLAG_VM | context_slot;
#if TU_UNIT >= 27
    status = tu_ring_submit_engine(source->ring, &command, &ticket);
    if (status != TU_UAPI_OK)
        return status == TU_UAPI_BUSY ? status : TU_UAPI_EXECUTION;
    seqno = ticket.global_seq;
#else
    if (tu_ring_submit(source->ring, &command, &seqno) != 0)
        return TU_UAPI_EXECUTION;
#endif
    *transfer = (TuBoTransfer){.bo = destination->bo,
                               .ring = source->ring,
                               .seqno = seqno,
                               .submitted = true};
#if TU_UNIT >= 27
    transfer->engine_ticket = ticket;
#endif
    return TU_UAPI_OK;
}
```

源、目标 lease 同时有效才构造真实设备 D2D 命令。检查两端偏移、片段长度及同 backing 的物理重叠后才发布。提交的传输对象保存真实 Ring 或 Copy engine 票据。

### 设备复制形状校验

`device/tu_device.c` 第 359–386 行再次核 opcode、代际、Context 与字段形状，非法描述符不会触碰目标 VRAM。

```c
static bool tu_d2d_shape_valid(const TuDeviceState *card,
                               const GPGPUCommand *command)
{
    uint32_t bytes = command->grid_dim[0];
    uint64_t source = command->kernel_addr;
    uint64_t destination = command->kernel_args;

    return command->version == GPGPU_CMD_VERSION &&
           command->opcode == GPGPU_CMD_D2D &&
           (uint32_t)(command->seqno >> 32) ==
               card->reset_generation &&
           (command->flags & GPGPU_CMD_FLAG_VM) &&
           !(command->flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) &&
           (command->flags & 0xffU) < TU_VM_MAX_CONTEXTS &&
           bytes && bytes <= TU_DMA_PAGE &&
           source >= GPGPU_VM_PAGE_SIZE &&
           destination >= GPGPU_VM_PAGE_SIZE &&
           source < 0x100000000ULL && destination < 0x100000000ULL &&
           bytes <= 0x100000000ULL - source &&
           bytes <= 0x100000000ULL - destination &&
           bytes <= GPGPU_VM_PAGE_SIZE -
                    (source & (GPGPU_VM_PAGE_SIZE - 1U)) &&
           bytes <= GPGPU_VM_PAGE_SIZE -
                    (destination & (GPGPU_VM_PAGE_SIZE - 1U)) &&
           !command->grid_dim[1] && !command->grid_dim[2] &&
           !command->block_dim[0] && !command->block_dim[1] &&
           !command->block_dim[2] && !command->shared_mem_size;
}
```

设备再校验 opcode、generation、Context slot、地址、长度和保留几何字段。一个私有描述符不得跨任一端的 64KiB GPU VA 页面。形状不合法时不会触碰目标 VRAM。

### 设备复制负载

`device/tu_device.c` 第 388–443 行分别以 R/W 权限翻译源和目标 VA，拒绝物理重叠后才执行真实搬运。

```c
static bool tu_d2d_command(TuDeviceState *card, const GPGPUCommand *command
#if TU_STAGE >= 17
                            , const TuVmSnapshot *admitted_snapshot
#endif
                            )
{
    TuVmSnapshot snapshot;
    TuVmFault fault = {0};
    uint64_t source, destination;
    const uint32_t bytes = command->grid_dim[0];
    TuVmRun vm;

#if TU_STAGE >= 17
    snapshot = *admitted_snapshot;
#else
    memset(&card->vm_fault, 0, sizeof(card->vm_fault));
    if (!tu_vm_capture(card->vm_config, command->flags,
                       TU_BAR2_SIZE, &snapshot, &fault)) {
        card->vm_fault = fault;
        return false;
    }
#endif
    vm = (TuVmRun){.vram = card->vram_ptr,
                    .vram_size = TU_BAR2_SIZE,
#if TU_STAGE >= 17
                    .memory = &card->memory,
#endif
                    .snapshot = &snapshot,
                    .tlb = NULL,
                    .fault = &fault,
                    .counts = NULL};
    if (!tu_vm_translate(&vm, command->kernel_addr, bytes,
                         TU_VM_ACCESS_R, true, &source) ||
        !tu_vm_translate(&vm, command->kernel_args, bytes,
                         TU_VM_ACCESS_W, true, &destination)) {
        card->vm_fault = fault;
        return false;
    }
    /* A malformed private descriptor must never alias its destination. */
    if (source < destination + bytes && destination < source + bytes) {
        card->vm_fault = (TuVmFault){.va = (uint32_t)command->kernel_args,
                                    .context = snapshot.context,
                                    .access = TU_VM_ACCESS_W,
                                    .reason = TU_VM_REASON_RANGE,
                                    .valid = true};
        return false;
    }
#if TU_STAGE >= 17
    tu_copy_trace_begin_payload(card);
    if (!tu_memory_copy(&card->memory, source, destination, bytes))
        return false;
#else
    memcpy(card->vram_ptr + destination, card->vram_ptr + source, bytes);
#endif
    return true;
}
```

设备先用真实 VM walker 分别检查源 R 和目标 W，完成两次物理翻译。物理 backing 重叠同样拒绝，不能只凭虚拟地址不同认定安全。U27 后续路径以物理 stripe 锁包住真实搬运，旧实现保持同一读写方向。

## 故障时的静止与显式复位

当前完整源码：{download}`ring.c <../../examples/tutorial/reference/kernel/ring.c>`。

### 命令环恢复

`kernel/ring.c` 第 76–101 行在 D2D 仍活动或粘性故障未收口时阻止隐式 ring recovery，安全门通过才重建命令环。

```c
int tu_ring_recover(TuRing *ring)
{
    u32 generation, status, error;
    u64 fault;

    if (!ring || !ring->card)
        return -1;
    generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    status = *tu_reg(ring, GPGPU_REG_GLOBAL_STATUS);
    error = *tu_reg(ring, GPGPU_REG_ERROR_STATUS);
    fault = tu_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                      GPGPU_REG_FAULT_SEQ_HI);
    if (ring->active_d2d_seq &&
        ring->active_d2d_generation == generation) {
        if (error || fault)
            ring->sticky_d2d_fault = true;
        return -1; /* Only the owning poll retires this accepted command. */
    }
    if (ring->sticky_d2d_fault || (status & GPGPU_STATUS_BUSY))
        return -1;
#if TU_UNIT >= 27
    if (*tu_reg(ring, TU_REG_ENGINE_WINDOW_USED))
        return -1; /* A quiet fault still owns accepted engine records. */
#endif
    return tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
}
```

当前 D2D 活跃序号或同代粘性故障会挡住旧隐式 recovery。U27 还要求 accepted engine window 为空，即使 GLOBAL_BUSY 已清也不能擦掉静止故障记录。只有安全门全部通过才进入 ring_init。

### VM 执行持有

`kernel/gpu_vm.c` 第 496–516 行检查 Context 已启用且不 busy，再增加有界执行计数；D2D 全程保持该 hold。

```c
static int tu_gpu_vm_hold_begin_inner(TuContext *context,
                                      bool allow_unmapped_copy)
{
    u32 slot = tu_context_slot(context);
    TuVmSpace *space;

    if (slot >= TU_VM_MAX_CONTEXTS)
        return TU_UAPI_INVALID;
    space = &tu_vm_spaces[slot];
    if (space->unsafe || space->poisoned || tu_vm_bind_busy ||
        (space->allocated &&
         (space->context != context || !space->enabled)) ||
        (!space->allocated &&
         (!allow_unmapped_copy ||
          (space->context && space->context != context))))
        return TU_UAPI_BUSY;
    if (tu_vm_execution_holds[slot] == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++tu_vm_execution_holds[slot];
    return TU_UAPI_OK;
}
```

配置好的 Context 必须与当前持有对象相同并保持 enabled。只有 HostCopy 的允许标志可接受尚未映射的 Context。执行计数有上界，失败不能留下半个 hold。

### VM持有释放

`kernel/gpu_vm.c` 第 530–537 行为每次成功的 hold_begin 配对递减，计数下溢会 panic，不能误放仍在使用的映射。

```c
void tu_gpu_vm_hold_end(TuContext *context)
{
    u32 slot = tu_context_slot(context);

    if (slot >= TU_VM_MAX_CONTEXTS || !tu_vm_execution_holds[slot])
        panic("tutorial GPUVM execution hold underflow");
    --tu_vm_execution_holds[slot];
}
```

每次成功的 hold_begin 都必须有一次 hold_end。计数下溢直接 panic，避免误把仍在使用的映射当作空闲。D2D 的全 Job 生命周期跨越所有物理片段。

### 显式命令环复位

`kernel/ring.c` 第 41–72 行读取并确认新 generation 的 Reset ACK，再清软件序号与引擎票据，禁止代际回绕。

```c
int tu_ring_reset(TuRing *ring)
{
    u32 previous;

    if (!ring || !ring->card)
        return -1;
    previous = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
#if TU_UNIT >= 27
    if (previous == ~0U)
        return -1; /* A wrapped generation could alias a retired ticket. */
#endif
    *tu_reg(ring, GPGPU_REG_GLOBAL_CTRL) = GPGPU_CTRL_RESET;
    mmio_mb();
    ring->generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    if (ring->generation != previous + 1U)
        return -1;
    mmio_acquire(); /* Reset acknowledgment precedes reuse/free of DMA pages. */
    ring->tail = 0;
    ring->next_seq = ((u64)ring->generation << 32) | 1U;
#if TU_UNIT >= 27
    ring->published_engine[TU_ENGINE_COPY] = 0;
    ring->published_engine[TU_ENGINE_COMPUTE] = 0;
    ring->retired_engine[TU_ENGINE_COPY] = 0;
    ring->retired_engine[TU_ENGINE_COMPUTE] = 0;
#endif
#if TU_UNIT >= 26
    ring->active_d2d_seq = 0;
    ring->active_d2d_generation = 0;
    ring->sticky_d2d_fault = false;
#endif
    return 0;
}
```

显式 Reset 读取并确认设备实际推进的 generation，再清软件序号和引擎票据。新代际 ACK 之前不能释放旧 DMA 页。generation 到上界时拒绝 wrap，避免旧票据重现同一标识。

## 运行与证明边界

U26 的 reference 与 development 分别以单卡、六卡运行，核对两端权限、重叠/alias 规则、GPUVA fault 与 D2D 数值。Reset 先确认设备 generation 和 quiet 再释放旧 DMA 页及映射引用；无法确认静止时保留隔离状态，不暗中当作成功。[U27](27-copy-compute-engines.md) 将 Copy 与 Compute 拆成独立接受队列，同时保留共享物理 Ring 的有界顺序窗口。
