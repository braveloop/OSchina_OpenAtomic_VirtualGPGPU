# U40：参数更新、排队版本与对象寿命

[U39](39-resident-indirect-buffers.md) 已让 GraphExec 持有 resident IB 并以受限 outer INDIRECT 启动；U40 为同拓扑参数更新增加两个私有版本 bank。每个 bank 独立持有参数 BO/GPUVA 与 IB 页，Job 排队时取得当前 bank 引用；更新只准备空闲 bank，成功后原子切换 active。已排队 V1 Job 继续用 V1，新 Launch 才取 V2；两 bank 都被引用则返回 BUSY，不覆盖在途参数。

## 模板、Exec、Version 和 Job 分层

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

这里先读 `TU_UAPI_OK` 的结果，再沿后段的 `tu_gpu_vm_graph_acquire` 追踪状态变化。GraphExec 销毁必须等待在途回放释放引用。返回码仍由原调用链向上层传播。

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

## 同拓扑更新与公开 handle 关闭

更新比较同索引节点的拓扑和资源身份，选择 inactive bank，先查 refs，再重编译；只有 ready 才切 active_bank。ExecDestroy 关闭 public_handle 后即刻使新 Launch stale，尚未完成的 Job 不受影响。

```c
int tu_graph_exec_update(TuTask *owner, u64 exec, u64 graph)
{
#if TU_UNIT >= 40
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
#if TU_UNIT >= 37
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

## 作业引用、Bank 绑定与最终 put

Job prepare 在接受 Stream FIFO 项时增加 Version 和 Exec 的 refs，而不是实际启动时才选择版本。完成路径销毁 Fence、放执行 hold、递减两个引用；最后一个 Job 完成后才允许已关闭 Exec 的实际释放。

```c
#if TU_UNIT >= 38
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

前一块处理到 `TU_UAPI_OK`，后一块由 `tu_graph_job_start` 推进下一步。更新写入非活跃 bank，排队版本继续读取旧 bank。已经取得的引用须按原对象寿命释放。

```c
int tu_graph_job_start(u64 handle)
{
    TuGraphJob *job = tu_graph_job_get(handle);
    TuGraphExec *exec;
    TuRing *ring;
    TuFence *fence;
    u64 fence_handle;
#if TU_UNIT >= 39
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
#if TU_UNIT >= 39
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
#if TU_UNIT >= 39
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
#if TU_UNIT >= 39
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

## Task、Primary 与 Reset 的收口

Task exit 先取消未启动 Stream 队尾，再等已启动作业安静，才释放 Graph owner。Primary/Device Reset 先做有在途 Job 的 preflight，再按 Scope 顺序销毁版本和模板；Resource epoch 使旧 handle 即使数值相同也不能跨 Reset 误用。

```c
int tu_graph_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
#if TU_UNIT >= 37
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
#if TU_UNIT >= 37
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
#if TU_UNIT >= 37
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
#if TU_UNIT >= 38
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
#if TU_UNIT >= 30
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

## V1/V2 数值和双 bank 固定测试

固定数值测试把 V1 输出写到 BO2，V2 写到 BO3。它先尝试不兼容更新并确认旧 Exec 保持可用；随后排队 V1、发布 V2、排队 V2，再尝试切回 V1，因 inactive bank 被引用而得到 BUSY。公开 Exec 销毁后新 Launch stale，但两张输出 BO 最终都含逐 lane 正确的加法值。接着用 Managed 映射作为 Kernel 参数，确认 Graph outer seq 出现在缺页等待、服务后同一 Warp 恢复并写出数值。最后再排入尚未启动的一次执行，走 Task-exit 使用的 `StreamCancelOwner → GraphDropOwner` 顺序，要求 Ring tail 不变、所有资源引用归零且旧 Exec handle stale。

```c
#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "graph.h"
#include "managed.h"
#include "module.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"

#define U40_PAGE 65536ULL
#define U40_WORDS 32U
#define U40_PROGRESS_LIMIT 20000000U

extern const u8 tu_gpu_module_add_start[], tu_gpu_module_add_end[];

typedef struct TuU40Fixture {
    TuTask owner;
    DmaBuffer bounce;
    u64 context;
    u64 bo[4];
    u64 va[4];
    u64 module;
    u64 function;
    u64 stream;
    u64 graph[2];
    u64 exec;
    u64 managed;
    u64 managed_va;
    u32 card;
} TuU40Fixture;

static TuU40Fixture tu_u40_fixture;
static TuTask tu_u40_foreign;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U40 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

```

`tu_bo_transfer_begin` 为本次图中的 Copy 节点取得 BO 在途引用，参数更新只能作用于空闲 bank。若这一准备返回错误，候选 bank 和已取得引用都要回滚。既有 Job 的 V1 参数继续保持。

```c
static int transfer(TuU40Fixture *fixture, u32 index, bool from_vram)
{
    TuBoTransfer token = {0};
    int status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                    fixture->bo[index], 0, fixture->bounce.phys_addr,
                    U40_WORDS * sizeof(u32), from_vram, &token);

    if (status != TU_UAPI_OK)
        return fail("transfer-begin", fixture->card, status);
    status = tu_bo_transfer_wait(&token);
    if (!token.quiet)
        return fail("transfer-not-quiet", fixture->card, status);
    tu_bo_transfer_end(&token);
    return status == TU_UAPI_OK ? 0 :
           fail("transfer-wait", fixture->card, status);
}

static int setup(TuU40Fixture *fixture, u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 image_bytes = (u32)(tu_gpu_module_add_end - tu_gpu_module_add_start);
    int status;

```

这里先读 `tu_gpu_module_add_start` 的结果，再沿后段的 `TU_MODULE_IMAGE_MAX` 追踪状态变化。GraphExec 销毁必须等待在途回放释放引用。返回码仍由原调用链向上层传播。

```c
    fixture->card = card;
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x4000U + card;
    if (!image_bytes || image_bytes > TU_MODULE_IMAGE_MAX ||
        (image_bytes & 3U) || dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("bounce", card, -1);
    status = tu_context_create(&fixture->owner, card, &fixture->context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    for (u32 i = 0; i < 4U; ++i) {
        fixture->va[i] = 0x40000ULL + (u64)i * U40_PAGE;
        status = tu_bo_create(&fixture->owner, fixture->context,
                              U40_PAGE, &fixture->bo[i]);
        if (status != TU_UAPI_OK)
            return fail("bo", card, status);
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  fixture->va[i], U40_PAGE,
                                  &fixture->va[i]);
        if (status != TU_UAPI_OK)
            return fail("gpuva", card, status);
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[i], fixture->bo[i], 0,
                               U40_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W);
        if (status != TU_UAPI_OK)
            return fail("map", card, status);
    }
    status = tu_module_load(&fixture->owner, fixture->context,
                 tu_gpu_module_add_start, image_bytes, 12U, 0U,
                 &fixture->module);
    if (status != TU_UAPI_OK)
        return fail("module", card, status);
    status = tu_module_function_get(&fixture->owner, fixture->module,
                                     main_name, &fixture->function);
    if (status != TU_UAPI_OK)
        return fail("function", card, status);
    status = tu_stream_create(&fixture->owner, fixture->context,
                              &fixture->stream);
    if (status != TU_UAPI_OK)
        return fail("stream", card, status);
    for (u32 lane = 0; lane < U40_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = 100U + lane + card;
    if (transfer(fixture, 0U, false))
        return -1;
    for (u32 lane = 0; lane < U40_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = 900U + 3U * lane;
    return transfer(fixture, 1U, false);
}

```

`TU_UAPI_OK` 表示当前 Graph 操作通过，但 `tu_graph_begin` 的捕获模板仍须满足 owner 与资源 epoch。Version 在 Launch 排队时固定，后续更新只切换未来 Launch 的 active bank。失败捕获或更新不改既有 Job。

```c
static int capture(TuU40Fixture *fixture, u32 output, u32 nodes,
                   u64 *graph)
{
    u32 args[3] = {(u32)fixture->va[0], (u32)fixture->va[1],
                   (u32)fixture->va[output]};
    int status = tu_graph_begin(&fixture->owner, fixture->context,
                                 fixture->stream);

    if (status != TU_UAPI_OK)
        return fail("begin", fixture->card, status);
    for (u32 i = 0; i < nodes; ++i) {
        status = tu_graph_capture_kernel(&fixture->owner,
                   fixture->context, fixture->stream, fixture->function,
                   args, sizeof(args), 1U, 32U, 0U);
        if (status != TU_UAPI_OK)
            return fail("capture", fixture->card, status);
    }
    status = tu_graph_end(&fixture->owner, fixture->stream, graph);
    return status == TU_UAPI_OK ? 0 : fail("end", fixture->card, status);
}

static int drain(TuU40Fixture *fixture)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U40_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, fixture->stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", fixture->card, -1);
    }
    return status == TU_UAPI_OK ? 0 : fail("terminal", fixture->card,
                                           status);
}

static int update_and_replay(TuU40Fixture *fixture)
{
    TuTask *foreign = &tu_u40_foreign;
    u64 incompatible = 0;
    int status;

```

`tu_graph_instantiate` 固定拓扑和首个 Version，外来 Task 的 `tu_u40_foreign` 请求须被 owner 校验拒绝。Update 只允许同节点种类、依赖、function 和资源身份的参数差异。非法更新不改变 active bank。

```c
    if (capture(fixture, 2U, 1U, &fixture->graph[0]) ||
        tu_graph_instantiate(&fixture->owner, fixture->graph[0],
                              &fixture->exec) != TU_UAPI_OK ||
        !fixture->exec)
        return fail("v1", fixture->card, -1);
    memset(foreign, 0, sizeof(*foreign));
    foreign->slot = 1U;
    foreign->generation = 0x40f0U + fixture->card;
    if (tu_graph_exec_destroy(foreign, fixture->exec) !=
            TU_UAPI_STALE ||
        tu_graph_exec_update(foreign, fixture->exec,
                              fixture->graph[0]) != TU_UAPI_STALE ||
        tu_graph_launch(foreign, fixture->exec,
                         fixture->stream) != TU_UAPI_STALE)
        return fail("foreign-owner", fixture->card, -1);
    if (capture(fixture, 3U, 2U, &incompatible))
        return -1;
    status = tu_graph_exec_update(&fixture->owner, fixture->exec,
                                   incompatible);
    if (status != TU_UAPI_STALE ||
        tu_graph_destroy(&fixture->owner, incompatible) != TU_UAPI_OK)
        return fail("failed-update", fixture->card, status);
    incompatible = 0;
    if (capture(fixture, 3U, 1U, &incompatible) ||
        tu_graph_test_set_edge(&fixture->owner, incompatible, 0U, 0U) !=
            TU_UAPI_OK)
        return fail("topology-setup", fixture->card, -1);
    status = tu_graph_exec_update(&fixture->owner, fixture->exec,
                                   incompatible);
    if (status != TU_UAPI_INVALID ||
        tu_graph_destroy(&fixture->owner, incompatible) != TU_UAPI_OK)
        return fail("topology-update", fixture->card, status);
    incompatible = 0;
    if (capture(fixture, 3U, 1U, &fixture->graph[1]))
        return -1;
    if (tu_graph_launch(&fixture->owner, fixture->exec,
                         fixture->stream) != TU_UAPI_OK)
        return fail("queued-v1", fixture->card, -1);
    status = tu_graph_exec_update(&fixture->owner, fixture->exec,
                                   fixture->graph[1]);
    if (status != TU_UAPI_OK)
        return fail("publish-v2", fixture->card, status);
    if (tu_graph_launch(&fixture->owner, fixture->exec,
                         fixture->stream) != TU_UAPI_OK)
        return fail("queued-v2", fixture->card, -1);
    status = tu_graph_exec_update(&fixture->owner, fixture->exec,
                                   fixture->graph[0]);
    if (status != TU_UAPI_BUSY)
        return fail("both-banks-busy", fixture->card, status);
```

前一块处理到 `TU_UAPI_BUSY`，后一块由 `tu_graph_exec_destroy` 推进下一步。更新写入非活跃 bank，排队版本继续读取旧 bank。已经取得的引用须按原对象寿命释放。

```c
    if (tu_graph_exec_destroy(&fixture->owner,
                               fixture->exec) != TU_UAPI_OK)
        return fail("destroy", fixture->card, -1);
    if (tu_graph_launch(&fixture->owner, fixture->exec,
                         fixture->stream) != TU_UAPI_STALE)
        return fail("destroy-stale", fixture->card, -1);
    fixture->exec = 0;
    if (drain(fixture))
        return -1;
    for (u32 output = 2U; output < 4U; ++output) {
        memset(fixture->bounce.cpu_addr, 0, U40_WORDS * sizeof(u32));
        if (transfer(fixture, output, true))
            return -1;
        for (u32 lane = 0; lane < U40_WORDS; ++lane)
            if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
                100U + lane + fixture->card + 900U + 3U * lane)
                return fail("version-value", fixture->card,
                            (int)(output * 32U + lane));
    }
    if (tu_graph_destroy(&fixture->owner,
                          fixture->graph[1]) != TU_UAPI_OK)
        return fail("v2-template-drop", fixture->card, -1);
    fixture->graph[1] = 0;
    return 0;
}

static int managed_replay(TuU40Fixture *fixture)
{
    TuManagedInfo info = {0};
    TuGpuWaitInfo wait = {0};
    TuRing *ring = tu_bo_device_ring(fixture->card);
    u64 root = 0, graph = 0, exec = 0;
    u32 args[3];
    u32 phase = 0;
    int status = TU_UAPI_NOT_READY;
    int result = -1;

```

`TU_UAPI_NOT_READY` 表示旧 Job 或资源仍在途，不能把其 bank 当成空闲。`tu_task_allocate_page` 创建的用户页也要通过 Pin 与任务寿命规则保护。最后引用退出前，GraphExec 私有页保持有效。

```c
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE,
                               &root) != 0)
        return fail("managed-root", fixture->card, -1);
    phase = 1;
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_managed_alloc(&fixture->owner, fixture->context,
                          TU_MANAGED_BLOCK_BYTES,
                          &fixture->managed,
                          &fixture->managed_va) != TU_UAPI_OK ||
        tu_managed_query(&fixture->owner, fixture->managed,
                          &info) != TU_UAPI_OK)
        return fail("managed-alloc", fixture->card, -1);
    phase = 2;
    for (u32 lane = 0; lane < U40_WORDS; ++lane)
        ((u32 *)info.ram_physical)[lane] = 0x4000U + lane + fixture->card;
    memset(fixture->bounce.cpu_addr, 0, U40_WORDS * sizeof(u32));
    if (transfer(fixture, 2U, false))
        goto done;
    phase = 3;
    args[0] = (u32)fixture->managed_va;
    args[1] = (u32)fixture->va[1];
    args[2] = (u32)fixture->va[2];
    phase = 4;
    if (tu_graph_begin(&fixture->owner, fixture->context,
                       fixture->stream) != TU_UAPI_OK)
        goto done;
    phase = 5;
    if (tu_graph_capture_kernel(&fixture->owner, fixture->context,
                    fixture->stream, fixture->function,
                    args, sizeof(args), 1U, 32U, 0U) != TU_UAPI_OK)
        goto done;
    phase = 6;
    if (tu_graph_end(&fixture->owner, fixture->stream,
                      &graph) != TU_UAPI_OK || !graph)
        goto done;
    phase = 7;
    if (tu_graph_instantiate(&fixture->owner, graph,
                              &exec) != TU_UAPI_OK || !exec)
        goto done;
    phase = 8;
    if (tu_graph_launch(&fixture->owner, exec,
                         fixture->stream) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK)
        goto done;
    phase = 9;
    for (u32 attempt = 0; attempt < U40_PROGRESS_LIMIT; ++attempt) {
        status = tu_gpu_vm_wait_query(&fixture->owner,
                    fixture->context, &wait);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
```

`TU_UAPI_NOT_READY` 使测试继续等待原 Job，`TU_UAPI_OK` 只能在对应 Version 的完成结果可见后接受。V1 的结果与 V2 参数分别由各自 bank 提供。更新不得把未完成 V1 的参数改写成 V2。

```c
    if (status != TU_UAPI_OK || wait.seqno != ring->next_seq - 1U ||
        wait.page != fixture->managed_va ||
        wait.access != TU_VM_ACCESS_R) {
        tu_puts("TU U40 WAIT status/seq/expected/page/access=");
        tu_print_hex((u64)(long)status);
        tu_puts("/");
        tu_print_hex(wait.seqno);
        tu_puts("/");
        tu_print_hex(ring->next_seq - 1U);
        tu_puts("/");
        tu_print_hex(wait.page);
        tu_puts("/");
        tu_print_hex(wait.access);
        tu_puts("\n");
        goto done;
    }
    phase = 10;
    if (tu_managed_free(&fixture->owner,
                         fixture->managed) != TU_UAPI_BUSY)
        goto done;
    phase = 11;
    if (tu_managed_gpu_fault_service(&fixture->owner,
                                      fixture->managed,
                                      &wait) != TU_UAPI_OK)
        goto done;
    phase = 12;
    if (drain(fixture))
        goto done;
    phase = 13;
    memset(fixture->bounce.cpu_addr, 0, U40_WORDS * sizeof(u32));
    if (transfer(fixture, 2U, true))
        goto done;
    phase = 14;
    for (u32 lane = 0; lane < U40_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
            0x4000U + lane + fixture->card + 900U + 3U * lane)
            goto done;
    result = 0;
done:
    if (exec && tu_graph_exec_destroy(&fixture->owner, exec) != TU_UAPI_OK)
        result = -1;
    if (graph && tu_graph_destroy(&fixture->owner, graph) != TU_UAPI_OK)
        result = -1;
    if (!result &&
        (tu_managed_cpu_fault(&fixture->owner,
                               fixture->managed_va, false) != TU_UAPI_OK ||
         tu_managed_free(&fixture->owner,
                          fixture->managed) != TU_UAPI_OK))
        result = -1;
    if (!result)
        fixture->managed = 0;
    return result ? fail("managed-replay", fixture->card, (int)phase) : 0;
}

```

`tu_devices` 用目标卡和 reset generation 限定本次 Job，`TU_UAPI_OK` 不能由另一卡或新代完成来满足。Reset 与取消使旧版本按原票据退出，再释放 Version 引用。新 bank 仅供之后 Launch 使用。

```c
static int queued_exit(TuU40Fixture *fixture)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card].bar[0].addr;
    u64 retired;
    u32 tail;
    int status;

    if (tu_graph_instantiate(&fixture->owner, fixture->graph[0],
                              &fixture->exec) != TU_UAPI_OK ||
        !fixture->exec)
        return fail("exit-instantiate", fixture->card, -1);
    /* Instantiate zeroes private parameter BOs through DMA.  Enqueue must
     * not submit either the active prefix or the queued suffix itself. */
    tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    retired = fixture->exec;
    status = tu_graph_launch(&fixture->owner, fixture->exec,
                              fixture->stream);
    if (status != TU_UAPI_OK)
        return fail("exit-active-launch", fixture->card, status);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("exit-active-enqueue-tail", fixture->card, -1);
    if (tu_stream_progress() != TU_UAPI_OK)
        return fail("exit-active-start", fixture->card, -1);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] == tail)
        return fail("exit-active-submit", fixture->card, -1);
    tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_graph_launch(&fixture->owner, fixture->exec,
                              fixture->stream);
    if (status != TU_UAPI_OK)
        return fail("exit-queued-launch", fixture->card, status);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("exit-queued-enqueue-tail", fixture->card, -1);
    status = tu_stream_cancel_owner(&fixture->owner);
    if (status != TU_UAPI_OK)
        return fail("exit-stream-cancel", fixture->card, status);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("exit-stream-cancel-tail", fixture->card, -1);
    status = tu_graph_drop_owner(&fixture->owner);
    if (status != TU_UAPI_BUSY || tu_stream_owner_quiet(&fixture->owner))
        return fail("exit-active-hold", fixture->card, status);
    for (u32 attempt = 0; attempt < U40_PROGRESS_LIMIT; ++attempt) {
        if (tu_stream_owner_quiet(&fixture->owner))
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("exit-active-progress", fixture->card, -1);
    }
    if (!tu_stream_owner_quiet(&fixture->owner))
        return fail("exit-active-timeout", fixture->card, -1);
    status = tu_graph_drop_owner(&fixture->owner);
    if (status != TU_UAPI_OK)
        return fail("exit-graph-drop", fixture->card, status);
    status = tu_graph_exec_destroy(&fixture->owner, retired);
    if (status != TU_UAPI_STALE)
        return fail("exit-stale", fixture->card, status);
    fixture->exec = 0;
    fixture->graph[0] = fixture->graph[1] = 0;
    return 0;
}

```

`tu_graph_exec_destroy` 关闭新 Launch 入口，已排队 Job 继续持有原 Version 与执行期 VM hold。`TU_UAPI_STALE` 拒绝后续旧 handle 解析，最后 Job 退休后才归还 BO/VA、IB 和静态资源。

```c
static int cleanup(TuU40Fixture *fixture)
{
    int result = 0;

    if (fixture->exec && tu_graph_exec_destroy(&fixture->owner,
                                                fixture->exec) != TU_UAPI_OK)
        result = -1;
    for (u32 i = 0; i < 2U; ++i)
        if (fixture->graph[i] &&
            tu_graph_destroy(&fixture->owner,
                              fixture->graph[i]) != TU_UAPI_OK)
            result = -1;
    if (fixture->managed) {
        if (tu_managed_cpu_fault(&fixture->owner,
                                  fixture->managed_va, false) != TU_UAPI_OK ||
            tu_managed_free(&fixture->owner,
                             fixture->managed) != TU_UAPI_OK)
            result = -1;
    }
    if (fixture->stream && tu_stream_destroy(&fixture->owner,
                                             fixture->stream) != TU_UAPI_OK)
        result = -1;
    if (fixture->module && tu_module_unload(&fixture->owner,
                                            fixture->module) != TU_UAPI_OK)
        result = -1;
    for (u32 i = 0; i < 4U; ++i) {
        if (fixture->va[i] &&
            tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                             fixture->va[i], U40_PAGE) != TU_UAPI_OK)
            result = -1;
        if (fixture->va[i] &&
            tu_gpuva_release(&fixture->owner, fixture->context,
                              fixture->va[i], U40_PAGE) != TU_UAPI_OK)
            result = -1;
        if (fixture->bo[i] &&
            tu_bo_destroy(&fixture->owner, fixture->context,
                           fixture->bo[i]) != TU_UAPI_OK)
            result = -1;
    }
    if (fixture->context && tu_context_destroy(&fixture->owner,
                                                fixture->context) != TU_UAPI_OK)
        result = -1;
    if (fixture->bounce.cpu_addr)
        dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    return result;
}

```

这里先读 `tu_task_release` 的结果，再沿后段的 `tu_test_unit40` 追踪状态变化。GraphExec 销毁必须等待在途回放释放引用。返回码仍由原调用链向上层传播。

```c
int tu_test_unit40(void)
{
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuU40Fixture *fixture = &tu_u40_fixture;
        int status;

        memset(fixture, 0, sizeof(*fixture));
        status = setup(fixture, card);
        if (!status)
            status = update_and_replay(fixture);
        if (!status)
            status = managed_replay(fixture);
        if (!status)
            status = queued_exit(fixture);
        if (cleanup(fixture) || status)
            return -1;
    }
    tu_puts("TU U40 CHECK immutable-v1=1 v2=1 busy-banks=1 destroy=1 owner=1 topology=1 managed=1 exit=1\n");
    return 0;
}
```

## RV64 stale 更新入口

```c
#include "runtime.h"

int main(int slot)
{
    (void)slot;
    if (tu_runtime_graph_exec_update(0, 0) != TU_UAPI_STALE ||
        tu_runtime_graph_exec_destroy(0) != TU_UAPI_STALE)
        return 40;
    return 0;
}
```

## 验收与外部对照

服务端以 `python3 examples/tutorial/build.py --unit 40 --profile reference` 构建，随后分别运行 `python3 examples/tutorial/run.py --unit 40 --profile reference --devices 1` 和 `--devices 6`。固定标记是 `TU U40 CHECK immutable-v1=1 v2=1 busy-banks=1 destroy=1 owner=1 topology=1 managed=1 exit=1`，累计标记应到 `TU UNIT PASS unit=40`；外层完整门禁预期为 `TU RUN PASS unit=40` 且 `markers=41`。development 只保留声明和 NOT_SUPPORTED/TODO，没有运行通过声明。

[U41](../part-09-multicard-observability/41-multi-device-contexts.md) 把 U40 的 Context/Version 身份扩展到六张设备卡，下一步先区分每卡 owner、epoch 与共享中断。U40 的旧 bank 在最后一个 Job 引用退出前保持参数和 IB 页，Reset 或取消只收口旧代工作，不借新 bank 完成原票据。[CUDA Graph 更新章节](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/cuda-graphs.html) 可对照后续 Launch 才看到更新的原则，本项目仍以双 bank/BUSY 合同为准。
