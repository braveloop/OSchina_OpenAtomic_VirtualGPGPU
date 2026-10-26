# 第43章：Graph更新与资源寿命实现

配套程序：U42；运行时使用 `UNIT=42`。

[U41](42-resident-indirect-buffers.md) 已让 GraphExec 持有 resident IB 并以受限 outer INDIRECT 启动；U42 为同拓扑参数更新增加两个私有版本 bank。每个 bank 独立持有参数 BO/GPUVA 与 IB 页，Job 排队时取得当前 bank 引用；更新只准备空闲 bank，成功后原子切换 active。已排队 V1 Job 继续用 V1，新 Launch 才取 V2；两 bank 都被引用则返回 BUSY，不覆盖在途参数。

## Graph四层对象

模板只有捕获的拓扑与值；Exec 复制结构并持有 Module、pin、BO、Context 静态引用；Version 固定参数和命令页；Job 持有一次执行的 Version 指针及执行期 VM hold。公开 ExecDestroy 仅关闭以后 Launch 可解析的代际 handle。若已有排队实例，Job 完成并执行最后一次 put 后才释放私有 BO/VA、IB 页和静态资源。这样用户销毁操作不会把已经接纳的执行变成悬空地址。

失败更新保持旧 active bank 未变。仅节点参数可不同：节点种类、依赖位图、function、Kernel 形状和 Copy 的资源身份必须一致。编译新 bank 中途失败时不发布它；下一次更新可以在闲置 bank 重试。两个 bank 都 busy 的状态不能通过覆盖来“优化”。

## Exec 的最终资源释放

释放顺序先要求无 Job 引用，再拆两个版本的私有 IB/映射/VA/BO，最后逐节点退还 BO Copy lease、pin 和 Module uses，末尾放掉 Context。任何释放失败都 fail-stop，而非悄悄发布可复用的 slot。

```c
static int tu_graph_version_release(TuGraphExec *exec,
                                     TuGraphVersion *version)
{
    int status = TU_UAPI_OK;

    if (version->refs)
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_GRAPH_SEGMENT_LIMIT; ++i)
        if (version->segments[i].page.cpu_addr) {
            dma_free_pages(&version->segments[i].page);
            version->segments[i].page = (DmaBuffer){0};
        }
    if (version->mapped) {
        status = tu_gpu_vm_module_unmap(exec->owner, exec->context_handle,
                                         version->param_va, 65536ULL);
        if (status != TU_UAPI_OK)
            return status;
        version->mapped = false;
    }
    if (version->param_va) {
        status = version->va_private ?
            tu_gpuva_module_release(exec->owner, exec->context_handle,
                                     version->param_va, 65536ULL) :
            tu_gpuva_release(exec->owner, exec->context_handle,
                              version->param_va, 65536ULL);
        if (status != TU_UAPI_OK)
            return status;
        version->param_va = 0;
    }
    if (version->param_bo) {
        status = version->bo_private ?
            tu_bo_graph_destroy(exec->owner, exec->context_handle,
                                 version->param_bo) :
            tu_bo_destroy(exec->owner, exec->context_handle,
                           version->param_bo);
        if (status != TU_UAPI_OK)
            return status;
        version->param_bo = 0;
    }
    memset(version, 0, sizeof(*version));
    return TU_UAPI_OK;
}

static int tu_graph_exec_release(TuGraphExec *exec)
{
    TuContext *context;
    u32 generation;
    int status;

```

`TU_UAPI_BUSY` 在两个版本 bank 都仍被 Job 引用时返回，当前 active 索引和排队版本保持原值。更新只写非活跃 bank 的参数 BO 与 IB 页，完成编译后才切换 active。准备失败撤销候选 bank，不覆盖 V1。

```c
    if (exec->job_refs)
        return TU_UAPI_BUSY;
    for (u32 bank = 0; bank < 2U; ++bank) {
        status = tu_graph_version_release(exec, &exec->banks[bank]);
        if (status != TU_UAPI_OK)
            return status;
    }
    for (u32 i = 0; i < exec->mapping_count; ++i)
        tu_gpu_vm_graph_release(exec->mappings[i]);
    for (u32 i = 0; i < exec->node_count; ++i) {
        TuGraphResource *resource = &exec->resources[i];

        if (resource->copy.active)
            tu_bo_copy_release(&resource->copy);
        if (resource->pin)
            tu_pin_put(resource->pin);
        if (resource->module)
            tu_module_graph_release(resource->module);
    }
    context = exec->context;
    generation = exec->generation;
    memset(exec, 0, sizeof(*exec));
    exec->generation = generation;
    if (context)
        tu_context_put(context);
    return TU_UAPI_OK;
}

static int tu_graph_hold_resources(TuGraphExec *exec)
{
    int status;

    for (u32 i = 0; i < exec->node_count; ++i) {
        TuGraphNode *node = &exec->topology[i];
        TuGraphResource *resource = &exec->resources[i];

        if (node->kind == TU_GRAPH_KERNEL) {
            status = tu_module_graph_acquire(exec->owner,
                         exec->context_handle, node->function,
                         node->param_bytes, node->grid, node->block,
                         node->shared_bytes, &resource->module,
                         &node->code_va);
            if (status == TU_UAPI_OK)
                for (u32 offset = 0; offset + sizeof(u32) <=
                     node->param_bytes; offset += sizeof(u32)) {
                    TuVmMapping *mapping = NULL;
                    u32 address;
                    bool duplicate = false;

```

编译 Kernel 节点时，`tu_module_graph_acquire` 先取得模块引用、验证启动几何，并给节点保存代码 GPUVA。随后编译器把参数快照按 32 位字检查：若某个值对应当前 Context 的 GPUVA 映射，就用 `tu_gpu_vm_graph_acquire` 保留这份映射，避免回放时底层 BO 已被释放。`NOT_READY` 表示该参数不是可取得的映射，代码继续检查其他参数；其它错误则中止本版编译。实例化或更新失败时，已取得的模块和映射引用要由候选版本清理路径退还。

```c
                    memcpy(&address, node->params + offset,
                            sizeof(address));
                    status = tu_gpu_vm_graph_acquire(exec->owner,
                                 exec->context, address, &mapping);
                    if (status == TU_UAPI_NOT_READY) {
                        status = TU_UAPI_OK;
                        continue;
                    }
                    if (status != TU_UAPI_OK)
                        break;
                    for (u32 held = 0; held < exec->mapping_count; ++held)
                        if (exec->mappings[held] == mapping)
                            duplicate = true;
                    if (duplicate)
                        tu_gpu_vm_graph_release(mapping);
                    else if (exec->mapping_count == TU_GPUVA_CAPACITY) {
                        tu_gpu_vm_graph_release(mapping);
                        status = TU_UAPI_NO_MEMORY;
                        break;
                    } else
                        exec->mappings[exec->mapping_count++] = mapping;
                }
        } else if (node->kind == TU_GRAPH_COPY) {
            u32 access = node->copy.direction == TU_BO_COPY_H2D ?
                         TU_HOST_ACCESS_READ : TU_HOST_ACCESS_WRITE;

            status = tu_pin_acquire(exec->owner, node->copy.pin,
                                    node->copy.host_offset,
                                    node->copy.bytes, access,
                                    &resource->pin);
            if (status == TU_UAPI_OK)
                status = tu_bo_graph_copy_acquire(exec->owner,
                          exec->context, node->copy.bo,
                          node->copy.bo_offset, node->copy.bytes,
                          &resource->copy);
        } else {
            return TU_UAPI_INVALID;
        }
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}
```

## 同拓扑更新与关闭

更新比较同索引节点的拓扑和资源身份，选择 inactive bank，先查 refs，再重编译；只有 ready 才切 active_bank。ExecDestroy 关闭 public_handle 后即刻使新 Launch stale，尚未完成的 Job 不受影响。

```c
int tu_graph_exec_update(TuTask *owner, u64 exec, u64 graph)
{
#if TU_HAS_UNIT_42
    TuGraphExec *target = tu_graph_exec_owned(owner, exec);
    TuGraph *source = tu_graph_owned(owner, graph);
    TuGraphVersion *version;
    u32 bank;
    int status;

    if (!target || !source || source->context != target->context ||
        source->node_count != target->node_count)
        return TU_UAPI_STALE;
    if (tu_context_resource_epoch(target->context) !=
        target->resource_epoch)
        return TU_UAPI_STALE;
    for (u32 i = 0; i < target->node_count; ++i) {
        const TuGraphNode *old = &target->topology[i];
        const TuGraphNode *next = &source->nodes[i];

        bool different = false;

        for (u32 word = 0; word < TU_GRAPH_DEP_WORDS; ++word)
            if (old->deps[word] != next->deps[word])
                different = true;
        if (old->kind == TU_GRAPH_COPY) {
            const u8 *a = (const u8 *)&old->copy;
            const u8 *b = (const u8 *)&next->copy;

            for (u32 byte = 0; byte < sizeof(old->copy); ++byte)
                if (a[byte] != b[byte])
                    different = true;
        }
        if (old->kind != next->kind ||
            old->function != next->function ||
            old->param_bytes != next->param_bytes ||
            old->grid != next->grid || old->block != next->block ||
            old->shared_bytes != next->shared_bytes ||
            different)
            return TU_UAPI_INVALID;
    }
    bank = target->active_bank ^ 1U;
    version = &target->banks[bank];
    if (version->refs)
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_GRAPH_SEGMENT_LIMIT; ++i)
        if (version->segments[i].page.cpu_addr) {
            dma_free_pages(&version->segments[i].page);
            version->segments[i] = (TuGraphSegment){0};
        }
    status = tu_graph_version_compile(target, version, source);
    if (status != TU_UAPI_OK)
        return status; /* The old active bank remains published. */
    target->active_bank = bank;
    return TU_UAPI_OK;
#else
    (void)owner; (void)exec; (void)graph;
    return TU_UAPI_NOT_SUPPORTED;
#endif
}

```

`TU_UAPI_NOT_SUPPORTED` 拒绝拓扑或参数类别变化，`tu_graph_exec_destroy` 只关闭公开 handle 并等待既有 Job。已提交 Version 的参数快照保持只读，下一次 Update 只能准备空闲 bank。最后引用退出后才释放旧 bank。

```c
int tu_graph_exec_destroy(TuTask *owner, u64 exec)
{
#if TU_HAS_UNIT_39
    TuGraphExec *target = tu_graph_exec_owned(owner, exec);

    if (!target)
        return TU_UAPI_STALE;
    target->public_handle = false;
    return target->job_refs ? TU_UAPI_OK : tu_graph_exec_release(target);
#else
    (void)owner; (void)exec;
    return TU_UAPI_NOT_SUPPORTED;
#endif
}
```

## 作业引用与Bank绑定

Job prepare 在接受 Stream FIFO 项时增加 Version 和 Exec 的 refs，而不是实际启动时才选择版本。完成路径销毁 Fence、放执行 hold、递减两个引用并执行最终 `put`；最后一个 Job 完成后才允许已关闭 Exec 的实际释放。

```c
#if TU_HAS_UNIT_40
static TuGraphJob *tu_graph_job_get(u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuGraphJob *job;

    if (!slot || slot > TU_GRAPH_JOB_CAPACITY || !generation)
        return NULL;
    job = &tu_graph_jobs[slot - 1U];
    return job->active && job->generation == generation ? job : NULL;
}

bool tu_graph_job_context_matches(u64 handle, TuContext *context)
{
    TuGraphJob *job = tu_graph_job_get(handle);

    return job && job->exec->context == context;
}

static int tu_graph_job_finish(TuGraphJob *job, int result)
{
    TuGraphExec *exec = job->exec;

    if (job->fence_handle) {
        if (tu_fence_destroy(job->owner, job->fence_handle) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        job->fence_handle = 0;
    }
    if (job->execution_hold) {
        tu_gpu_vm_hold_end(exec->context);
        job->execution_hold = false;
    }
    if (!job->version->refs || !exec->job_refs)
        panic("tutorial Graph version reference underflow");
    --job->version->refs;
    --exec->job_refs;
    job->result = result;
    job->state = TU_GRAPH_JOB_TERMINAL;
    if (!exec->public_handle && !exec->job_refs &&
        tu_graph_exec_release(exec) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return result;
}

```

`tu_graph_job_prepare` 在排队时取得当前 Version 引用，后续 Update 不得改写这份参数快照。Reset 或取消把旧 Job 带到失败/取消终态，再释放其 bank。只有匹配原 Job 的 Fence 完成才能发布成功。

```c
int tu_graph_job_prepare(TuTask *owner, u64 handle,
                          u64 *job_handle, u32 *device)
{
    TuGraphExec *exec = tu_graph_exec_owned(owner, handle);
    TuGraphJob *job = NULL;
    TuContext *current;
    TuGraphVersion *version;
    int status;

    if (!job_handle || !device)
        return TU_UAPI_INVALID;
    *job_handle = 0;
    if (!exec)
        return TU_UAPI_STALE;
    status = tu_context_acquire(owner, exec->context_handle, &current);
    if (status != TU_UAPI_OK)
        return status;
    status = current == exec->context &&
             tu_context_resource_epoch(current) == exec->resource_epoch ?
             TU_UAPI_OK : TU_UAPI_STALE;
    tu_context_put(current);
    if (status != TU_UAPI_OK)
        return status;
    version = &exec->banks[exec->active_bank];
    if (!version->ready || version->refs == ~0U ||
        exec->job_refs == ~0U)
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_GRAPH_JOB_CAPACITY; ++i)
        if (!tu_graph_jobs[i].active &&
            tu_graph_jobs[i].generation != ~0U) {
            job = &tu_graph_jobs[i];
            break;
        }
    if (!job)
        return TU_UAPI_NO_MEMORY;
    u32 generation = job->generation + 1U;

    *job = (TuGraphJob){.exec = exec, .version = version,
                        .owner = owner, .generation = generation,
                        .active = true};
    ++version->refs;
    ++exec->job_refs;
    *job_handle = ((u64)generation << 32) |
                  (u32)(job - tu_graph_jobs + 1U);
    *device = exec->device;
    return TU_UAPI_OK;
}

```

排队时，`TuGraphJob` 固定 `exec` 和当前 `version` 指针，分别增加版本引用和 Exec 的作业引用，再把代际与槽号组合成 Job handle。这个 handle 让稍后的 `tu_graph_job_start` 找回同一份版本；即使管理员已在另一 bank 编译更新，已排队 Job 仍使用入队时的参数和 IB 页。Job 开始前还要取得对应 Context 的 VM 保持条件；若设备忙，返回 BUSY，引用仍留在 Job 上等待重试。只有 Job 终结或取消清理时才能减少这些引用。

```c
int tu_graph_job_start(u64 handle)
{
    TuGraphJob *job = tu_graph_job_get(handle);
    TuGraphExec *exec;
    TuRing *ring;
    TuFence *fence;
    u64 fence_handle;
#if TU_HAS_UNIT_41
    u32 revoked_mask = 0;
#endif
    int status;

    if (!job || job->state != TU_GRAPH_JOB_PREPARED)
        return TU_UAPI_STALE;
    exec = job->exec;
    ring = tu_bo_device_ring(exec->device);
    status = tu_gpu_vm_hold_begin(exec->context);
    if (status == TU_UAPI_BUSY)
        return status;
    if (status != TU_UAPI_OK) {
        (void)tu_graph_job_finish(job, status);
        return TU_UAPI_OK;
    }
    job->execution_hold = true;
    status = tu_fence_reserve(job->owner, exec->context_handle,
                              &fence, &fence_handle);
    if (status == TU_UAPI_BUSY) {
        tu_gpu_vm_hold_end(exec->context);
        job->execution_hold = false;
        return status;
    }
    if (status != TU_UAPI_OK) {
        (void)tu_graph_job_finish(job, status);
        return TU_UAPI_OK;
    }
#if TU_HAS_UNIT_41
    status = tu_managed_submit_begin(job->owner, exec->context_handle,
                                      &revoked_mask);
    if (status != TU_UAPI_OK) {
        tu_fence_abort_reserved(fence);
        if (status == TU_UAPI_BUSY) {
            tu_gpu_vm_hold_end(exec->context);
            job->execution_hold = false;
            return status;
        }
        (void)tu_graph_job_finish(job, status);
        return TU_UAPI_OK;
    }
    GPGPUCommand outers[TU_GRAPH_SEGMENT_LIMIT] = {0};

```

`tu_context_slot` 核对 GraphExec 所属 Task、Context 与 resource epoch，旧代对象不能选中新 bank。ExecDestroy 关闭公开 handle 后，已排队 Job 仍持有 Version。最后一次 Job put 且设备 quiet 后才释放参数 BO/VA 和 IB 页。

```c
    for (u32 i = 0; i < job->version->segment_count; ++i) {
        TuGraphSegment *segment = &job->version->segments[i];

        outers[i].version = GPGPU_CMD_VERSION;
        outers[i].opcode = GPGPU_CMD_INDIRECT;
        outers[i].kernel_addr = segment->page.phys_addr;
        outers[i].grid_dim[0] = segment->count;
        outers[i].flags = GPGPU_CMD_FLAG_VM |
                          tu_context_slot(exec->context);
        if (segment->engine == TU_ENGINE_COPY)
            outers[i].flags |= TU_CMD_FLAG_GRAPH_COPY;
    }
    status = tu_ring_submit_graph_batch(ring, outers,
                    job->version->segment_count, &job->seqno);
    tu_managed_submit_end(job->owner, exec->context_handle,
                           revoked_mask, status == TU_UAPI_OK,
                           status == TU_UAPI_OK ? job->seqno : 0);
#else
    status = tu_ring_submit(ring, &job->version->commands[0],
                            &job->seqno) == 0 ? TU_UAPI_OK : TU_UAPI_BUSY;
    job->cursor = 0;
#endif
    if (status == TU_UAPI_BUSY) {
        tu_fence_abort_reserved(fence);
        tu_gpu_vm_hold_end(exec->context);
        job->execution_hold = false;
        return status;
    }
    if (status != TU_UAPI_OK) {
        tu_fence_abort_reserved(fence);
        (void)tu_graph_job_finish(job, status);
        return TU_UAPI_OK;
    }
    job->state = TU_GRAPH_JOB_SUBMITTED;
#if TU_HAS_UNIT_41
    tu_fence_arm_ring(fence, ring, job->seqno);
    job->fence_handle = fence_handle;
    job->execution_hold = false; /* Ring Fence owns the VM hold now. */
#else
    tu_fence_abort_reserved(fence);
#endif
    return TU_UAPI_OK;
}

int tu_graph_job_poll(u64 handle)
{
    TuGraphJob *job = tu_graph_job_get(handle);
    int status;

```

`tu_graph_job_get` 读取已排队 Job 的 Version 指针，旧 bank 参数在其退休前保持不可改写。若 handle 已关闭则新 Launch 返回 `TU_UAPI_STALE`，但既有 Job 仍按原快照执行。更新只影响之后接受的 Launch。

```c
    if (!job)
        return TU_UAPI_STALE;
    if (job->state == TU_GRAPH_JOB_TERMINAL)
        return job->result;
    if (job->state == TU_GRAPH_JOB_PREPARED)
        return TU_UAPI_NOT_READY;
#if TU_HAS_UNIT_41
    status = tu_fence_observe_ring(job->owner, job->fence_handle);
#else
    status = tu_ring_poll(tu_bo_device_ring(job->exec->device), job->seqno);
    if (status == TU_UAPI_OK &&
        ++job->cursor < job->version->command_count) {
        status = tu_ring_submit(tu_bo_device_ring(job->exec->device),
                    &job->version->commands[job->cursor],
                    &job->seqno) == 0 ? TU_UAPI_NOT_READY : TU_UAPI_BUSY;
        if (status == TU_UAPI_BUSY) {
            --job->cursor;
            return TU_UAPI_NOT_READY;
        }
    }
#endif
    if (status == TU_UAPI_NOT_READY)
        return status;
    return tu_graph_job_finish(job, status);
}

int tu_graph_job_reap(u64 handle, int *result)
{
    TuGraphJob *job = tu_graph_job_get(handle);

    if (!job || !result)
        return TU_UAPI_INVALID;
    if (job->state != TU_GRAPH_JOB_TERMINAL)
        return TU_UAPI_BUSY;
    *result = job->result;
    job->active = false;
    return TU_UAPI_OK;
}

int tu_graph_job_cancel(u64 handle)
{
    TuGraphJob *job = tu_graph_job_get(handle);

    if (!job)
        return TU_UAPI_STALE;
    if (job->state != TU_GRAPH_JOB_PREPARED)
        return TU_UAPI_BUSY;
    (void)tu_graph_job_finish(job, TU_UAPI_CANCELLED);
    job->active = false;
    return TU_UAPI_OK;
}
#endif
```

## Task与Primary复位

Task exit 先取消未启动 Stream 队尾，再等已启动作业安静，才释放 Graph owner。Primary/Device Reset 先做有在途 Job 的 preflight，再按 Scope 顺序销毁版本和模板；Resource epoch 使旧 handle 即使数值相同也不能跨 Reset 误用。

```c
int tu_graph_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_39
    for (u32 i = 0; i < TU_GRAPH_EXEC_CAPACITY; ++i) {
        TuGraphExec *exec = &tu_graph_execs[i];

        if (!exec->active || exec->owner_slot != owner->slot ||
            exec->owner_generation != owner->generation)
            continue;
        if (exec->job_refs)
            return TU_UAPI_BUSY;
        if (tu_graph_exec_release(exec) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
#endif
    for (u32 i = 0; i < TU_GRAPH_CAPACITY; ++i)
        if (tu_graphs[i].active && tu_graphs[i].owner_slot == owner->slot &&
            tu_graphs[i].owner_generation == owner->generation)
            tu_graph_release(&tu_graphs[i]);
    return TU_UAPI_OK;
}

int tu_graph_scope_preflight(TuContext *context)
{
#if TU_HAS_UNIT_39
    for (u32 i = 0; i < TU_GRAPH_EXEC_CAPACITY; ++i)
        if (tu_graph_execs[i].active &&
            tu_graph_execs[i].context == context &&
            tu_graph_execs[i].job_refs)
            return TU_UAPI_BUSY;
#else
    (void)context;
#endif
    return TU_UAPI_OK;
}

int tu_graph_scope_drop(TuContext *context)
{
#if TU_HAS_UNIT_39
    for (u32 i = 0; i < TU_GRAPH_EXEC_CAPACITY; ++i)
        if (tu_graph_execs[i].active &&
            tu_graph_execs[i].context == context &&
            tu_graph_exec_release(&tu_graph_execs[i]) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
#endif
    for (u32 i = 0; i < TU_GRAPH_CAPACITY; ++i)
        if (tu_graphs[i].active && tu_graphs[i].context == context)
            tu_graph_release(&tu_graphs[i]);
    return TU_UAPI_OK;
}
```

## Stream 队尾取消

> **示意片段**：说明 Graph 更新失败后按 Stream 后缀取消未启动项并释放引用。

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
#if TU_UNIT >= 40
    else if (entry->kind == TU_STREAM_ENTRY_GRAPH) {
        if (tu_graph_job_cancel(entry->job) != TU_UAPI_OK)
            panic("tutorial queued Graph cancel failed");
    }
#endif
    else if (tu_module_job_cancel(entry->job) != TU_UAPI_OK)
        panic("tutorial queued Job cancel failed");
}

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

```

`tu_stream_cancel_entry` 对尚未开始的 Graph Job 释放其 Version 引用，已启动 Job 则等待设备终态。FREE 控制项另按 Pool 块 owner 和前缀处理，不能与 Graph bank 清理混合。Reset 后旧 bank 不借新版本完成原 ticket。

> **示意片段**：说明 Graph 更新失败后按 Stream 后缀取消未启动项并释放引用。

```c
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

## 更新与寿命检查

Graph 模板、Exec、Version Bank 与排队 Job 分别持有自己的引用。入队时 Job 固定 active Bank；更新先在 inactive Bank 完整编译，若该 Bank `refs > 0` 返回 `BUSY`，失败保持旧 active Bank 原样。关闭公开 Exec handle 后，已接纳 Job 继续执行；最后一个 Job `put` 才释放 Exec 与两 Bank 的资源。

| 检查 | 预期 |
|---|---|
| 双版本回放 | 旧 Job 用旧参数，新 Job 用新参数，各自数值一致 |
| 在途引用与关闭 | inactive Bank 忙时更新拒绝；关闭 handle 不撤销旧 Job |
| 编译失败与 TaskExit | 旧 active 不变，引用和资源最终归还 |

单卡和六卡均核对 Bank、Job 与 owner 的寿命边界。

## 验收与外部对照

固定标记 `TU U42 CHECK immutable-v1=1 v2=1 busy-banks=1 destroy=1 owner=1 topology=1 managed=1 exit=1` 对应旧版不变、新版数值与引用归还；外层还核对 `TU UNIT PASS unit=42`、`TU RUN PASS unit=42` 和 `markers=43`。

[U43](../part-09-multicard-observability/44-multi-device-contexts.md) 把 U42 的 Context/Version 身份扩展到六张设备卡，下一步先区分每卡 owner、epoch 与共享中断。U42 的旧 bank 在最后一个 Job 引用退出前保持参数和 IB 页，Reset 或取消只收口旧代工作，不借新 bank 完成原票据。[CUDA Graph 更新章节](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/cuda-graphs.html) 可对照后续 Launch 才看到更新的原则，本项目仍以双 bank/BUSY 合同为准。

## Development 复现

`run` 先构建本章 development profile，再启动固定程序；以下两档分别覆盖单卡和六卡。

```bash
make -C examples/tutorial run UNIT=42 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=42 PROFILE=development DEVICES=6
```

单卡检查本章的局部状态、数值与错误边界。六卡沿同一机制逐卡核对对象身份和完成结果。通过与否以本次构建和运行输出为准。
