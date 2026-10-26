# 第27章：异步VM_BIND实现

配套程序：U26；运行时使用 `UNIT=26`。

U25 的影子页表绑定在调用返回前完成；U26 保留同步路径，另外接受一个可依赖输入 Fence 的异步绑定。接受返回的是有 owner 与 Context 身份的输出 Fence，页表根只有在输入终态、相关设备工作静止和旧代引用安全时才发布。Fence 查询、销毁和 Task 退出都必须遵守这段未完成寿命。

GPUVM 持有 shadow 页表和输入 Fence 依赖，Ring/Fence 持有真实设备序号，BO backing 在相关 DMA quiet 前继续受引用保护。`u26.c`、用户 ELF 与 `bind_dependency.S` 分别观察接受返回、依赖完成和后续访问；未发布时旧根继续可用。实现时沿这些身份与状态变化核对同名 `development/` 模块，避免让 Fence Query 误触发全局进度。

## 源码文件与输入边界

Fence 持有输出完成状态，GPUVM 持有影子页表和 input 依赖，Ring 负责真实设备序号；BO 的 backing 引用仍不能在 DMA 未静止时释放。以下路径指向当前完整参考源码。

- `kernel/fence.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/fence.h>`
- `kernel/fence.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/fence.c>`
- `kernel/ring.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/ring.c>`
- `kernel/bo.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/bo.c>`
- `kernel/gpu_vm.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/gpu_vm.h>`
- `kernel/gpu_vm.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/gpu_vm.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`

异步“已接受”与“已发布页表”是两个时点。下面代码按函数说明这些时点，不能用一个成功的 UAPI 返回码省略后续 Fence 轮询或目标 Context 的资源保活。

## 建立有身份的输出 Fence

输出句柄必须在拷回给用户前预留，若输出指针不可写，准备阶段应撤销预留而不是留下一个无人可观察的工作。输入 Fence 也需在受理时获取强引用。

### 栅栏预留与接管

```c
int tu_fence_reserve_adopt(TuTask *owner, TuContext *context,
                           TuFence **token, u64 *handle)
{
    TuFence *fence = NULL;
    TuRing *ring;
    u32 device;

    if (!owner || !context || !token || !handle)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_FENCE_CAPACITY; ++i) {
        if (!tu_fences[i].active &&
            tu_fences[i].slot_generation != ~0U) {
            fence = &tu_fences[i];
            break;
        }
    }
    if (!fence) {
        return TU_UAPI_NO_MEMORY;
    }
    device = tu_context_device(context);
    ring = tu_bo_device_ring(device);
    if (!ring) {
        return TU_UAPI_NOT_READY;
    }
    *fence = (TuFence){.context = context,
                       .slot_generation = fence->slot_generation + 1U,
                       .owner_slot = owner->slot,
                       .owner_generation = owner->generation,
                       .device_generation = ring->generation,
                       .state = TU_FENCE_PENDING,
                       .result = TU_UAPI_NOT_READY,
                       .kind = TU_FENCE_RESERVED,
                       .active = true};
    *token = fence;
    *handle = ((u64)fence->slot_generation << 32) |
              (u32)(fence - tu_fences + 1U);
    return TU_UAPI_OK;
}
```

预留入口把 owner、调用方已经取得引用的 Context 和当前代际写进空 Fence 槽。`reserve_adopt` 接管这份 Context 引用，不再自行 acquire；外层 `reserve` 包装入口才负责 acquire，并在预留失败时归还。容量不足返回 NO_MEMORY，不偷用旧句柄槽位；尚未 arm 的预留可在 copyout 失败时撤销。

```c
void tu_fence_arm_ring(TuFence *token, TuRing *ring, u64 seqno)
{
    if (!token || !token->active || token->kind != TU_FENCE_RESERVED ||
        !ring)
        panic("tutorial fence ring arm");
    token->ring = ring;
    token->seqno = seqno;
    token->kind = TU_FENCE_RING;
}
```

Ring 类型的 Fence 绑定实际设备序号，之后的查询不再依赖调用者临时传入的 seqno。它只关联本次提交的 Ring 与 Reset 代际，不把另一个 Context 的完成当成自己的终态。绑定页表的输出 Fence 则走独立状态，不能混用两个完成域。

```c
int tu_fence_query(TuTask *owner, u64 handle, u32 *state, int *result)
{
    TuFence *fence = tu_fence_owned(owner, handle);

    if (!fence)
        return TU_UAPI_STALE;
    if (!state || !result)
        return TU_UAPI_INVALID;
    *state = fence->state;
    *result = fence->result;
    return TU_UAPI_OK;
}
```

查询先验证 owner 和句柄代际，再返回 pending、成功或失败。pending 不表示设备空闲，只表示这个 Fence 尚不能宣布终态。调用方在销毁前还须考虑其他已接受依赖持有的引用。

```c
int tu_fence_destroy(TuTask *owner, u64 handle)
{
    TuFence *fence = tu_fence_owned(owner, handle);

    if (!fence)
        return TU_UAPI_STALE;
    if (fence->state == TU_FENCE_PENDING || fence->internal_refs)
        return TU_UAPI_BUSY;
    tu_context_put(fence->context);
    fence->context = NULL;
    fence->active = false;
    return TU_UAPI_OK;
}
```

Fence 仍为 PENDING 或内部引用未退时，Destroy 返回 BUSY，记录和 Context 强引用都保持原样。只有终态且内部引用为零，才 put Context 并使句柄槽失效。重复或 foreign 句柄返回 STALE，不会撤销设备已接受的工作。

## Ring 完成与外部对象保持

设备完成序号是 Fence 的证据之一，但故障和 Reset 使“头尾相等”不足以证明对象可以释放。BO 传输页也须等明确 quiet 后退引用。

### 命令环轮询

以下命令环示意保留旧排序时期的 D2D 条件门控；现行源码按 `TU_HAS_UNIT_35` 启用该分支，不能复制旧 `TU_UNIT` 条件。

> **示意片段**：命令环轮询 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
int tu_ring_poll(TuRing *ring, u64 seqno)
{
    u32 generation;
    u32 status;
    u32 error;
    u64 fault;
    u64 completed;

    if (!ring || !ring->card)
        return TU_UAPI_INVALID;
    generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    status = *tu_reg(ring, GPGPU_REG_GLOBAL_STATUS);
    error = *tu_reg(ring, GPGPU_REG_ERROR_STATUS);
    fault = tu_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                      GPGPU_REG_FAULT_SEQ_HI);
    completed = tu_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                          GPGPU_REG_COMPLETED_SEQ_HI);
    if (generation != (u32)(seqno >> 32)) {
        mmio_acquire(); /* Reset ACK follows worker join and BH cancellation. */
        return TU_UAPI_STALE;
    }
#if TU_UNIT >= 28
    if (ring->active_d2d_seq == seqno &&
        ring->active_d2d_generation == generation) {
        if (error || fault)
            ring->sticky_d2d_fault = true;
        if (!(status & GPGPU_STATUS_BUSY) &&
            (error || fault || completed >= seqno))
            ring->active_d2d_seq = 0;
    }
#endif
    if (ring->generation != generation || error || fault) {
        if (status & GPGPU_STATUS_BUSY)
            return TU_UAPI_NOT_READY;
        mmio_acquire(); /* A sticky fault is terminal only after worker quiet. */
        return TU_UAPI_EXECUTION;
    }
    if (completed < seqno)
        return TU_UAPI_NOT_READY;
    mmio_acquire();
    return TU_UAPI_OK;
}
```

轮询读取真实 completed、fault 和 Reset generation，区分尚未完成、已完成与旧代失效。故障不能推进成功完成前缀越过 fault seqno。它不隐式清 Ring 错误，调用方必须分别处理失败状态和资源寿命。

```c
int tu_fence_observe_ring(TuTask *owner, u64 handle)
{
    TuFence *fence = tu_fence_owned(owner, handle);
    int status;

    if (!fence || fence->kind != TU_FENCE_RING)
        return TU_UAPI_STALE;
    if (fence->state != TU_FENCE_PENDING)
        return fence->result;
    status = tu_fence_poll_ring(fence);
    if (status != TU_UAPI_NOT_READY)
        tu_fence_finish(fence, status);
    return status;
}
```

观察入口把硬件轮询结果映射到本 Fence 的 pending 或终态。只有对应序号和设备代际都匹配才可宣布成功，不能借更高的无关序号跨越故障。错误结果被保存在票据中供后续 Query 与清理一致读取。

```c
int tu_fence_progress(void)
{
    for (u32 i = 0; i < TU_FENCE_CAPACITY; ++i) {
        TuFence *fence = &tu_fences[i];
        int status;

        if (!fence->active || fence->state != TU_FENCE_PENDING ||
            fence->kind != TU_FENCE_RING)
            continue;
        status = tu_fence_poll_ring(fence);
        if (status != TU_UAPI_NOT_READY)
            tu_fence_finish(fence, status);
    }
    return tu_gpu_vm_async_progress();
}
```

推进以 Fence 自身状态为准；Query 只读取缓存结果，实际进度由这里的 poll 路径取得。执行 hold 可在真实终态退还，但 Fence 持有的 Context 强引用继续保存到 Destroy。结果锁定后，重复查询不会重新执行或改写 owner 身份。

```c
int tu_bo_transfer_wait(TuBoTransfer *transfer)
{
    if (!transfer || !transfer->submitted || !transfer->bo)
        return TU_UAPI_INVALID;
    if (tu_ring_wait(transfer->ring, transfer->seqno) == 0) {
        transfer->quiet = true;
        return TU_UAPI_OK;
    }
#if TU_HAS_UNIT_35
    if (tu_ring_recover(transfer->ring) == 0)
#else
    if (tu_ring_init(transfer->ring, transfer->ring->card,
                     transfer->ring->offset,
                     transfer->ring->entries) == 0)
#endif
        transfer->quiet = true;
    return TU_UAPI_EXECUTION;
}
```

受信 BO 传输等待设备票据到终态，并记录 DMA 页是否确已静止。返回错误码与 quiet 位是两个不同输出：失败但可能仍访问页时不能释放 bounce 或 BO。调用方必须先判断静止，再配对 transfer_end。

## 异步绑定接受与依赖推进

准备阶段完整预检批次和输入 Fence，保留影子页表所需资源，但不立即切根。真正执行由安全点观察输入完成与设备静止条件后触发。

### GPU VM异步准备

```c
int tu_gpu_vm_async_prepare(TuTask *owner, u64 context_handle,
                            const TuVmBindOp *ops, u32 count,
                            u64 input_handle, TuFence **output,
                            u64 *out_handle)
{
    TuContext *context;
    TuFence *input = NULL;
    TuFence *ticket;
    TuVmSpace *old;
    int status;

    if (!owner || !ops || !output || !out_handle || !count ||
        count > TU_VM_BIND_MAX_OPS)
        return TU_UAPI_INVALID;
    status = tu_vm_bind_syntax(ops, count);
    if (status != TU_UAPI_OK)
        return status;
    if (tu_vm_bind_busy)
        return TU_UAPI_BUSY;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    old = &tu_vm_spaces[tu_context_slot(context)];
    if (old->unsafe || old->poisoned ||
        (old->allocated && old->context != context)) {
        status = TU_UAPI_BUSY;
        goto put_context;
    }
    if (input_handle) {
        status = tu_fence_input_acquire(owner, input_handle, context,
                                        &input);
        if (status != TU_UAPI_OK)
            goto put_context;
    }
#if TU_HAS_UNIT_30
    if (tu_stream_device_busy(tu_context_device(context))) {
        if (input)
            tu_fence_input_put(input);
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    tu_vm_bind_busy = true;
    memset(tu_vm_bind_new, 0, sizeof(tu_vm_bind_new));
    memset(tu_vm_bind_pending, 0, sizeof(tu_vm_bind_pending));
    status = tu_vm_bind_prepare(owner, context_handle, ops, count, context);
    if (status != TU_UAPI_OK)
        goto release_prepared;
    tu_vm_bind_shadow = (TuVmSpace){.context = context,
                                   .device = tu_context_device(context)};
#if TU_HAS_UNIT_17
    tu_vm_bind_shadow.pool_touched = old->pool_touched;
#endif
    status = tu_vm_reserve(&tu_vm_bind_shadow, context);
    if (status != TU_UAPI_OK)
        goto release_prepared;
    status = tu_fence_reserve_adopt(owner, context, &ticket, out_handle);
    if (status != TU_UAPI_OK)
        goto release_prepared;
    tu_vm_async = (TuAsyncBind){.owner = owner, .context = context,
```

准备先做语法、owner 与 Context 检查，输入 Fence 若存在则取得同 Context 引用。当前空间 unsafe、poisoned 或已有另一批在途时拒绝，不改可见页表。后继阶段的 Stream busy 守卫只在对应 `TU_HAS_UNIT_xx` 能力启用时编入。

```c
                                .input = input, .output = ticket,
                                .context_handle = context_handle,
                                .owner_slot = owner->slot,
                                .owner_generation = owner->generation,
                                .state = TU_ASYNC_PREPARED};
    *output = ticket;
    return TU_UAPI_OK;

release_prepared:
    if (tu_vm_bind_shadow.allocated) {
        if (tu_bo_backing_free(tu_vm_bind_shadow.device,
                                tu_vm_bind_shadow.root,
                                TU_VM_PT_BYTES) != TU_UAPI_OK)
            panic("tutorial async prepare PT release failed");
        dma_free_pages(&tu_vm_bind_shadow.bounce);
    }
    tu_vm_bind_release_pending();
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_bind_new[i])
            tu_vm_release_mapping(&tu_vm_bind_result[i]);
    tu_vm_bind_shadow = (TuVmSpace){0};
    tu_vm_bind_busy = false;
    if (input)
        tu_fence_input_put(input);
put_context:
    tu_context_put(context);
    return status;
}
```

映射对象预检后，准备独立影子根和输出 Fence，并在静态状态机记录 owner generation。成功返回仍只是 PREPARED，UAPI 需要先把句柄安全写给用户才 arm。任何准备失败都退临时 BO/GPUVA/Fence 引用，旧根不被切换。

```c
void tu_gpu_vm_async_arm(TuFence *output)
{
    if (tu_vm_async.state != TU_ASYNC_PREPARED ||
        tu_vm_async.output != output)
        panic("tutorial async arm state");
    tu_fence_arm_bind(output);
    tu_vm_async.state = TU_ASYNC_WAIT_DEP;
}
```

输出句柄已交付后才把 PREPARED 转为 WAIT_DEP，并将输出 Fence 置于可观察 pending。状态与票据身份不匹配属于内核协议错误，会直接 fail-stop。arm 不 DMA 写 PTE，也不等待输入 Fence。

```c
int tu_gpu_vm_async_progress(void)
{
    TuAsyncBind *pending = &tu_vm_async;
    TuContext *current;
    int status;

    if (pending->state != TU_ASYNC_WAIT_DEP)
        return TU_UAPI_OK;
    if (pending->input &&
        tu_fence_state(pending->input) == TU_FENCE_PENDING)
        return TU_UAPI_OK;
    if (pending->input &&
        tu_fence_state(pending->input) == TU_FENCE_FAILED) {
        tu_vm_async_discard(tu_fence_result(pending->input), true);
        return TU_UAPI_OK;
    }
    if (tu_gpu_vm_external_busy(pending->context))
        return TU_UAPI_OK;
#if TU_HAS_UNIT_30
    if (tu_stream_device_busy(tu_context_device(pending->context)))
        return TU_UAPI_OK;
#endif
    status = tu_context_acquire(pending->owner,
                                pending->context_handle, &current);
    if (status != TU_UAPI_OK) {
        tu_vm_async_discard(status, true);
        return TU_UAPI_OK;
    }
    tu_context_put(current);
    pending->state = TU_ASYNC_COMMITTING;
    status = tu_vm_bind_execute(pending->owner, pending->context_handle,
                                pending->context, true);
    if (pending->input)
        tu_fence_input_put(pending->input);
    pending->input = NULL;
    tu_fence_finish(pending->output, status);
    if (tu_vm_bind_busy) {
        /* Poison/unsafe or retained old PT: keep the static owner record. */
        return TU_UAPI_EXECUTION;
    }
    tu_vm_async = (TuAsyncBind){0};
    return TU_UAPI_OK;
}
```

推进先查询输入 Fence 终态；仍 pending 就保持影子资源与输出票据。输入失败或 owner epoch 失效时，将同一失败结果传给输出，不执行切根。依赖成功且外部工作已静止后才调用影子执行，输出 Fence 保存实际发布结论。

```c
static void tu_vm_async_discard(int result, bool armed)
{
    TuAsyncBind pending = tu_vm_async;
    TuVmSpace *shadow = &tu_vm_bind_shadow;

    if (shadow->allocated) {
        /* Accept did not submit DMA: no old device state needs disabling. */
        if (tu_bo_backing_free(shadow->device, shadow->root,
                                TU_VM_PT_BYTES) != TU_UAPI_OK)
            panic("tutorial unused async PT release failed");
        dma_free_pages(&shadow->bounce);
    }
    tu_vm_bind_release_pending();
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_bind_new[i])
            tu_vm_release_mapping(&tu_vm_bind_result[i]);
    if (pending.input)
        tu_fence_input_put(pending.input);
    if (armed)
        tu_fence_finish(pending.output, result);
    else
        tu_fence_abort_reserved(pending.output);
    *shadow = (TuVmSpace){0};
    tu_vm_async = (TuAsyncBind){0};
    tu_vm_bind_busy = false;
}
```

未提交的影子页表、pending Mapping 和输入 Fence 必须按取得顺序退还。已 arm 的输出 Fence 记录失败；尚未 arm 的预留句柄则直接撤销。状态进入 unsafe 后保留仍可能被设备访问的物理页与引用，等待静止证据再收口。

## 请求边界与退出收口

用户指针只能在 UAPI 完整复制后进入受信状态机，Task 退出则必须反向处理它留下的 Fence、影子页表和 BO 引用。此处的同步 VM_BIND 仍可独立使用。

### VM绑定异步请求

```c
static TuS64 tu_vm_bind_async_request(TuTask *task, u64 address)
{
    TuVmBindAsync request;
    TuVmBindOp operations[TU_VM_BIND_MAX_OPS];
    TuFence *output;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.out_fence || !request.count ||
        request.count > TU_VM_BIND_MAX_OPS)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    if (tu_copy_from_user(&task->user_table, operations,
                          request.operations,
                          request.count * sizeof(operations[0])) != 0)
        return TU_UAPI_FAULT;
    status = tu_gpu_vm_async_prepare(task, request.context, operations,
                                     request.count, request.in_fence,
                                     &output, &handle);
    if (status != TU_UAPI_OK)
        return status;
    request.out_fence = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        tu_gpu_vm_async_rollback(output);
        return TU_UAPI_FAULT;
    }
    tu_gpu_vm_async_arm(output);
    return TU_UAPI_OK;
}
```

请求入口校验有界操作数组、输入 Fence 和输出用户地址，先把所有输入拷入内核。准备成功后再尝试 copyout 输出句柄；若 copyout 失败，必须走未 arm 回滚。只有输出可见才 arm，避免后台工作指向调用方永远不知道的票据。

[U25](26-vm-bind-transactions.md) 的 `tu_gpu_vm_bind` 仍提供同步批次发布；U26 沿用它的语法、对象和 quiet 条件。异步入口额外分离 prepare、句柄 copyout、arm 与依赖推进，输出 Fence 的 pending 不等于新根已经发布。

```c
int tu_fence_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_FENCE_CAPACITY; ++i) {
        TuFence *fence = &tu_fences[i];

        if (!fence->active || fence->owner_slot != owner->slot ||
            fence->owner_generation != owner->generation)
            continue;
        if (fence->internal_refs ||
            (fence->kind == TU_FENCE_BIND &&
             fence->state == TU_FENCE_PENDING))
            return TU_UAPI_BUSY;
        if (fence->kind == TU_FENCE_RING &&
            fence->state == TU_FENCE_PENDING) {
            int status = tu_fence_poll_ring(fence);

            if (status == TU_UAPI_NOT_READY) {
#if TU_HAS_UNIT_36
                if (fence->engine_armed) {
                    for (u32 spin = 0; spin < 20000000U &&
                         status == TU_UAPI_NOT_READY; ++spin)
                        status = tu_fence_poll_ring(fence);
                    if (status == TU_UAPI_NOT_READY)
                        return TU_UAPI_TIMEOUT;
                } else
#endif
                if (tu_ring_wait(fence->ring, fence->seqno) == 0)
                    status = TU_UAPI_OK;
#if TU_HAS_UNIT_35
                else if (tu_ring_recover(fence->ring) == 0)
#else
                else if (tu_ring_init(fence->ring, fence->ring->card,
                                      fence->ring->offset,
                                      fence->ring->entries) == 0)
#endif
                    status = TU_UAPI_STALE;
                else
                    return TU_UAPI_EXECUTION;
            }
            tu_fence_finish(fence, status);
        }
        tu_context_put(fence->context);
        fence->context = NULL;
        fence->active = false;
    }
    return TU_UAPI_OK;
}
```

Task 退出按 owner 代际遍历票据，并核输入依赖和内部引用。pending Bind 或内部引用仍在时返回 BUSY，不为腾槽强行置成功。Ring 型 pending 可经有界 poll/wait 收口；U26 的旧分支可能在设备条件允许时显式 Reset ACK 并得出 STALE，后继恢复门禁更严格。无法确认设备静止时仍须保留引用。

Task 退出复用 [U25](26-vm-bind-transactions.md) 的资源依赖次序，并在 U26 先取消未发布的异步 VM 批次、收口 Fence，再退 GPUVM、BO 和 Context。只要 Fence、影子页表或 DMA 引用仍忙，退出不能继续释放用户页。

## 验证边界与复现

`u26.c` 检查输出 Fence 在 copyout 前后、输入依赖未完成、设备页表尚未切根及完成后的真实 RV32 结果。队列先受理不等于页表可见，单卡与六卡都需以真实设备数、故障状态和数值读回来判定。失败时要保留当次输入句柄和输出状态，而不是用构建日志替代执行。

以下分别运行单卡和六卡配置。按前述输出 Fence、输入依赖和影子根状态在同名 `examples/tutorial/development/kernel/` 路径实现后，检查接受、发布和清理发生的次序。

```sh
make -C examples/tutorial run UNIT=26 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=26 PROFILE=development DEVICES=6
```

U26 的输出 Fence 绑定 owner 与 Context，接受时可先返回 pending；输入 Fence 到终态且相关工作 quiet 后才发布新根。Query 或 Destroy 不能把尚在途的 shadow 页表、BO backing 提前释放，Task 退出也须保留同样寿命。[U27](28-driver-current-context.md) 为每个 Task 加当前 Context 栈，但异步 Fence 的 owner 和代际校验仍保持在真实对象上。

## 本章可重放的完整文件增量

本章在 U25 同步事务上增加异步 Fence 与 pending Bind 门禁；尚未发布的 Bind 不允许 CPU 回迁、释放或新的 Managed 提交，但已在途 GPU fault 服务必须继续，避免输入 Fence 与缺页处理互等。

- {download}`kernel/bo.c <../../examples/tutorial/chapter_sources/u26/kernel/bo.c>`（替换）。
<!-- tu-source-file unit=26 path=kernel/bo.c source=examples/tutorial/chapter_sources/u26/kernel/bo.c mode=replace -->

- {download}`kernel/fence.c <../../examples/tutorial/chapter_sources/u26/kernel/fence.c>`（新建）。
<!-- tu-source-file unit=26 path=kernel/fence.c source=examples/tutorial/chapter_sources/u26/kernel/fence.c mode=create -->

- {download}`kernel/fence.h <../../examples/tutorial/chapter_sources/u26/kernel/fence.h>`（新建）。
<!-- tu-source-file unit=26 path=kernel/fence.h source=examples/tutorial/chapter_sources/u26/kernel/fence.h mode=create -->

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u26/kernel/gpu_vm.c>`（替换）。
<!-- tu-source-file unit=26 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u26/kernel/gpu_vm.c mode=replace -->

- {download}`kernel/gpu_vm.h <../../examples/tutorial/chapter_sources/u26/kernel/gpu_vm.h>`（替换）。
<!-- tu-source-file unit=26 path=kernel/gpu_vm.h source=examples/tutorial/chapter_sources/u26/kernel/gpu_vm.h mode=replace -->

- {download}`kernel/managed.c <../../examples/tutorial/chapter_sources/u26/kernel/managed.c>`（替换）。
<!-- tu-source-file unit=26 path=kernel/managed.c source=examples/tutorial/chapter_sources/u26/kernel/managed.c mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u26/kernel/task.c>`（替换）。
<!-- tu-source-file unit=26 path=kernel/task.c source=examples/tutorial/chapter_sources/u26/kernel/task.c mode=replace -->

- {download}`kernel/uapi.c <../../examples/tutorial/chapter_sources/u26/kernel/uapi.c>`（替换）。
<!-- tu-source-file unit=26 path=kernel/uapi.c source=examples/tutorial/chapter_sources/u26/kernel/uapi.c mode=replace -->
