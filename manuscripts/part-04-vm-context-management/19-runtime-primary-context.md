# U19：Primary Context 与 Runtime 设备选择

[U18](18-driver-current-context.md) 已让每个 Task 通过 current 栈选择显式 Context；U19 再为每张卡提供可 retain 的 Primary Context，供没有显式 current 时的 Runtime 设备选择。Task 槽代际、Context 句柄代际、设备 Reset 代际和资源 epoch 分别约束 owner 身份、对象复用、设备状态与 backing 有效性。Runtime 每次调用都校验这四种身份并重新解析目标 backing，句柄复用也须经过当前代际验证。

下面选取当前参考树的完整关键函数，长函数按逻辑语句连续分段。完整文件通过下载链接核对；其中 Stream、Event、Pool 条件分支属于后续单元，U19 只启用其已到阶段。`tests/user/u19.c` 与 `tests/units/u19.c` 分别见证用户请求和受信清理边界。

## 源码文件与输入边界

Primary 登记在 Task slot×device 的表里，不直接以 TuContext 结构承载 retain 策略。UAPI 做输入输出许可检查，Context 表负责真实 owner、代际和资源 epoch。

- `kernel/primary.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/primary.h>`
- `kernel/primary.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/primary.c>`
- `kernel/context.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/context.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`

以下下载是当前 `reference` 完整文件；代码块只提供选定完整函数，不能顺次拼成可覆盖的 `development` 文件。页面中的 U19 状态合同须按条件编译理解，不把后续资源类型提前算入本章。

## 登记身份与首次创建

登记数组按 Task 槽和设备定位，仍需核 owner generation，避免 slot 复用后继承前一 Task 的 retain 次数。已有 Primary 要重新核 Context 身份，新建成功才发布记录。

### 主上下文记录

`kernel/primary.c` 的 `tu_primary_record` 按 Task 与设备找到登记槽，并拒绝沿用另一 owner generation 的旧记录。

```c
static int tu_primary_record(TuTask *owner, u32 device,
                             TuPrimaryRecord **out)
{
    TuPrimaryRecord *record;

    if (!owner || !out || owner->slot >= TU_TASK_CAPACITY ||
        device >= tu_device_count || device >= TU_CARD_COUNT)
        return TU_UAPI_INVALID;
    record = &tu_primary[owner->slot][device];
    if (record->owner_generation &&
        record->owner_generation != owner->generation)
        return TU_UAPI_EXECUTION; /* Owner teardown must clear old records. */
    *out = record;
    return TU_UAPI_OK;
}
```

先核 Task、设备号与输出位置，再定位 owner 槽的设备登记。槽中已有不同 Task generation 时拒绝继续使用，不能把旧 retain 次数交给新 Task。此函数只返回受信记录指针，不创建 Context。

### 主上下文惰性创建

`kernel/primary.c` 的 `tu_primary_ensure` 验证已有 Primary 的归属与设备；首次需要时创建对象，验证失败则回滚。

```c
static int tu_primary_ensure(TuTask *owner, u32 device,
                              TuPrimaryRecord **out, TuContext **context,
                              bool *created)
{
    TuPrimaryRecord *record;
    u64 handle;
    int status = tu_primary_record(owner, device, &record);

    if (status != TU_UAPI_OK)
        return status;
    *created = false;
    if (record->handle) {
        status = tu_context_validate_identity(owner, record->handle,
                                              context);
        if (status != TU_UAPI_OK)
            return status;
        if (!tu_context_is_primary(*context) ||
            tu_context_device(*context) != device)
            return TU_UAPI_EXECUTION;
    } else {
        status = tu_context_create_primary(owner, device, &handle);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_context_validate_identity(owner, handle, context);
        if (status != TU_UAPI_OK) {
            tu_context_rollback(owner, handle);
            return status;
        }
        record->owner_generation = owner->generation;
        record->handle = handle;
        record->retain_count = 0;
        record->runtime_owned = false;
        *created = true;
    }
    *out = record;
    return TU_UAPI_OK;
}
```

已有句柄须验证仍属于 owner、为 Primary 且绑定所选设备。首次使用则创建真实 Primary Context，验证成功后记录 owner generation、句柄和初始 retain 状态。创建后再验证失败会回滚新 Context，不能留下半发布登记。

### 主上下文快照

`kernel/primary.c` 的 `tu_primary_snapshot` 保存变更前的栈顶、设备选择、retain 数和 active 状态，供本次请求失败时恢复。

```c
static void tu_primary_snapshot(TuTask *owner, TuPrimaryUndo *undo,
                                 u32 device, TuPrimaryRecord *record,
                                 TuContext *context, bool created)
{
    *undo = (TuPrimaryUndo){0};
    undo->device = device;
    undo->handle = record->handle;
    undo->created = created;
    undo->previous_retain_count = record->retain_count;
    undo->previous_runtime_owned = record->runtime_owned;
    undo->previous_active = created ? false :
                            tu_context_resources_active(context);
    undo->previous_depth = owner->current_depth;
    undo->previous_top = owner->current_depth ?
        owner->current_contexts[owner->current_depth - 1U] : 0;
    undo->previous_selected = owner->selected_device;
    undo->changed = true;
}
```

变更前保存当前栈顶、设备选择、retain 次数和资源 active 状态。这个快照只服务本次请求的回滚，不是第二个长期 Primary 对象。刚创建的 Context 与原有对象按不同 previous_active 处理。

### 主上下文回滚

`kernel/primary.c` 的 `tu_primary_rollback` 先核快照身份，随后撤销本次新建对象或恢复原有登记和 current 选择。

```c
void tu_primary_rollback(TuTask *owner, const TuPrimaryUndo *undo)
{
    TuPrimaryRecord *record;
    TuContext *context;

    if (!owner || !undo || !undo->changed ||
        tu_primary_record(owner, undo->device, &record) != TU_UAPI_OK ||
        record->handle != undo->handle ||
        tu_context_resolve(owner, undo->handle, &context) != TU_UAPI_OK)
        panic("tutorial primary rollback identity");
    owner->current_depth = undo->previous_depth;
    if (undo->previous_depth)
        owner->current_contexts[undo->previous_depth - 1U] =
            undo->previous_top;
    else
        owner->current_contexts[0] = 0;
    owner->selected_device = undo->previous_selected;
    if (undo->created) {
        tu_context_rollback(owner, undo->handle);
        *record = (TuPrimaryRecord){0};
    } else {
        record->retain_count = undo->previous_retain_count;
        record->runtime_owned = undo->previous_runtime_owned;
        tu_context_primary_restore_active(context, undo->previous_active);
    }
}
```

回滚先核原 owner、设备和句柄仍与快照一致，不在身份错乱时盲目写旧值。若本次创建了 Primary，则撤销新 Context 和登记；否则恢复 retain、runtime_owned、当前栈与 active 状态。它是请求输出失败等场景的受信反向步骤，不是设备 Reset。

## Primary保留与复位

显式 Retain 递增登记次数，最后一次 Release 可收口目标 Context 的资源。定向 Reset 不等于对整卡写硬件 Reset；它要先逐类证明目标空间和卡上的必要静止条件。

### 主上下文保留

`kernel/primary.c` 的 `tu_primary_retain` 在 ensure 与快照后检查计数和激活状态，成功才增加 retain 并输出稳定句柄。

```c
int tu_primary_retain(TuTask *owner, u32 device, u64 *handle,
                      TuPrimaryUndo *undo)
{
    TuPrimaryRecord *record;
    TuContext *context;
    bool created;
    int status;

    if (!handle || !undo)
        return TU_UAPI_INVALID;
    status = tu_primary_ensure(owner, device, &record, &context, &created);
    if (status != TU_UAPI_OK)
        return status;
    tu_primary_snapshot(owner, undo, device, record, context, created);
    if (record->retain_count == ~0U) {
        tu_primary_rollback(owner, undo);
        return TU_UAPI_NO_MEMORY;
    }
    status = tu_context_primary_activate(context);
    if (status != TU_UAPI_OK) {
        tu_primary_rollback(owner, undo);
        return status;
    }
    ++record->retain_count;
    *handle = record->handle;
    return TU_UAPI_OK;
}
```

先 ensure 并拍快照，再检查 retain 计数溢出与 Context 激活结果。成功才递增次数并把同一稳定句柄输出给调用者。失败利用快照回滚，不能留下活动但不可见的 Primary。

### 主上下文卡静止

`kernel/primary.c` 的 `tu_primary_card_quiet` 读取 GLOBAL_STATUS、Ring head/tail 和错误寄存器，只有目标卡静止且无故障才通过。

```c
static int tu_primary_card_quiet(TuContext *context)
{
    u32 device = tu_context_device(context);
    volatile u32 *regs = (volatile u32 *)tu_devices[device].bar[0].addr;
    u32 global;

    if (!regs)
        return TU_UAPI_NOT_READY;
    global = regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)];
    if ((global & GPGPU_STATUS_BUSY) ||
        regs[GPGPU_REG_RING_HEAD / sizeof(u32)] !=
            regs[GPGPU_REG_RING_TAIL / sizeof(u32)])
        return TU_UAPI_BUSY;
    if ((global & GPGPU_STATUS_ERROR) ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
        return TU_UAPI_EXECUTION;
    mmio_acquire();
    return TU_UAPI_OK;
}
```

读取目标卡 GLOBAL_STATUS、Ring head/tail 与错误状态，拒绝仍忙或仍有故障的卡。寄存器读屏障确保这些观察按设备顺序成立。卡已静止是必要条件，却不替代每个 Context 资源域的引用预检。

### 主上下文作用域复位

`kernel/primary.c` 的 `tu_primary_scope_reset` 依赖顺序预检目标 Context 的 Fence、VM 和 BO，任一 BUSY 都阻止资源释放。

同一函数，第 1/2 段。

> **示意片段**：说明 primary Context 作用域重置时释放旧引用并使旧句柄失效。

```c
static int tu_primary_scope_reset(TuTask *owner, u32 device,
                                   TuPrimaryRecord *record)
{
    TuContext *context;
    int status = tu_context_validate_identity(owner, record->handle,
                                               &context);

    if (status != TU_UAPI_OK)
        return status;
    if (tu_context_primary_poisoned(context))
        return TU_UAPI_EXECUTION;
    if (tu_context_resource_epoch(context) == ~(u64)0)
        return TU_UAPI_NO_MEMORY;
    status = TU_UAPI_OK;
#if TU_UNIT >= 22
    status = tu_event_scope_preflight(context);
#endif
#if TU_UNIT >= 21
    if (status == TU_UAPI_OK)
        status = tu_stream_scope_preflight(context);
#endif
#if TU_UNIT >= 20
    if (status == TU_UAPI_OK)
        status = tu_module_scope_preflight(context);
#endif
#if TU_UNIT >= 29
    if (status == TU_UAPI_OK)
        status = tu_pool_scope_preflight(context);
#endif
    if (status == TU_UAPI_OK)
        status = tu_fence_scope_preflight(context);
    if (status == TU_UAPI_OK)
        status = tu_gpu_vm_scope_preflight(context);
    if (status == TU_UAPI_OK)
        status = tu_bo_scope_preflight(context);
#if TU_UNIT >= 21
    if (status == TU_UAPI_OK && tu_stream_device_busy(device))
        status = TU_UAPI_BUSY;
#endif
    if (status == TU_UAPI_OK)
        status = tu_primary_card_quiet(context);
    if (status != TU_UAPI_OK)
        return status;
    /* No physical Reset, owner-wide sweep, progress, or recovery path. */
#if TU_UNIT >= 21
#if TU_UNIT >= 22
    status = tu_event_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
    status = tu_stream_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
#if TU_UNIT >= 20
    status = tu_module_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
    status = tu_fence_scope_drop(context);
```

先验证目标句柄仍属 owner，拒绝 poisoned 或 resource epoch 耗尽。Fence、VM、BO 等本章对象按依赖顺序做 scope preflight，任何 BUSY 都阻止后续释放。当前源码中 Stream、Event、Pool 检查受后继 `TU_UNIT` 门控，U19 不提前执行它们。

同一函数，第 2/2 段。

```c
#if TU_UNIT >= 29
    if (status == TU_UAPI_OK)
        status = tu_pool_scope_drop(context);
#endif
    if (status == TU_UAPI_OK)
        status = tu_gpu_vm_scope_drop(context);
    if (status == TU_UAPI_OK)
        status = tu_gpuva_scope_drop(context);
    if (status == TU_UAPI_OK)
        status = tu_bo_scope_drop(context);
    if (status != TU_UAPI_OK) {
        tu_context_primary_poison(context);
        return TU_UAPI_EXECUTION;
    }
    return tu_context_primary_deactivate(context);
}
```

全部预检和卡级安静通过后才逐类 drop 目标 Context 资源，最后 deactivate 以推进资源 epoch。这里不触物理设备 Reset，也不清另一个 Context 或另一卡的 backing。若已经进入 drop 而某一类失败，标 poisoned 并报告 EXECUTION，不能假称可重试。

### 主上下文释放

`kernel/primary.c` 的 `tu_primary_release` 在最后一次显式 retain 释放前检查资源；清理失败时保持原计数和隐式 Runtime 所有权。

```c
int tu_primary_release(TuTask *owner, u32 device)
{
    TuPrimaryRecord *record;
    int status = tu_primary_record(owner, device, &record);

    if (status != TU_UAPI_OK)
        return status;
    if (!record->handle || !record->retain_count)
        return TU_UAPI_STALE;
    if (record->retain_count == 1U && !record->runtime_owned) {
        TuContext *context;

        status = tu_context_validate_identity(owner, record->handle,
                                               &context);
        if (status != TU_UAPI_OK)
            return status;
        if (tu_context_primary_poisoned(context))
            return TU_UAPI_EXECUTION;
        if (tu_context_resources_active(context)) {
            status = tu_primary_scope_reset(owner, device, record);
            if (status != TU_UAPI_OK)
                return status;
        }
    }
    --record->retain_count;
    return TU_UAPI_OK;
}
```

没有显式 retain 时返回 STALE；普通 Release 只递减本 Task 对该卡的次数。最后一次且没有 runtime_owned 时，若资源仍活动就先走目标 scope_reset，失败则 retain 数保持原值。成功之后才减少次数，不把隐式 Runtime 所有权也抹掉。

### 主上下文复位

`kernel/primary.c` 的 `tu_primary_reset` 只对已有 Primary 句柄执行作用域清理；没有登记时返回 NOT_READY，也不触发硬件 Ring Reset。

```c
int tu_primary_reset(TuTask *owner, u32 device)
{
    TuPrimaryRecord *record;
    int status = tu_primary_record(owner, device, &record);

    if (status != TU_UAPI_OK)
        return status;
    return record->handle ? tu_primary_scope_reset(owner, device, record) :
                            TU_UAPI_NOT_READY;
}
```

公开受信入口定位 owner 与设备登记，只有已有 Primary 句柄才执行目标 scope_reset。没有登记时返回 NOT_READY，不隐式新建对象作为待重置目标。函数不调用硬件 Ring Reset。

## Runtime 选择与资源 epoch

Runtime 可把某卡 Primary 设为当前，也可在用户未给显式 Context 时解析当前栈。资源 epoch 与稳定句柄同时返回，阻断目标资源已被定向清理后旧 BO 继续使用。

### 主上下文运行时

`kernel/primary.c` 的 `tu_primary_runtime` 激活 Primary，按 select 决定是否设为 current；失败用快照恢复原选择。

```c
static int tu_primary_runtime(TuTask *owner, u32 device, bool select,
                               u32 *actual_device, u64 *handle, u64 *epoch,
                               TuPrimaryUndo *undo)
{
    TuPrimaryRecord *record;
    TuContext *context;
    bool created;
    int status = tu_primary_ensure(owner, device, &record, &context,
                                    &created);

    if (status != TU_UAPI_OK)
        return status;
    tu_primary_snapshot(owner, undo, device, record, context, created);
    status = tu_context_primary_activate(context);
    if (status == TU_UAPI_OK && select)
        status = tu_task_current_set(owner, record->handle);
    if (status != TU_UAPI_OK) {
        tu_primary_rollback(owner, undo);
        return status;
    }
    record->runtime_owned = true;
    if (select)
        owner->selected_device = device;
    if (actual_device)
        *actual_device = device;
    if (handle)
        *handle = record->handle;
    if (epoch)
        *epoch = tu_context_resource_epoch(context);
    return TU_UAPI_OK;
}
```

ensure 后拍快照并激活 Primary；select 为真时才把句柄设到当前栈。激活或选择失败恢复快照，成功才标记 runtime_owned 并输出设备、句柄和 epoch。重复选择不会凭数值相同省略资源状态检查。

### 主上下文设置设备

`kernel/primary.c` 的 `tu_primary_set_device` 复用 Runtime 选择与回滚流程，只有成功后才保留新的目标设备。

```c
int tu_primary_set_device(TuTask *owner, u32 device)
{
    TuPrimaryUndo undo;

    return tu_primary_runtime(owner, device, true, NULL, NULL, NULL, &undo);
}
```

SetDevice 复用 Runtime 选择流程而不直接写 selected_device 裸字段。这个入口创建受信回滚快照，失败仍保留原选择。它不把设备选择等同于全卡硬件 Reset。

### 主上下文运行时解析

`kernel/primary.c` 的 `tu_primary_runtime_resolve` 先看当前栈顶，只有空栈才激活所选设备的默认 Primary，旧代栈顶不会静默回退。

```c
int tu_primary_runtime_resolve(TuTask *owner, u32 *device, u64 *context,
                                u64 *resource_epoch, TuPrimaryUndo *undo)
{
    TuContext *current;
    TuPrimaryRecord *record;
    u64 top;
    int status;

    if (!owner || !device || !context || !resource_epoch || !undo)
        return TU_UAPI_INVALID;
    *undo = (TuPrimaryUndo){0};
    status = tu_task_current_get(owner, &top);
    if (status != TU_UAPI_OK)
        return status; /* Never fall back from a stale regular Context. */
    if (!top)
        return tu_primary_runtime(owner, owner->selected_device, true,
                                  device, context, resource_epoch, undo);
    status = tu_context_validate_identity(owner, top, &current);
    if (status != TU_UAPI_OK)
        return status;
    *device = tu_context_device(current);
    *context = top;
    *resource_epoch = tu_context_resource_epoch(current);
    if (!tu_context_is_primary(current))
        return TU_UAPI_OK;
    status = tu_primary_record(owner, *device, &record);
    if (status != TU_UAPI_OK)
        return status;
    if (record->handle != top)
        return TU_UAPI_EXECUTION;
    tu_primary_snapshot(owner, undo, *device, record, current, false);
    status = tu_context_primary_activate(current);
    if (status != TU_UAPI_OK) {
        *undo = (TuPrimaryUndo){0};
        return status;
    }
    record->runtime_owned = true;
    return TU_UAPI_OK;
}
```

先读取当前 Task 栈顶，旧代栈顶失败不能悄悄回退到 selected_device。空栈才按已选择设备激活默认 Primary 并返回句柄和 epoch。非 Primary 的有效 Context 直接沿其身份，Primary 则再核登记句柄并记录 Runtime 所有权。

### 主上下文状态

`kernel/primary.c` 的 `tu_primary_state` 清零输出并验证 owner 与句柄后，返回 active、retain、handle 和资源 epoch；查询不推进 GPU。

```c
int tu_primary_state(TuTask *owner, u32 device, u32 *active,
                      u32 *retain_count, u64 *handle, u64 *resource_epoch)
{
    TuPrimaryRecord *record;
    TuContext *context;
    int status;

    if (!active || !retain_count || !handle || !resource_epoch)
        return TU_UAPI_INVALID;
    status = tu_primary_record(owner, device, &record);
    if (status != TU_UAPI_OK)
        return status;
    *active = 0;
    *retain_count = 0;
    *handle = 0;
    *resource_epoch = 0;
    if (!record->handle)
        return TU_UAPI_OK;
    status = tu_context_validate_identity(owner, record->handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    *active = tu_context_resources_active(context) ? 1U : 0U;
    *retain_count = record->retain_count;
    *handle = record->handle;
    *resource_epoch = tu_context_resource_epoch(context);
    return TU_UAPI_OK;
}
```

状态查询先清所有输出，再核 owner 与 Primary 句柄身份。返回 active、显式 retain 次数、句柄与资源 epoch，不能把存在登记等同于资源仍活动。查询不执行清理或 GPU 进度。

## 公开请求与Task退出

用户页权限和完整请求结构由 UAPI 检查，Primary 表只接收受信 Task。Task 退出时清登记需要跟随依赖对象，而非只清 selected_device 数值。

### 主上下文保留请求

`kernel/uapi.c` 的 `tu_primary_retain_request` 先验证用户页和设备号，输出句柄写回失败时按快照撤销刚增加的 retain。

```c
static TuS64 tu_primary_retain_request(TuTask *task, u64 address)
{
    TuPrimaryRetain request;
    TuPrimaryUndo undo;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.handle || request.device >= tu_device_count)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_primary_retain(task, request.device, &handle, &undo);
    if (status != TU_UAPI_OK)
        return status;
    request.handle = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        tu_primary_rollback(task, &undo);
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}
```

UAPI 先核请求头、用户页权限和设备号，再调用受信 Retain。输出句柄写回失败时应使用保存的快照回滚刚发生的变更。不能把用户地址直接存进 Primary 表。

### 主上下文设备请求

`kernel/uapi.c` 的 `tu_primary_device_request` 共用输入校验后分派 Release、Reset 或 SetDevice，并保留各入口的真实错误结果。

```c
static TuS64 tu_primary_device_request(TuTask *task, u64 address,
                                        u64 operation)
{
    TuPrimaryDevice request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.reserved || request.device >= tu_device_count)
        return TU_UAPI_INVALID;
    if (operation == TU_UAPI_PRIMARY_RELEASE)
        return tu_primary_release(task, request.device);
    if (operation == TU_UAPI_PRIMARY_RESET)
        return tu_primary_reset(task, request.device);
    return tu_primary_set_device(task, request.device);
}
```

Release、Reset 与 SetDevice 共用设备请求的输入校验，再按操作分派给目标 Task 的受信入口。失败不应切换当前设备或偷偷做整卡 Reset。返回值须反映 retain 变化或目标 Context 的真实清理状态。

### 主上下文状态请求

`kernel/uapi.c` 的 `tu_primary_state_request` 从可读请求页取设备号，再把状态快照写到可写用户页，不暴露内核对象指针。

```c
static TuS64 tu_primary_state_request(TuTask *task, u64 address)
{
    TuPrimaryState request;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.device >= tu_device_count || request.flags ||
        request.active || request.retain_count || request.handle ||
        request.resource_epoch)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_primary_state(task, request.device, &request.active,
                              &request.retain_count, &request.handle,
                              &request.resource_epoch);
    if (status != TU_UAPI_OK)
        return status;
    return tu_copy_to_user(&task->user_table, address, &request,
                           sizeof(request)) == 0 ? TU_UAPI_OK :
                                                  TU_UAPI_FAULT;
}
```

状态查询从可读输入复制目标设备，再把 active、retain、handle 和 epoch 写到允许输出的用户页。只读请求页不能伪装为可写输出。它返回的是请求时的快照，不给用户内核对象指针。

### 主上下文移除所有者

`kernel/primary.c` 的 `tu_primary_drop_owner` 只清当前 Task 代际的 Primary 登记，避免 slot 重用继承旧 runtime_owned 状态。

```c
void tu_primary_drop_owner(TuTask *owner)
{
    if (!owner || owner->slot >= TU_TASK_CAPACITY)
        return;
    for (u32 device = 0; device < TU_CARD_COUNT; ++device) {
        TuPrimaryRecord *record = &tu_primary[owner->slot][device];

        if (record->owner_generation == owner->generation)
            *record = (TuPrimaryRecord){0};
    }
}
```

Task 退出只清属于该 owner 槽代际的 Primary 登记，不碰另一 Task 在同一卡的 Context。清理已由前面的资源依赖路径完成，此处不拿零化记录代替设备静止。slot 重用因此不会继承旧 runtime_owned 标记。

## 验证边界与复现

固定检查应覆盖两 Task 各自的默认 Primary、Retain/Release 次数、无效或 foreign 设备请求、只重置目标 Context、同句柄资源 epoch 更新，以及旧 BO 不因句柄仍相同而重新可用。单卡和六卡都应核数值、设备身份与其余卡 generation 不变。

以下四条命令分别运行 reference 与自行实现的 development 的单卡、六卡。记录当次源码、客体标记和设备代际，即可把 Primary 生命周期的结果与相应实现配对。

```sh
make -C examples/tutorial run UNIT=19 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=19 PROFILE=reference DEVICES=6
make -C examples/tutorial run UNIT=19 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=19 PROFILE=development DEVICES=6
```

Primary 的稳定句柄只表示对象身份连续，资源 epoch 决定其下 backing 在本次激活后是否可用；显式 Driver current 优先于隐式 Runtime primary。Reset 或最后一次 Release 使旧资源失效，后续 Retain 可重建同一 Primary 身份下的资源。[U20](../part-05-asynchronous-runtime/20-module-kernel-arguments.md) 让所选 Context 开始拥有 Module 与私有参数工作区，进入真正的用户作业提交。
