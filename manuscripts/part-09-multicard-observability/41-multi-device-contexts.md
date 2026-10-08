# U41：多卡 Context、Primary 与端点身份

[U40](../part-08-graphs/40-graph-update-lifetime.md) 已让排队 Graph Job 持有 Context、Version 与 resource epoch；六卡拓扑要求这些身份再绑定明确设备。U41 沿用 Context、Primary、BO 与 Stream 隔离，把端点注册前的 device、owner、epoch 和容量验证集中为一项受检操作。一个数值 handle 只有在当前 Task、指定设备和同代资源表中解析成功，才能成为 [U42](42-host-staged-transport.md) 的源或目标端点。

## 边界和执行条件

这里的端点是 RVOS 用户态保存的一份对象描述，包含卡号、Context handle、资源 epoch、BO handle 和容量。它不创建跨卡 GPUVA，也不给另一张卡暴露本卡 VRAM；卡间数据稍后要经过已锁定的客体主机页。端点注册先在指定卡上 SetDevice，再 Resolve 当前 Primary，并把解析得到的 Context/epoch 同调用者给出的 BO 包装对比。一个 Task 的旧 Primary 身份或另一张卡的 Context 不能凭一个数值相同的 handle 通过检查。

固定程序在一个和六个 PCI 设备配置下各运行两个 RVOS Task。每个 Task 都独立创建卡本地 BO，逐个注册端点，并尝试错误卡号与不对齐窗口；成功路径清理 BO 和 pin。设备数不是数组上限的替代品：Context 表 32 项、Stream 表 8 项，U41 没有扩大这些容量。状态标记只在固定测试和真实用户程序都通过后产生。

| 身份 | 由谁建立 | 每次使用前核对 | 失败结果 |
|---|---|---|---|
| Task | RVOS 调度器 | slot 与 generation | 外来对象 STALE |
| Context | KMD Context 表 | owner、device generation、resource epoch | 旧代际 STALE |
| Primary | 每 Task 每卡状态 | 选中卡与资源活动期 | 失活或旧 epoch STALE |
| BO | Context 名下显存对象 | handle、所属 Context、长度 | 错误归属或越界拒绝 |
| Window | HostRegister pin | 4 KiB 对齐、64 KiB 范围、READ 与 WRITE | INVALID 或 BUSY |

## Context 与 Primary 的所有权路径

下面按实际调用顺序阅读源码。KMD 在 RVOS 内核态核对 Task、Context 与 BO 归属；Runtime 在当前 Task 的用户态解析选中卡和 Primary 的 epoch。端点注册只保存经过验证的本卡对象描述，QEMU 设备随后只执行经 KMD 接纳的命令。这里没有 Peer BAR 映射或跨 Context 共用页表。

## Context 代际与归属

`examples/tutorial/reference/kernel/context.c` 中的以下片段负责Context 的 owner、设备代际和引用。把它与上一层的返回码连起来读，才能判断一个非零 handle 究竟仍属于哪个 Task 和哪张卡。这里保留源代码的调用顺序，较长函数在相邻代码块中续接。

```c
#include "context.h"
#include "tu_contract.h"
#if TU_UNIT >= 14
#include "gpu_vm.h"
#endif

struct TuContext {
    u32 slot_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 device_generation;
    u32 references;
    bool active;
#if TU_UNIT >= 19
    bool primary;
    bool resources_active;
    bool poisoned;
    u64 resource_epoch;
#endif
};

static TuContext tu_contexts[TU_CONTEXT_CAPACITY];

static TuContext *tu_context_owned(TuTask *owner, u64 handle)
{
    u32 lower = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuContext *context;

    if (!owner || !lower || lower > TU_CONTEXT_CAPACITY || !generation)
        return NULL;
    context = &tu_contexts[lower - 1U];
    if (!context->active || context->slot_generation != generation ||
        context->owner_slot != owner->slot ||
        context->owner_generation != owner->generation)
        return NULL;
    return context;
}
```

这一段把Context 的 owner、设备代际和引用落到具体字段和调用顺序上。输入先经过已有的 Task/Context 判定，随后才允许读取或改变对象状态。跨 Task 或旧代际 handle 必须返回 STALE，因此失败结果会在提交或释放之前返回。读到下一段时要保留对象释放前引用必须归零这一条件，不能只看函数的成功返回值。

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
#if TU_UNIT >= 19
    context->primary = false;
    context->resources_active = true;
    context->poisoned = false;
    context->resource_epoch = 1;
#endif
    *handle = ((u64)context->slot_generation << 32) |
              (u32)(context - tu_contexts + 1U);
    return TU_UAPI_OK;
}

int tu_context_destroy(TuTask *owner, u64 handle)
{
    TuContext *context = tu_context_owned(owner, handle);
```

调用者传入的 handle 在此处仍是不可信的整数；代码利用表项归属与代际把它解释成有类型的对象。Context 的 owner、设备代际和引用并不改变其他卡的资源状态。跨 Task 或旧代际 handle 必须返回 STALE，而本段的返回码让固定负例可以观察到拒绝。对象释放前引用必须归零是成功路径继续前进的前提。

```c
    if (!context)
        return TU_UAPI_STALE;
#if TU_UNIT >= 19
    if (context->primary)
        return TU_UAPI_NOT_SUPPORTED; /* Use Primary release/reset. */
#endif
    if (context->references)
        return TU_UAPI_BUSY;
#if TU_UNIT >= 14
    if (tu_gpu_vm_drop_context(context) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
#endif
    context->active = false;
#if TU_UNIT >= 18
    if (owner->current_depth &&
        owner->current_contexts[owner->current_depth - 1U] == handle)
        tu_task_current_remove_top(owner, handle);
#endif
    return TU_UAPI_OK;
}

int tu_context_info(TuTask *owner, u64 handle, u32 *device,
                    u64 *device_generation)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (!context)
        return TU_UAPI_STALE;
    if (!device || !device_generation)
        return TU_UAPI_INVALID;
    *device = context->device;
    *device_generation = context->device_generation;
    return TU_UAPI_OK;
}

void tu_context_rollback(TuTask *owner, u64 handle)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (context)
        context->active = false;
}
```

这里的顺序把验证放在状态变更之前。先确定Context 的 owner、设备代际和引用，再由后续函数承担对应的资源动作；两步之间不能重用尚未确认的身份。跨 Task 或旧代际 handle 必须返回 STALE，错误只能终止当前请求。对象释放前引用必须归零还决定了清理操作必须沿原 owner 路径进行。

```c
void tu_context_drop_owner(TuTask *owner)
{
    if (!owner)
        return;
    for (u32 slot = 0; slot < TU_CONTEXT_CAPACITY; ++slot) {
        TuContext *context = &tu_contexts[slot];

        if (context->active && context->owner_slot == owner->slot &&
            context->owner_generation == owner->generation) {
#if TU_UNIT >= 12
            if (context->references)
                panic("tutorial Context owner cleanup still referenced");
#endif
#if TU_UNIT >= 14
            if (tu_gpu_vm_drop_context(context) != TU_UAPI_OK)
                panic("tutorial Context GPUVM cleanup not quiet");
#endif
            context->active = false;
        }
    }
}

#if TU_UNIT >= 12
int tu_context_resolve(TuTask *owner, u64 handle, TuContext **out)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (!out)
        return TU_UAPI_INVALID;
    if (!context)
        return TU_UAPI_STALE;
    *out = context;
    return TU_UAPI_OK;
}

int tu_context_acquire(TuTask *owner, u64 handle, TuContext **out)
{
    TuContext *context;
#if TU_UNIT < 19
    volatile u32 *regs;
#endif
    int status;
```

表项中的数字和指针表示不同层次的身份，不能因为数值非零就直接使用。代码围绕Context 的 owner、设备代际和引用把这几个层次连接起来。跨 Task 或旧代际 handle 必须返回 STALE，尤其不能把另一卡的选择当作本卡的隐式授权。完成后仍要维持对象释放前引用必须归零。

```c
#if TU_UNIT >= 19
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

#if TU_UNIT >= 19
int tu_context_validate_identity(TuTask *owner, u64 handle,
                                 TuContext **out)
{
    TuContext *context;
    volatile u32 *regs;
    int status = tu_context_resolve(owner, handle, &context);
```

这一段展示失败边界怎样与正常路径共用同一入口。对Context 的 owner、设备代际和引用的检查通过后，调用者才会获得继续操作所需的稳定对象。跨 Task 或旧代际 handle 必须返回 STALE，不会用自动重试掩盖身份错误。对象释放前引用必须归零解释了为什么引用和销毁顺序都要明确。

```c
    if (status != TU_UAPI_OK)
        return status;
    regs = (volatile u32 *)tu_devices[context->device].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    if (regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
        context->device_generation)
        return TU_UAPI_STALE;
    if (out)
        *out = context;
    return TU_UAPI_OK;
}

int tu_context_create_primary(TuTask *owner, u32 device, u64 *handle)
{
    TuContext *context;
    int status = tu_context_create(owner, device, handle);

    if (status != TU_UAPI_OK)
        return status;
    context = tu_context_owned(owner, *handle);
    if (!context)
        panic("tutorial primary creation lost owner");
    context->primary = true;
    return TU_UAPI_OK;
}

bool tu_context_is_primary(const TuContext *context)
```

当前代码的关键是给已有对象加上可验证的作用域。Context 的 owner、设备代际和引用使 Runtime 和 KMD 对卡号的理解一致。跨 Task 或旧代际 handle 必须返回 STALE，所以不必扩大 Stream 或 Context 表。对象释放前引用必须归零在单卡和六卡配置下使用同一套检查。

## Primary 资源与当前选择

`examples/tutorial/reference/kernel/primary.c` 中的以下片段负责每卡 Primary 的 retain、资源 epoch 与运行时选择。把它与上一层的返回码连起来读，才能判断一个非零 handle 究竟仍属于哪个 Task 和哪张卡。这里保留源代码的调用顺序，较长函数在相邻代码块中续接。

```c
#include "primary.h"
#include "bo.h"
#include "fence.h"
#include "gpu_vm.h"
#include "gpuva.h"
#include "tu_contract.h"
#if TU_UNIT >= 20
#include "module.h"
#endif
#if TU_UNIT >= 29
#include "pool.h"
#endif
#if TU_UNIT >= 36
#include "graph.h"
#endif
#if TU_UNIT >= 21
#include "stream.h"
#if TU_UNIT >= 22
#include "event.h"
#endif
#endif
#include <rvos/mmio.h>

typedef struct TuPrimaryRecord {
    u32 owner_generation;
    u32 retain_count;
    u64 handle;
    bool runtime_owned;
} TuPrimaryRecord;

/* The registry, not TuContext, owns the explicit/runtime retain policy. */
static TuPrimaryRecord tu_primary[TU_TASK_CAPACITY][TU_CARD_COUNT];

static int tu_primary_record(TuTask *owner, u32 device,
                             TuPrimaryRecord **out)
{
    TuPrimaryRecord *record;
```

从调用者视角看，输入是卡号与私有 handle，输出是成功或精确的拒绝码。中间路径用每卡 Primary 的 retain、资源 epoch 与运行时选择确认身份，成功时才保存可复用的端点描述。失活身份可以查询但不能继续配置资源，旧值不能因为结构仍在内存中就被接受。切换卡号不能把另一卡 Context 变成当前对象是后续传输能安全借用端点的原因。

```c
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
```

本段把对象生命周期中的一个转折点写得很明确：验证成功才增加或使用相应引用。每卡 Primary 的 retain、资源 epoch 与运行时选择的状态变化不会直接触碰另一卡。失活身份可以查询但不能继续配置资源，调用者应停止当前操作并保留错误码。随后释放时需要检查切换卡号不能把另一卡 Context 变成当前对象。

```c
        *created = true;
    }
    *out = record;
    return TU_UAPI_OK;
}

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

void tu_primary_rollback(TuTask *owner, const TuPrimaryUndo *undo)
{
    TuPrimaryRecord *record;
    TuContext *context;
```

源码在这里处理的是局部状态，跨卡含义来自端点数组的卡号字段和 Runtime 的当前选择。每卡 Primary 的 retain、资源 epoch 与运行时选择提供可以核查的对应关系。失活身份可以查询但不能继续配置资源，不需要引入第二套 GPUVA 翻译。切换卡号不能把另一卡 Context 变成当前对象使错误路径也能按原顺序收口。

```c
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

int tu_primary_retain(TuTask *owner, u32 device, u64 *handle,
                      TuPrimaryUndo *undo)
{
    TuPrimaryRecord *record;
    TuContext *context;
    bool created;
    int status;
```

成功值只有在先前的验证仍成立时才有意义。围绕每卡 Primary 的 retain、资源 epoch 与运行时选择的代码保留了 owner、epoch 与设备代际的联系，避免把句柄当成裸地址。失活身份可以查询但不能继续配置资源，固定测试会把这种拒绝当作预期行为。继续阅读时可用切换卡号不能把另一卡 Context 变成当前对象检查每一处释放。

```c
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

这一段把每卡 Primary 的 retain、资源 epoch 与运行时选择落到具体字段和调用顺序上。输入先经过已有的 Task/Context 判定，随后才允许读取或改变对象状态。失活身份可以查询但不能继续配置资源，因此失败结果会在提交或释放之前返回。读到下一段时要保留切换卡号不能把另一卡 Context 变成当前对象这一条件，不能只看函数的成功返回值。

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
#if TU_UNIT >= 36
    status = tu_graph_scope_preflight(context);
#endif
#if TU_UNIT >= 22
    if (status == TU_UAPI_OK)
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
```

调用者传入的 handle 在此处仍是不可信的整数；代码利用表项归属与代际把它解释成有类型的对象。每卡 Primary 的 retain、资源 epoch 与运行时选择并不改变其他卡的资源状态。失活身份可以查询但不能继续配置资源，而本段的返回码让固定负例可以观察到拒绝。切换卡号不能把另一卡 Context 变成当前对象是成功路径继续前进的前提。

```c
    if (status == TU_UAPI_OK)
        status = tu_primary_card_quiet(context);
    if (status != TU_UAPI_OK)
        return status;
    /* No physical Reset, owner-wide sweep, progress, or recovery path. */
#if TU_UNIT >= 36
    status = tu_graph_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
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

这里的顺序把验证放在状态变更之前。先确定每卡 Primary 的 retain、资源 epoch 与运行时选择，再由后续函数承担对应的资源动作；两步之间不能重用尚未确认的身份。失活身份可以查询但不能继续配置资源，错误只能终止当前请求。切换卡号不能把另一卡 Context 变成当前对象还决定了清理操作必须沿原 owner 路径进行。

## Runtime 解析与 BO 包装

`examples/tutorial/reference/user/runtime.c` 中的以下片段负责SetDevice、Resolve、Malloc 与 Copy 的组合。把它与上一层的返回码连起来读，才能判断一个非零 handle 究竟仍属于哪个 Task 和哪张卡。这里保留源代码的调用顺序，较长函数在相邻代码块中续接。

```c
#include "runtime.h"

static void tu_runtime_header(TuUapiHeader *header, TuU32 bytes)
{
    header->version = TU_UAPI_VERSION;
    header->size = bytes;
    header->reserved[0] = 0;
    header->reserved[1] = 0;
}

TuS64 tu_runtime_set_device(TuU32 device)
{
    TuPrimaryDevice request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.device = device;
    return tu_gpu_request(TU_UAPI_RUNTIME_SET_DEVICE, &request,
                          sizeof(request));
}

TuS64 tu_runtime_resolve(TuRuntimeResolve *resolved)
{
    TuRuntimeResolve request = {0};
    TuS64 status;

    if (!resolved)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    status = tu_gpu_request(TU_UAPI_RUNTIME_RESOLVE, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        resolved->header.version = request.header.version;
        resolved->header.size = request.header.size;
        resolved->header.reserved[0] = request.header.reserved[0];
        resolved->header.reserved[1] = request.header.reserved[1];
        resolved->device = request.device;
        resolved->reserved = request.reserved;
        resolved->context = request.context;
        resolved->resource_epoch = request.resource_epoch;
    }
    return status;
}
```

表项中的数字和指针表示不同层次的身份，不能因为数值非零就直接使用。代码围绕SetDevice、Resolve、Malloc 与 Copy 的组合把这几个层次连接起来。缓存的 BO 必须和当前 Context 与 epoch 再次匹配，尤其不能把另一卡的选择当作本卡的隐式授权。完成后仍要维持失败不会把错误卡号的 BO 解释为可用。

```c
static TuS64 tu_runtime_check(const TuRuntimeBuffer *buffer)
{
    TuRuntimeResolve resolved;
    TuS64 status;

    if (!buffer || !buffer->bo || !buffer->context ||
        !buffer->resource_epoch)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    return resolved.context == buffer->context &&
           resolved.resource_epoch == buffer->resource_epoch ?
           TU_UAPI_OK : TU_UAPI_STALE;
}

TuS64 tu_runtime_malloc(TuU64 bytes, TuRuntimeBuffer *buffer)
{
    TuRuntimeResolve resolved;
    TuBoCreate request = {0};
    TuS64 status;

    if (!buffer || !bytes)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    request.bytes = bytes;
    status = tu_gpu_request(TU_UAPI_BO_CREATE, &request,
                            sizeof(request));
    if (status != TU_UAPI_OK)
        return status;
    buffer->context = resolved.context;
    buffer->bo = request.handle;
    buffer->resource_epoch = resolved.resource_epoch;
    buffer->bytes = bytes;
    return TU_UAPI_OK;
}
```

这一段展示失败边界怎样与正常路径共用同一入口。对SetDevice、Resolve、Malloc 与 Copy 的组合的检查通过后，调用者才会获得继续操作所需的稳定对象。缓存的 BO 必须和当前 Context 与 epoch 再次匹配，不会用自动重试掩盖身份错误。失败不会把错误卡号的 BO 解释为可用解释了为什么引用和销毁顺序都要明确。

```c
TuS64 tu_runtime_copy(const TuRuntimeBuffer *buffer, TuU64 offset,
                      void *user, TuU64 bytes, TuU32 direction)
{
    TuBoCopy request = {0};
    TuS64 status = tu_runtime_check(buffer);

    if (status != TU_UAPI_OK)
        return status;
    if (!user || !bytes || offset > buffer->bytes ||
        bytes > buffer->bytes - offset)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = buffer->context;
    request.handle = buffer->bo;
    request.offset = offset;
    request.user_va = (TuU64)(unsigned long)user;
    request.bytes = bytes;
    request.direction = direction;
    return tu_gpu_request(TU_UAPI_BO_COPY, &request, sizeof(request));
}

TuS64 tu_runtime_free(TuRuntimeBuffer *buffer)
{
    TuBoDestroy request = {0};
    TuS64 status = tu_runtime_check(buffer);

    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = buffer->context;
    request.handle = buffer->bo;
    status = tu_gpu_request(TU_UAPI_BO_DESTROY, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        buffer->context = 0;
        buffer->bo = 0;
        buffer->resource_epoch = 0;
        buffer->bytes = 0;
    }
    return status;
}
```

当前代码的关键是给已有对象加上可验证的作用域。SetDevice、Resolve、Malloc 与 Copy 的组合使 Runtime 和 KMD 对卡号的理解一致。缓存的 BO 必须和当前 Context 与 epoch 再次匹配，所以不必扩大 Stream 或 Context 表。失败不会把错误卡号的 BO 解释为可用在单卡和六卡配置下使用同一套检查。

```c
#if TU_UNIT >= 28
TuS64 tu_runtime_stream_create(TuU64 *stream)
{
    TuRuntimeResolve resolved;
    TuStreamCreate request = {0};
    TuS64 status;

    if (!stream)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    status = tu_gpu_request(TU_UAPI_STREAM_CREATE, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *stream = request.stream;
    return status;
}

static TuS64 tu_runtime_stream_handle(TuU32 operation, TuU64 stream)
{
    TuStreamHandle request = {0};
```

从调用者视角看，输入是卡号与私有 handle，输出是成功或精确的拒绝码。中间路径用SetDevice、Resolve、Malloc 与 Copy 的组合确认身份，成功时才保存可复用的端点描述。缓存的 BO 必须和当前 Context 与 epoch 再次匹配，旧值不能因为结构仍在内存中就被接受。失败不会把错误卡号的 BO 解释为可用是后续传输能安全借用端点的原因。

## 最小端点及窗口验证

`examples/tutorial/reference/user/transport.c` 中的以下片段负责端点注册时的卡号、Context 与 BO 长度校验。把它与上一层的返回码连起来读，才能判断一个非零 handle 究竟仍属于哪个 Task 和哪张卡。这里保留源代码的调用顺序，较长函数在相邻代码块中续接。

```c
#include "transport.h"

#define TU_WINDOW_READY 1U
#define TU_WINDOW_D2H 2U
#define TU_WINDOW_H2D 3U

static void header(TuUapiHeader *value, TuU32 size)
{
    value->version = TU_UAPI_VERSION;
    value->size = size;
    value->reserved[0] = value->reserved[1] = 0;
}

static TuS64 on_card(TuU32 card, const TuTransportEndpoint *endpoint)
{
    TuRuntimeResolve current;
    TuS64 status = tu_runtime_set_device(card);

    if (status != TU_UAPI_OK)
        return status;
    status = tu_runtime_resolve(&current);
    if (status != TU_UAPI_OK)
        return status;
    return current.device == card &&
           current.context == endpoint->buffer.context &&
           current.resource_epoch == endpoint->buffer.resource_epoch ?
           TU_UAPI_OK : TU_UAPI_STALE;
}

TuS64 tu_transport_endpoint(TuTransport *transport, TuU32 index,
                            TuU32 device,
                            const TuRuntimeBuffer *buffer)
{
    return tu_transport_endpoint_span(transport, index, device, buffer,
                                      0U, 0U);
}

TuS64 tu_transport_endpoint_span(TuTransport *transport, TuU32 index,
                                 TuU32 device,
                                 const TuRuntimeBuffer *buffer,
                                 TuU32 source_offset, TuU32 target_offset)
{
    TuTransportEndpoint endpoint;
    TuS64 status;
```

`tu_transport_endpoint` 是零偏移便捷入口，实际注册由 `tu_transport_endpoint_span` 完成。它先拒绝非法索引、卡号、空身份和越界偏移，再调用 `on_card` 核对当前 Task 在该卡的 Primary Context 与 epoch。验证成功才保存端点副本；此处既不提交 DMA，也不取得另一卡的显存地址。窗口注册是后续独立步骤，失败时应保留原状态和返回码。

```c
    if (!transport || !buffer || index >= TU_TRANSPORT_ENDPOINTS ||
        device >= 6U || !buffer->context ||
        !buffer->bo || !buffer->resource_epoch ||
        buffer->bytes < TU_TRANSPORT_PAGE ||
        source_offset >= buffer->bytes || target_offset >= buffer->bytes)
        return TU_UAPI_INVALID;
    endpoint.buffer = *buffer;
    endpoint.device = device;
    endpoint.source_offset = source_offset;
    endpoint.target_offset = target_offset;
    status = on_card(device, &endpoint);
    if (status != TU_UAPI_OK)
        return status;
    transport->endpoints[index] = endpoint;
    if (transport->count <= index)
        transport->count = index + 1U;
    return TU_UAPI_OK;
}

TuS64 tu_transport_window(TuTransport *transport, TuU32 slot,
                          void *aligned_page)
{
    TuHostRegister request = {0};
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS || !aligned_page ||
        ((TuU64)(unsigned long)aligned_page & 4095U))
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state)
        return TU_UAPI_BUSY;
    header(&request.header, sizeof(request));
    request.user_va = (TuU64)(unsigned long)aligned_page;
    request.bytes = TU_TRANSPORT_PAGE;
    request.access = TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE;
    status = tu_gpu_request(TU_UAPI_HOST_REGISTER, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        window->host = aligned_page;
        window->pin = request.pin;
        window->state = TU_WINDOW_READY;
    }
    return status;
}
```

源码在这里处理的是局部状态，跨卡含义来自端点数组的卡号字段和 Runtime 的当前选择。端点注册时的卡号、Context 与 BO 长度校验提供可以核查的对应关系。页窗口必须对齐且不得重复 pin，不需要引入第二套 GPUVA 翻译。U41 只建立端点身份，不跨设备直接寻址使错误路径也能按原顺序收口。

> **示意片段**：说明传输窗口将源/目标卡、字节数和 owner 一并绑定。

```c
static TuS64 copy(TuTransport *transport, TuTransportWindow *window,
                  TuU32 endpoint_index, TuU64 stream, TuU32 direction)
{
    const TuTransportEndpoint *endpoint = &transport->endpoints[endpoint_index];
    TuCopyAsync request = {0};
    TuS64 status = on_card(endpoint->device, endpoint);

    if (status != TU_UAPI_OK)
        return status;
    header(&request.header, sizeof(request));
    request.context = endpoint->buffer.context;
    request.stream = stream;
    request.pin = window->pin;
    request.bo = endpoint->buffer.bo;
    request.bytes = window->bytes;
    request.direction = direction;
```

成功值只有在先前的验证仍成立时才有意义。围绕端点注册时的卡号、Context 与 BO 长度校验的代码保留了 owner、epoch 与设备代际的联系，避免把句柄当成裸地址。页窗口必须对齐且不得重复 pin，固定测试会把这种拒绝当作预期行为。继续阅读时可用U41 只建立端点身份，不跨设备直接寻址检查每一处释放。

## 固定用户程序

`examples/tutorial/tests/user/u41.c` 中的以下片段负责单卡与六卡共享的端点和窗口负例。把它与上一层的返回码连起来读，才能判断一个非零 handle 究竟仍属于哪个 Task 和哪张卡。这里保留源代码的调用顺序，较长函数在相邻代码块中续接。

```c
#include "transport.h"

_Alignas(4096) static unsigned char page[TU_TRANSPORT_PAGE];
static TuTransport transport;
static TuRuntimeBuffer buffer[6];

static TuU32 cards(void)
{
    TuDeviceQuery query = {0};

    query.header.version = TU_UAPI_VERSION;
    query.header.size = sizeof(query);
    return tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                          sizeof(query)) == TU_UAPI_OK ? query.count : 0;
}

int main(int slot)
{
    TuU32 count = cards();

    if (tu_user_yield() != TU_UAPI_OK)
        return 5;
    if (!count || count > 6U ||
        tu_transport_window(&transport, 4U, page) != TU_UAPI_INVALID ||
        tu_transport_window(&transport, 0U, page + 1U) != TU_UAPI_INVALID)
        return 1;
    for (TuU32 card = 0; card < count; ++card) {
        if (tu_runtime_set_device(card) != TU_UAPI_OK ||
            tu_runtime_malloc(TU_TRANSPORT_PAGE, &buffer[card]) != TU_UAPI_OK ||
            tu_transport_endpoint(&transport, card, card,
                                   &buffer[card]) != TU_UAPI_OK ||
            tu_transport_endpoint(&transport, card, (card + 1U) % count,
                                   &buffer[card]) !=
                (count == 1U ? TU_UAPI_OK : TU_UAPI_STALE))
            return 2;
    }
    if (tu_transport_window(&transport, 0U, page) != TU_UAPI_OK ||
        tu_transport_window(&transport, 0U, page) != TU_UAPI_BUSY ||
        tu_transport_unregister(&transport, 0U) != TU_UAPI_OK ||
        tu_transport_unregister(&transport, 0U) != TU_UAPI_STALE)
        return 3;
    for (TuU32 card = 0; card < count; ++card)
        if (tu_runtime_set_device(card) != TU_UAPI_OK ||
```

这一段把单卡与六卡共享的端点和窗口负例落到具体字段和调用顺序上。输入先经过已有的 Task/Context 判定，随后才允许读取或改变对象状态。跨卡 Context 查询应被旧身份拒绝，因此失败结果会在提交或释放之前返回。读到下一段时要保留两个 Task 各自完成一次 yield 与清理这一条件，不能只看函数的成功返回值。

```c
            tu_runtime_free(&buffer[card]) != TU_UAPI_OK)
            return 4;
    (void)slot;
    return 0;
}
```

调用者传入的 handle 在此处仍是不可信的整数；代码利用表项归属与代际把它解释成有类型的对象。单卡与六卡共享的端点和窗口负例并不改变其他卡的资源状态。跨卡 Context 查询应被旧身份拒绝，而本段的返回码让固定负例可以观察到拒绝。两个 Task 各自完成一次 yield 与清理是成功路径继续前进的前提。

## 运行与验收

在受管服务器的源镜像内执行 python3 examples/tutorial/run.py --unit 41 --profile reference --devices 1，随后把设备数改为 6 再运行。单卡应得到 42 个累计标记，六卡还应在串口中列出六个真实 BDF；TU U41 CHECK endpoint-context=1 window=1 cards=N 是本章固定断言摘要。development 仍是独立 TODO/NOT_SUPPORTED 骨架，只要求可编译，不能以 reference 的运行记录替它宣布通过。U40 的 41 个标记是回归基线，新增 U41 标记只有在前驱全部成功后才打印。

若错误卡号被接受，首先检查 Resolve 是否真的在指定卡后执行，再检查 Context 与 epoch 是否都参与比较。若 HostRegister 返回 BUSY，核对窗口是否已注册或页区间是否与另一 pin 重叠；若卸载时仍 BUSY，先查还有没有异步 Copy 引用。这个检查路径避免把端点注册误认为数据已经传输，也让 U42 的窗口生命周期有可以复用的前置条件。

## 与现有机制的关系

[U42](42-host-staged-transport.md) 将 U41 已核对的端点接到源 D2H、pinned host slot 与目标 H2D，窗口状态继续沿 owner/device/epoch 验证。U41 本身只登记身份，不提交跨卡 DMA；注册成功与实际数据完成由不同标记证明。CUDA、HIP 与 Level Zero 的设备作用域可作为对象归属参照，本章端点字段和错误码仍由 RVOS 私有路径定义。
