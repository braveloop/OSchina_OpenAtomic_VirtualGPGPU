# 第28章：Driver当前Context实现

配套程序：U27；运行时使用 `UNIT=27`。

[U26](27-async-vm-bind.md) 的异步请求显式传 Context 句柄与 Fence 身份；U27 为每个真实 Task 增加最多八层的当前 Context 栈，简化后续 UAPI 的目标选择。栈只保存已有句柄而不创建第二个 Context，Get/Set/Push/Pop 每次使用时都重新核对 owner 与 generation。Context 销毁或 Task 退出使旧栈项不可再解析，两个 Task 的 current 状态始终分别属于各自 Task。

下面展开当前参考源码的关键函数。`TU_HAS_UNIT_28` 的主 Context 与后续模块、Stream 逻辑由同文件的能力条件分支接入；U27 选择显式 current 栈与对应请求格式。完整文件可通过相邻下载链接查看，`support/tu_uapi.h` 给出本章私有请求，`u27.c` 提供用户程序与断言。

## 源码文件与输入边界

Task 栈负责选中句柄，Context 表负责真正的对象身份与引用，UAPI 才决定哪个请求可使用当前 Task。三个边界缺一不可，否则跨 Task 或旧代句柄会偷换目标。

- `kernel/task.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.h>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`
- `kernel/context.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/context.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`

当前参考文件包含 U36 之前的累计条件分支，本页只把 U27 可执行的 current 栈合同作为本章能力。下载链接是完整当前文件，代码示例是其中的完整函数而非重放标记。

## 栈容量与身份校验

栈项只有一个句柄值，不形成第二份 Context 强引用。读取栈顶仍会验证句柄当前归属和代际，以便对象已销毁时返回 STALE 而不使用旧地址。

### 任务当前上下文有效性

```c
static int tu_task_current_valid(TuTask *task, u64 handle)
{
#if TU_HAS_UNIT_28
    return tu_context_validate_identity(task, handle, NULL);
#else
    TuContext *context;
    int status = tu_context_acquire(task, handle, &context);

    if (status == TU_UAPI_OK)
        tu_context_put(context);
    return status;
#endif
}
```

U27 从 Context 表获取并立刻归还引用，以核句柄确属当前 Task 且对象代际仍有效。后续主 Context 阶段改用 identity 校验，但仍不让栈值替代对象身份。失败的旧句柄不会被悄悄解释成新的默认 Context。

```c
int tu_task_current_can_push(const TuTask *task)
{
    if (!task)
        return TU_UAPI_INVALID;
    return task->current_depth < TU_CURRENT_STACK_LIMIT ?
           TU_UAPI_OK : TU_UAPI_NO_MEMORY;
}
```

容量检查与修改栈深分离，八层满时返回 NO_MEMORY。后续调用者先判断容量再推入，避免对已有栈顶部分覆盖。这个检查不取得对象引用，真正的句柄校验仍由 push 完成。

```c
int tu_task_current_get(TuTask *task, u64 *handle)
{
    int status;

    if (!task || !handle)
        return TU_UAPI_INVALID;
    if (!task->current_depth) {
        *handle = 0;
        return TU_UAPI_OK;
    }
    *handle = task->current_contexts[task->current_depth - 1U];
    status = tu_task_current_valid(task, *handle);
    if (status != TU_UAPI_OK)
        *handle = 0;
    return status;
}
```

空栈时返回零句柄，允许调用方清楚区分“未选择”与非法用户地址。非空时重新校验栈顶，旧代或他人句柄清空输出并返回错误。读取不改变栈深，也不替用户隐式创建 Context。

Context 归属仍由 [U13](../part-03-user-address-objects/14-context-isolation.md) 的 `tu_context_owned` 按 owner 槽和代际判定。current 栈只保存借用句柄；Push、Get 和 Set 每次使用前都重新验证，不能让整数栈项绕过对象表。

## Push Set Pop状态

Push 在验证新句柄后增加深度；Set 修改栈顶或在空栈时建立首层；零句柄是有意的 Pop。每一步只动当前 Task 自己的数组。

### 任务当前上下文压栈

```c
int tu_task_current_push(TuTask *task, u64 handle)
{
    int status;

    if (!task || !handle)
        return TU_UAPI_INVALID;
    status = tu_task_current_valid(task, handle);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_task_current_can_push(task);
    if (status != TU_UAPI_OK)
        return status;
    task->current_contexts[task->current_depth++] = handle;
    return TU_UAPI_OK;
}
```

推入前拒绝空 Task 与零句柄，再核归属和剩余容量。成功只写当前深度的一个槽并递增深度，不移动下面的历史选项。失败不应消耗栈位或改变原 current。

```c
int tu_task_current_set(TuTask *task, u64 handle)
{
    int status;

    if (!task)
        return TU_UAPI_INVALID;
    if (!handle) {
        if (task->current_depth)
            task->current_contexts[--task->current_depth] = 0;
        return TU_UAPI_OK;
    }
    status = tu_task_current_valid(task, handle);
    if (status != TU_UAPI_OK)
        return status;
    if (!task->current_depth)
        task->current_contexts[task->current_depth++] = handle;
    else
        task->current_contexts[task->current_depth - 1U] = handle;
    return TU_UAPI_OK;
}
```

非零 Set 先验证对象身份，再替换顶层或创建首层，栈下方不动。零句柄则弹出一层并清原槽，空栈零 Set 仍是合法无操作。Set 不销毁弹出的 Context，它只是选择状态。

```c
void tu_task_current_remove_top(TuTask *task, u64 handle)
{
    if (!task || !task->current_depth ||
        task->current_contexts[task->current_depth - 1U] != handle)
        panic("tutorial current Context stack changed before commit");
    task->current_contexts[--task->current_depth] = 0;
}
```

受信提交后的弹栈要求当前顶层仍是预期句柄，否则 panic 暴露状态机竞态。深度递减并把旧槽清零，防止后续调试把残留值看作有效选项。公开 UAPI 不允许借这个内部函数跳过 owner 校验。

```c
static TuS64 tu_current_request(TuTask *task, u64 address, u64 operation)
{
    TuCurrent request;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    if (operation == TU_UAPI_CONTEXT_PUSH)
        return tu_task_current_push(task, request.handle);
    if (operation == TU_UAPI_CONTEXT_SET)
        return tu_task_current_set(task, request.handle);
    if (request.handle)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_task_current_get(task, &handle);
    if (status != TU_UAPI_OK)
        return status;
    if (operation == TU_UAPI_CONTEXT_POP && !handle)
        return TU_UAPI_NOT_READY;
    request.handle = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (operation == TU_UAPI_CONTEXT_POP)
        tu_task_current_remove_top(task, handle);
    return TU_UAPI_OK;
}
```

UAPI 对各操作都先从可读用户页复制输入；PUSH、SET 只需读许可，GET、POP 才需要可写输出。POP 在 copyout 成功之后才实际递减栈深，故输出错误不会丢掉旧顶层。请求只操作当前运行 Task 的栈，不能把用户指针当 Context 对象。

## Context与Task生命周期

当前选择只借用已有 Context 句柄，所以 Create/Destroy 的 owner 规则仍由 Context 表执行。Task 换入换出时选项随 Task 保存，而不随卡或设备寄存器切换。

### 上下文创建

```c
int tu_context_create(TuTask *owner, u32 device, u64 *handle)
{
    TuContext *context = NULL;
    volatile u32 *regs;

    if (!owner || !handle || device >= tu_device_count)
        return TU_UAPI_INVALID;
    for (u32 slot = 0; slot < TU_CONTEXT_CAPACITY; ++slot) {
        if (!tu_contexts[slot].active &&
            tu_contexts[slot].slot_generation != ~0U) {
            context = &tu_contexts[slot];
            break;
        }
    }
    if (!context)
        return TU_UAPI_NO_MEMORY;
    regs = (volatile u32 *)tu_devices[device].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    ++context->slot_generation;
    context->owner_slot = owner->slot;
    context->owner_generation = owner->generation;
    context->device = device;
    context->device_generation =
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    context->references = 0;
    context->active = true;
#if TU_HAS_UNIT_17
    context->resource_epoch = 1;
#endif
#if TU_HAS_UNIT_28
    context->primary = false;
    context->resources_active = true;
    context->poisoned = false;
#endif
    *handle = ((u64)context->slot_generation << 32) |
              (u32)(context - tu_contexts + 1U);
    return TU_UAPI_OK;
}
```

创建入口为 owner 与卡分配对象槽并产生带 generation 的句柄。它不会自动推入调用 Task 的 current 栈，选择是下一次明确操作。容量或设备条件失败时不能留下半活动对象。

```c
int tu_context_destroy(TuTask *owner, u64 handle)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (!context)
        return TU_UAPI_STALE;
#if TU_HAS_UNIT_28
    if (context->primary)
        return TU_UAPI_NOT_SUPPORTED; /* Use Primary release/reset. */
#endif
    if (context->references)
        return TU_UAPI_BUSY;
#if TU_HAS_UNIT_16
    if (tu_gpu_vm_drop_context(context) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
#endif
    context->active = false;
#if TU_HAS_UNIT_27
    if (owner->current_depth &&
        owner->current_contexts[owner->current_depth - 1U] == handle)
        tu_task_current_remove_top(owner, handle);
#endif
    return TU_UAPI_OK;
}
```

销毁先确认对象没有仍在使用的 BO、VA、映射或异步引用，再使旧句柄失效。current 栈只是借用句柄，不能替销毁入口忽略对象 BUSY。后继阶段增加更多资源预检，仍遵守同一寿命方向。

受信 `tu_context_resolve` 沿用 [U14](../part-03-user-address-objects/15-buffer-objects.md) 的 owner 解析，不在失败时改用全局 current。公开请求省略 Context 时，UAPI 必须先读取本 Task 栈顶，再由对象表验证身份和代际。

```c
int tu_context_acquire(TuTask *owner, u64 handle, TuContext **out)
{
    TuContext *context;
#if !TU_HAS_UNIT_28
    volatile u32 *regs;
#endif
    int status;

#if TU_HAS_UNIT_28
    status = tu_context_validate_identity(owner, handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context->poisoned)
        return TU_UAPI_EXECUTION;
    if (context->primary && !context->resources_active)
        return TU_UAPI_NOT_READY;
#else
    status = tu_context_resolve(owner, handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    regs = (volatile u32 *)tu_devices[context->device].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    if (regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
        context->device_generation)
        return TU_UAPI_STALE;
#endif
    if (context->references == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++context->references;
    *out = context;
    return TU_UAPI_OK;
}
```

取得强引用防止一次操作期间对象被并发销毁。调用结束必须配对 `tu_context_put`，current 栈里的整数句柄不能代替这份强引用。旧代或 foreign 句柄在取得前被拒绝。

## 运行、退出与请求分发

两真实用户 ELF 由 Task 调度器分别装载；当前栈状态附着在各自页表和 owner 记录上。退出清理不能因为栈为空就跳过底层资源引用。

两个真实用户 Task 的独立页表、栈与 owner 代际沿用 [U12](../part-03-user-address-objects/13-user-gpu-uapi.md) 的 `tu_task_prepare`。本章新增的 `current_contexts` 附着于各自 Task；调度切换只改变当前 Task 指针，不把 A 的栈顶复制给 B。

Task 退出沿用 [U25](26-vm-bind-transactions.md) 的设备资源收口，再清本 Task 的借用 current 栈。即使栈为空，Context、Fence、BO 或页表引用仍须按对象寿命分别检查；只有依赖安静后才能归还 Task 页。

### 驱动创建入口

```c
static TuS64 tu_driver_create(TuTask *task, u64 address)
{
    TuContextCreate request;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.handle ||
        request.device >= tu_device_count)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_task_current_can_push(task);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_context_create(task, request.device, &handle);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_task_current_push(task, handle);
    if (status != TU_UAPI_OK) {
        tu_context_rollback(task, handle);
        return status;
    }
    request.handle = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        tu_task_current_remove_top(task, handle);
        tu_context_rollback(task, handle);
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}
```

驱动创建请求先核输出可写、请求版本和栈容量，再创建真实 Context。成功后自动将新句柄 push 到当前 Task 栈顶，不要求用户额外选择。若输出 copyout 失败，则先移除该栈顶并回滚新 Context，不能留下不可见的已创建对象。较早的原始 Context create 操作不具备这个自动 push 语义。

```c
int tu_run_user_unit(u32 unit)
{
    const u8 *start, *end;
    u32 exited = 0;
    u32 turns = 0;
    int result = 0;
    u64 saved_sie = r_sstatus() & SSTATUS_SIE;

    if (unit == 12U) {
        start = tu_user_u12_start;
        end = tu_user_u12_end;
    }
#if TU_HAS_UNIT_13
    else if (unit == 13U) {
        start = tu_user_u13_start;
        end = tu_user_u13_end;
    }
#endif
#if TU_HAS_UNIT_14
    else if (unit == 14U) {
        start = tu_user_u14_start;
        end = tu_user_u14_end;
    }
#endif
#if TU_HAS_UNIT_15
    else if (unit == 15U) {
        start = tu_user_u15_start;
        end = tu_user_u15_end;
    }
#endif
#if TU_HAS_UNIT_16
    else if (unit == 16U) {
        start = tu_user_u16_start;
        end = tu_user_u16_end;
    }
#endif
#if TU_HAS_UNIT_25
    else if (unit == 25U) {
        start = tu_user_u25_start;
        end = tu_user_u25_end;
    }
#endif
#if TU_HAS_UNIT_26
    else if (unit == 26U) {
        start = tu_user_u26_start;
        end = tu_user_u26_end;
    }
#endif
#if TU_HAS_UNIT_27
    else if (unit == 27U) {
        start = tu_user_u27_start;
        end = tu_user_u27_end;
    }
#endif
#if TU_HAS_UNIT_28
    else if (unit == 28U) {
        start = tu_user_u28_start;
        end = tu_user_u28_end;
    }
#endif
```

固定入口选择本阶段真实 ELF，并为两个 slot 分别准备页表和内核栈。每个 Task 的 owner generation 与 current 栈均保存在自己的结构内。现行参考源码中的更多 ELF 分支按 `TU_HAS_UNIT_xx` 能力编入。

下一块保留旧排序时期的 ELF 编号和条件，只说明选择入口的结构；新 U27 的可编译分支应以参考源码中 `unit` 与 `TU_HAS_UNIT_xx` 的对应关系为准。

> **示意片段**：说明用户单元的 Task 创建、运行与退出由同一入口收口。

```c
#if TU_UNIT >= 22
    else if (unit == 22U) {
        start = tu_user_u22_start;
        end = tu_user_u22_end;
    }
#endif
#if TU_UNIT >= 23
    else if (unit == 23U) {
        start = tu_user_u23_start;
        end = tu_user_u23_end;
    }
#endif
#if TU_UNIT >= 24
    else if (unit == 24U) {
        start = tu_user_u24_start;
        end = tu_user_u24_end;
    }
#endif
#if TU_UNIT >= 25
    else if (unit == 25U) {
        start = tu_user_u25_start;
        end = tu_user_u25_end;
    }
#endif
#if TU_UNIT >= 26
    else if (unit == 26U) {
        start = tu_user_u26_start;
        end = tu_user_u26_end;
    }
#endif
#if TU_UNIT >= 27
    else if (unit == 27U) {
        start = tu_user_u27_start;
        end = tu_user_u27_end;
    }
#endif
#if TU_UNIT >= 28
    else if (unit == 28U) {
        start = tu_user_u28_start;
        end = tu_user_u28_end;
    }
#endif
#if TU_UNIT >= 31
    else if (unit == 29U) {
        start = tu_user_u29_start;
        end = tu_user_u29_end;
    }
#endif
#if TU_UNIT >= 32
    else if (unit == 30U) {
        start = tu_user_u30_start;
        end = tu_user_u30_end;
    }
#endif
#if TU_UNIT >= 29
    else if (unit == 31U) {
        start = tu_user_u31_start;
        end = tu_user_u31_end;
    }
#endif
```

调度循环切换真实 Task，上下文切换只改变当前执行指针，不把 Task A 的栈顶写入 Task B。用户系统调用仍从 `tu_running` 取 owner，因此省略 Context 的请求有明确归属。IRQ 与陷入恢复必须返回原 slot 的用户页表，不让另一个 Task 的选择泄入。

下一块同样是旧排序时期的调度示意，所示 `TU_UNIT` 条件及 `unit >= 21U` 不对应现行 U27；不得据此改写当前 Task 调度入口。

> **示意片段**：用户程序运行入口 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
    else {
        return -1;
    }
    if (end <= start)
        return -1;
    tu_yield_count = 0;
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
        if (tu_task_prepare(&tu_tasks[slot], slot, start,
                            (size_t)(end - start)) != 0) {
#if TU_UNIT >= 28
            tu_puts("TU USER PREPARE FAIL unit=");
            tu_print_dec(unit);
            tu_puts(" slot=");
            tu_print_dec(slot);
            tu_puts(" pages=");
            tu_print_dec(tu_tasks[slot].page_count);
            tu_puts("\n");
#endif
            result = -1;
            goto cleanup;
        }
    }
#if TU_UNIT >= 23
    if (unit >= 21U) {
        result = tu_run_user_unit21(unit, &exited);
    } else
#endif
    while (exited < TU_TASK_CAPACITY && turns++ < 64U) {
        for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
            TuTask *task = &tu_tasks[slot];

            if (task->state != TU_TASK_READY)
                continue;
            task->state = TU_TASK_RUNNING;
            tu_running = task;
            __switch((TaskContext *)&tu_scheduler_context,
                     (TaskContext *)&task->switch_context);
            tu_running = NULL;
#if TU_UNIT >= 19
            if (task->state == TU_TASK_EXITED &&
                tu_gpu_vm_async_cancel_owner(task) != TU_UAPI_OK)
                result = -1;
            if (tu_fence_progress() != TU_UAPI_OK)
                result = -1;
#endif
            if (task->state == TU_TASK_EXITED) {
                if (task->exit_status) {
                    tu_puts("TU USER EXIT FAIL unit=");
                    tu_print_dec(unit);
                    tu_puts(" slot=");
                    tu_print_dec(slot);
                    tu_puts(" exit_status=");
                    tu_print_dec(task->exit_status);
                    tu_puts("\n");
                    result = -1;
                }
                ++exited;
            }
        }
    }
```

设备或用户等待状态会影响调度推进，测试仍要求两个 Task 都退出并分别清空自己的 current 栈。一次 CPU yield 交还调度权后，Task 恢复时继续使用原 current 身份。后继 Stream/WAIT_GPU 分支按对应单元启用；U27 在此验收当前 Context 的选择和退出清理。

```c
    {
        int scheduler_result = result;
        bool final_gate_failed = (exited != TU_TASK_CAPACITY ||
                                  tu_yield_count < TU_TASK_CAPACITY);

        if (final_gate_failed)
            result = -1;
#if TU_HAS_UNIT_35
        if (final_gate_failed || scheduler_result != 0) {
            tu_puts("TU USER UNIT DIAG unit=");
            tu_print_dec(unit);
            tu_puts(" exited=");
            tu_print_dec(exited);
            tu_puts(" yields=");
            tu_print_dec(tu_yield_count);
            tu_puts(" scheduler=");
            tu_print_hex((u64)(u32)scheduler_result);
            for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
                tu_puts(" slot=");
                tu_print_dec(slot);
                tu_puts(" state=");
                tu_print_dec(tu_tasks[slot].state);
                tu_puts(" exit=");
                tu_print_hex((u64)(u32)tu_tasks[slot].exit_status);
            }
            tu_puts("\n");
        }
#endif
    }
cleanup:
    /* No Task is running: only now may its user PT, trap and stack data go. */
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot)
        tu_task_release(&tu_tasks[slot]);
    w_sstatus(r_sstatus() & ~SSTATUS_SIE);
    w_stvec((u64)tu_irq_entry);
    if (saved_sie)
        w_sstatus(r_sstatus() | SSTATUS_SIE);
    return result;
}
```

最终退出码、yield 与调度结果必须一起受检，失败路径才打印诊断字段。只有两个 slot 都安全收口后才恢复原 Trap/中断入口。释放页发生在停止运行之后，不能让设备回调访问已回收的 Task。

## 验证边界与复现

`u27.c` 的两用户 Task 检查各自 Push、Get、Set/Pop、栈满和旧代句柄，重点是 Task A 的 current 不影响 Task B。受信固定程序另构造 foreign handle 访问，验证跨 owner 的 STALE 结果。销毁后句柄仍受 slot generation 约束；单卡与六卡分别核对设备枚举和退出码。

以下在单卡与六卡分别检查 reference 和 development。实现同名 development 模块后，重点核对两个 Task 的栈深度、foreign handle 拒绝和销毁后的旧代返回值。

```sh
make -C examples/tutorial run UNIT=27 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=27 PROFILE=development DEVICES=6
```

current 是每 Task 的句柄选择栈，不替代 Context 表中的 owner、代际和引用状态；每次解析还须核目标卡和当前资源 epoch。Context 销毁后的旧栈顶只能返回 STALE，不能静默选中同槽新对象。[U28](29-runtime-primary-context.md) 在这个显式 current 规则上加入每卡 Primary Context 和 Runtime 设备选择。

## 本章可重放的完整文件增量

本章只在既有 Context、Pool、Managed、VM_BIND 与 Fence 基础上接入驱动 current Context 栈和对应 UAPI；不提前引入下一章的 Runtime primary reset。

- {download}`kernel/context.c <../../examples/tutorial/chapter_sources/u27/kernel/context.c>`（替换）。
<!-- tu-source-file unit=27 path=kernel/context.c source=examples/tutorial/chapter_sources/u27/kernel/context.c mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u27/kernel/task.c>`（替换）。
<!-- tu-source-file unit=27 path=kernel/task.c source=examples/tutorial/chapter_sources/u27/kernel/task.c mode=replace -->

- {download}`kernel/task.h <../../examples/tutorial/chapter_sources/u27/kernel/task.h>`（替换）。
<!-- tu-source-file unit=27 path=kernel/task.h source=examples/tutorial/chapter_sources/u27/kernel/task.h mode=replace -->

- {download}`kernel/uapi.c <../../examples/tutorial/chapter_sources/u27/kernel/uapi.c>`（替换）。
<!-- tu-source-file unit=27 path=kernel/uapi.c source=examples/tutorial/chapter_sources/u27/kernel/uapi.c mode=replace -->
