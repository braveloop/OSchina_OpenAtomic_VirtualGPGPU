# 第30章：Module与Kernel Launch实现

配套程序：U29；运行时使用 `UNIT=29`。

[U28](../part-05-vm-context-management/29-runtime-primary-context.md) 已确定 Runtime 在显式 current 与隐式 Primary 间如何选择 Context；U29 让这个 Context 持有 Module 代码和每次提交私有的参数工作区。加载时固定程序字节与权限，提交时复制参数到作业拥有的存储，Fence 退休前不能改写或释放仍被设备读取的输入。`module.h/.c` 的加载、启动和清理函数共同约束 owner、Context 与 reset generation，为 [U30](31-streams.md) 的排队提交提供作业对象。

## 私有工作区与接口

完整源码：{download}`module.h <../../examples/tutorial/reference/kernel/module.h>`、{download}`module.c <../../examples/tutorial/reference/kernel/module.c>`。以下长函数按连续代码段呈现；标为“示意片段”的旧 `TU_UNIT` 守卫仅保留历史结构说明，现行能力门控见下载源码的 `TU_HAS_UNIT_xx`。

### 接口声明

> **示意片段**：说明 Module API 将镜像、句柄与参数入口限定在 Task/Context 范围。

```c
#ifndef RVOS_TUTORIAL_MODULE_H
#define RVOS_TUTORIAL_MODULE_H

#include "context.h"

#define TU_MODULE_CAPACITY 16U

int tu_module_load(TuTask *owner, u64 context_handle,
                   const void *image, u32 image_bytes, u32 param_bytes,
                   u32 entry_offset, u64 *module_handle);
int tu_module_unload(TuTask *owner, u64 module_handle);
int tu_module_function_get(TuTask *owner, u64 module_handle,
                            const char name[8], u64 *function_handle);
int tu_module_launch_sync(TuTask *owner, u64 context_handle,
                           u64 function_handle, const void *params,
                           u32 param_bytes, u32 grid, u32 block,
                           u32 shared_bytes);
int tu_module_scope_preflight(TuContext *context);
int tu_module_scope_drop(TuContext *context);
int tu_module_drop_owner(TuTask *owner);
/* Trusted BO bridge: only the active Module workspace may upload under hold. */
bool tu_module_upload_authorized(TuTask *owner, u64 context_handle,
                                  u64 bo_handle, u32 bytes);
#if TU_UNIT >= 23
int tu_module_job_prepare(TuTask *owner, u64 context_handle,
                          u64 function_handle, const void *params,
                          u32 param_bytes, u32 grid, u32 block,
                          u32 shared_bytes, u64 *job_handle, u32 *device);
int tu_module_job_start(u64 job_handle);
int tu_module_job_poll(u64 job_handle);
int tu_module_job_reap(u64 job_handle, int *result);
int tu_module_job_cancel(u64 job_handle);
#endif

#endif
```

头文件集中声明模块装载、函数查询、作业准备与作用域清理的受信入口。内核按 owner 与代际生成句柄，用它解析模块身份；GPUVA 则定位设备取指的代码地址。调用者在作业完成前保持 Context 与私有代码对象的引用。

```c
static TuModuleWorkspace *tu_module_workspace(TuContext *context)
{
    for (u32 i = 0; i < TU_CONTEXT_CAPACITY; ++i)
        if (tu_workspaces[i].active &&
            tu_workspaces[i].context == context)
            return &tu_workspaces[i];
    for (u32 i = 0; i < TU_CONTEXT_CAPACITY; ++i)
        if (!tu_workspaces[i].active)
            return &tu_workspaces[i];
    return NULL;
}

```

工作区按 Context 指针先查已有记录，再寻找空槽。它不根据用户传入的 VA 猜测代码对象归属。没有可用槽时后续创建必须失败。

```c
static int tu_module_workspace_release(TuTask *owner,
                                        TuModuleWorkspace *workspace)
{
    int status;

    if (!workspace || !workspace->active || workspace->modules ||
        workspace->busy)
        return TU_UAPI_BUSY;
    if (workspace->mapped) {
        status = tu_gpu_vm_module_unmap(owner, workspace->context_handle,
                                        workspace->va, TU_MODULE_PAGE);
        if (status != TU_UAPI_OK)
            return status;
        workspace->mapped = false;
    }
    if (workspace->va) {
        status = workspace->va_private ?
            tu_gpuva_module_release(owner, workspace->context_handle,
                                     workspace->va, TU_MODULE_PAGE) :
            tu_gpuva_release(owner, workspace->context_handle,
                              workspace->va, TU_MODULE_PAGE);
        if (status != TU_UAPI_OK)
            return status;
        workspace->va = 0;
    }
    if (workspace->bo) {
        status = workspace->bo_private ?
            tu_bo_module_destroy(owner, workspace->context_handle,
                                  workspace->bo, TU_BO_ROLE_MODULE_PARAMS) :
            tu_bo_destroy(owner, workspace->context_handle, workspace->bo);
        if (status != TU_UAPI_OK)
            return status;
        workspace->bo = 0;
    }
    *workspace = (TuModuleWorkspace){0};
    return TU_UAPI_OK;
}

```

释放工作区按已取得的映射、VA、BO 标志逐项回收。任何释放错误会留下仍可追踪的记录，避免把残留的私有对象伪装成空槽。所有资源归还以后才将工作区结构清零。

```c
static int tu_module_workspace_create(TuTask *owner, u64 handle,
                                       TuContext *context,
                                       TuModuleWorkspace **out)
{
    TuModuleWorkspace *workspace = tu_module_workspace(context);
    int status;

    if (!workspace)
        return TU_UAPI_NO_MEMORY;
    if (workspace->active) {
        if (!workspace->modules || !workspace->bo || !workspace->va ||
            !workspace->mapped || !workspace->bo_private ||
            !workspace->va_private)
            return TU_UAPI_EXECUTION;
        if (workspace->context_handle != handle || workspace->busy)
            return TU_UAPI_BUSY;
        *out = workspace;
        return TU_UAPI_OK;
    }
    *workspace = (TuModuleWorkspace){.context = context,
                                     .context_handle = handle,
                                     .owner_slot = owner->slot,
                                     .owner_generation = owner->generation,
                                     .active = true};
    status = tu_bo_module_create(owner, handle, TU_MODULE_PAGE,
                                 &workspace->bo);
    if (status == TU_UAPI_OK)
        status = tu_gpuva_reserve(owner, handle, 0, TU_MODULE_PAGE,
                                  &workspace->va);
    if (status == TU_UAPI_OK) {
        status = tu_gpu_vm_module_map(owner, handle, workspace->va,
                                      workspace->bo, TU_MODULE_PAGE,
                                      TU_VM_ACCESS_R);
        if (status == TU_UAPI_OK)
            workspace->mapped = true;
    }
    if (status == TU_UAPI_OK) {
        status = tu_bo_module_mark(owner, handle, workspace->bo,
                                   TU_BO_ROLE_MODULE_PARAMS);
        if (status == TU_UAPI_OK)
            workspace->bo_private = true;
    }
    if (status == TU_UAPI_OK) {
        status = tu_gpuva_module_mark(owner, handle, workspace->va,
                                      TU_MODULE_PAGE);
        if (status == TU_UAPI_OK)
            workspace->va_private = true;
    }
    if (status != TU_UAPI_OK) {
        if (tu_module_workspace_release(owner, workspace) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        return status;
    }
    *out = workspace;
    return TU_UAPI_OK;
}

```

已有工作区必须同时具备 BO、VA、映射和私有标志，半构造状态不能复用。新工作区按 BO 到 VA 再到映射的次序取得资源。失败走同一释放函数逆序收口。

```c
static int tu_module_release_resources(TuModule *module)
{
    TuModuleWorkspace *workspace = module->workspace;
    int status;

    if (module->job_active || module->uses || module->poisoned ||
        tu_gpu_vm_external_busy(module->context) ||
        (workspace && workspace->busy))
        return TU_UAPI_BUSY;
    if (module->mapped) {
        status = tu_gpu_vm_module_unmap(module->owner,
                                        module->context_handle,
                                        module->va, TU_MODULE_PAGE);
        if (status == TU_UAPI_BUSY)
            return status; /* Preflight rejected before changing a PTE. */
        if (status != TU_UAPI_OK)
            goto unsafe;
        module->mapped = false;
    }
    if (module->va) {
        status = module->va_private ?
            tu_gpuva_module_release(module->owner, module->context_handle,
                                     module->va, TU_MODULE_PAGE) :
            tu_gpuva_release(module->owner, module->context_handle,
                              module->va, TU_MODULE_PAGE);
        if (status != TU_UAPI_OK)
            goto unsafe;
        module->va = 0;
    }
```

资源释放先拒绝活跃 Job、uses、中毒状态与外部 VM 占用。私有映射解除与 BO、VA 销毁需要保持原 Context 关联。若某一步无法确认安全，模块继续保留而不是让槽位立即重用。

```c
    if (module->bo) {
        status = module->bo_private ?
            tu_bo_module_destroy(module->owner, module->context_handle,
                                  module->bo, TU_BO_ROLE_MODULE_CODE) :
            tu_bo_destroy(module->owner, module->context_handle,
                           module->bo);
        if (status != TU_UAPI_OK)
            goto unsafe;
        module->bo = 0;
    }
    if (workspace) {
        if (!workspace->modules)
            return TU_UAPI_EXECUTION;
        if (workspace->modules == 1U) {
            workspace->modules = 0;
            status = tu_module_workspace_release(module->owner, workspace);
            if (status != TU_UAPI_OK) {
                workspace->modules = 1U;
                goto unsafe;
            }
        } else {
            --workspace->modules;
        }
    }
    tu_context_put(module->context);
    module->context = NULL;
    module->active = false;
    return TU_UAPI_OK;
unsafe:
    module->poisoned = true; /* Never hide a retained DMA/PT/object ref. */
    return status;
}

```

后半依照已完成的释放标志逐项减去工作区模块数。最后一个模块还需要拆掉共享工作区，普通模块仅递减引用。所有路径成功后才 put Context，失败则保留 poisoned 记录。

## 模块装载与句柄

### 模块加载（上段）

> **示意片段**：示意 Module 装载时验证镜像范围、权限和 Task 所有权。

```c
int tu_module_load(TuTask *owner, u64 context_handle,
                   const void *image, u32 image_bytes, u32 param_bytes,
                   u32 entry_offset, u64 *module_handle)
{
    TuContext *context;
    TuModule *module = NULL;
    TuModuleWorkspace *workspace;
    int status;

    if (!owner || !module_handle || !image || !image_bytes ||
        image_bytes > TU_MODULE_IMAGE_MAX || (image_bytes & 3U) ||
        param_bytes > TU_MODULE_PARAMS_MAX || (entry_offset & 3U) ||
        entry_offset >= image_bytes)
        return TU_UAPI_INVALID;
    *module_handle = 0;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    workspace = tu_module_workspace(context);
    if (workspace && workspace->active && !workspace->modules) {
        tu_context_put(context);
        return TU_UAPI_EXECUTION; /* Failed private construction is retained. */
    }
    if (tu_gpu_vm_external_busy(context) ||
        (workspace && workspace->active && workspace->busy)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#if TU_UNIT >= 23
    if (tu_stream_device_busy(tu_context_device(context))) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    for (u32 i = 0; i < TU_MODULE_CAPACITY; ++i)
        if (!tu_modules[i].active && tu_modules[i].generation != ~0U) {
            module = &tu_modules[i];
            break;
        }
    if (!module) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    {
        u32 generation = module->generation + 1U;

        *module = (TuModule){0};
        module->generation = generation;
    }
    module->owner = owner;
    module->owner_slot = owner->slot;
    module->owner_generation = owner->generation;
```

装载先校验代码字节数、参数上限及 entry 对齐，并取得真正所属 Context。Stream 或 VM 忙时不能新建私有代码对象。选定代际槽后记录 owner tuple 与入口元数据。

> **示意片段**：说明 Module 将 Context 引用固定到卸载或最后一次使用结束。

```c
    module->context = context;
    module->context_handle = context_handle;
    module->image_bytes = image_bytes;
    module->param_bytes = param_bytes;
    module->entry_offset = entry_offset;
    module->resource_epoch = tu_context_resource_epoch(context);
    module->active = true;
    module->poisoned = false;
    status = tu_bo_module_create(owner, context_handle, TU_MODULE_PAGE,
                                 &module->bo);
    if (status == TU_UAPI_OK)
        status = tu_gpuva_reserve(owner, context_handle, 0,
                                  TU_MODULE_PAGE, &module->va);
    if (status == TU_UAPI_OK)
        status = tu_bo_module_code_upload(owner, context_handle,
                                           module->bo, image, image_bytes);
    if (status == TU_UAPI_OK) {
        status = tu_gpu_vm_module_map(owner, context_handle, module->va,
                                      module->bo, TU_MODULE_PAGE,
                                      TU_VM_ACCESS_R | TU_VM_ACCESS_X);
        if (status == TU_UAPI_OK)
            module->mapped = true;
    }
    if (status == TU_UAPI_OK) {
        status = tu_bo_module_mark(owner, context_handle, module->bo,
                                   TU_BO_ROLE_MODULE_CODE);
        if (status == TU_UAPI_OK)
            module->bo_private = true;
    }
    if (status == TU_UAPI_OK) {
        status = tu_gpuva_module_mark(owner, context_handle, module->va,
                                      TU_MODULE_PAGE);
        if (status == TU_UAPI_OK)
            module->va_private = true;
    }
    if (status == TU_UAPI_OK) {
        status = tu_module_workspace_create(owner, context_handle, context,
                                             &workspace);
        if (status == TU_UAPI_OK) {
            module->workspace = workspace;
            ++workspace->modules;
        }
    }
    if (status != TU_UAPI_OK) {
        if (tu_module_release_resources(module) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        return status;
    }
    *module_handle = tu_module_handle(module, false);
    return TU_UAPI_OK;
}

```

后半建立模块私有 BO、VA 和映射，并把代码上传到设备。每取得一层资源就记录状态，失败才有办法按层回收。只有完整装载成功才把新句柄返还调用者。

```c
int tu_module_unload(TuTask *owner, u64 module_handle)
{
    TuModule *module = tu_module_owned(owner, module_handle, false);

    if (!module)
        return TU_UAPI_STALE;
    if (module->job_active || module->uses)
        return TU_UAPI_BUSY;
    if (module->poisoned)
        return TU_UAPI_EXECUTION;
#if TU_HAS_UNIT_18
    if (tu_stream_device_busy(tu_context_device(module->context)))
        return TU_UAPI_BUSY;
#endif
    return tu_module_release_resources(module);
}

```

卸载先解析 owner 的模块句柄，活跃作业与 uses 会直接阻止。中毒模块返回 EXECUTION 并保留其代码、参数与引用，供受控收口。Stream 卡级忙门也必须在调用底层释放前通过。

```c
int tu_module_function_get(TuTask *owner, u64 module_handle,
                            const char name[8], u64 *function_handle)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    TuModule *module = tu_module_owned(owner, module_handle, false);
    TuContext *current;
    int status;

    if (!module)
        return TU_UAPI_STALE;
    if (!name || !function_handle)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < sizeof(main_name); ++i)
        if (name[i] != main_name[i])
            return TU_UAPI_INVALID;
    if (module->poisoned)
        return TU_UAPI_EXECUTION;
    status = tu_context_acquire(owner, module->context_handle, &current);
    if (status != TU_UAPI_OK)
        return status;
    if (current != module->context ||
        tu_context_resource_epoch(current) != module->resource_epoch) {
        tu_context_put(current);
        return TU_UAPI_STALE;
    }
    tu_context_put(current);
    *function_handle = tu_module_handle(module, true);
    return TU_UAPI_OK;
}

```

函数查询接受模块内已定义的名字，而不是任意用户给的入口地址。查询期间再次核对 Context 身份和资源 epoch。成功返回的是带代际的函数句柄，后续 Job 仍须重新验证。

```c
bool tu_module_upload_authorized(TuTask *owner, u64 context_handle,
                                  u64 bo_handle, u32 bytes)
{
    for (u32 i = 0; i < TU_MODULE_CAPACITY; ++i) {
        const TuModule *module = &tu_modules[i];
        const TuModuleWorkspace *workspace = module->workspace;

        if (module->active && module->owner == owner &&
            module->context_handle == context_handle &&
            module->job_active && !module->poisoned && workspace &&
            workspace->active && workspace->busy &&
            workspace->bo == bo_handle && bytes <= module->param_bytes)
            return true;
    }
    return false;
}

```

参数上传授权把当前活跃 Job、工作区 BO、参数长度和 Context 一起匹配。任一关系不成立都不能使用模块私有 BO。这个检查只回答授权，不发布 DMA 或修改对象。

## 参数阶段与计算阶段

### 作业完成

```c
static int tu_module_job_finish(TuModuleJob *job, int result)
{
    TuModule *module = job->module;

    if (result == TU_UAPI_NOT_READY)
        result = TU_UAPI_EXECUTION; /* Accepted work cannot retire pending. */

    if (job->ticket) {
        if (tu_fence_destroy(job->owner, job->ticket) != TU_UAPI_OK) {
            job->state = TU_MODULE_JOB_UNSAFE;
            module->poisoned = true;
            return TU_UAPI_EXECUTION;
        }
        job->ticket = 0;
    }
    if (!module->job_active || !module->uses ||
        !module->workspace || !module->workspace->busy) {
        job->state = TU_MODULE_JOB_UNSAFE;
        module->poisoned = true;
        return TU_UAPI_EXECUTION;
    }
    module->job_active = false;
    module->workspace->busy = false;
    --module->uses;
    tu_gpu_vm_hold_end(job->context); /* Separate from the Fence's hold. */
    tu_context_put(job->context);
    job->context = NULL;
    if (result == TU_UAPI_EXECUTION || result == TU_UAPI_STALE)
        module->poisoned = true;
    job->result = result;
    job->state = TU_MODULE_JOB_TERMINAL;
    return result;
}

```

作业终态先处理 Fence、工作区 busy 和模块 uses，再归还 VM hold 与 Context 引用。执行或代际失败会让模块保留 poisoned 状态。结果写入终态槽后才可供 Stream 收获。

```c
static int tu_module_job_dispatch(TuModuleJob *job)
{
    TuModule *module = job->module;
    int status = tu_gpu_vm_submit_fenced(job->owner, job->context_handle,
                                          module->va + module->entry_offset,
                                          module->workspace->va, job->grid,
                                          job->block, job->shared,
                                          &job->ticket);

    if (status == TU_UAPI_BUSY) {
#if TU_HAS_UNIT_36
        job->ticket = 0; /* Reserve was rolled back before publication. */
        job->state = TU_MODULE_JOB_DISPATCH_READY;
        return TU_UAPI_NOT_READY;
#endif
    }
    if (status != TU_UAPI_OK)
        return tu_module_job_finish(job, status);
    job->state = TU_MODULE_JOB_RUNNING;
    return TU_UAPI_NOT_READY;
}

```

计算提交通过 VM Fence 发布，硬件 BUSY 时 U36 保留 DISPATCH_READY 以待重试。BUSY 不代表内核执行失败，也不允许重复上传已经提交的 PARAM。真正的提交错误才进入作业终态。

```c
static void tu_module_job_fail_prepared(TuModuleJob *job, int result)
{
    if (result == TU_UAPI_NOT_READY)
        result = TU_UAPI_EXECUTION;
    if (!job->module->uses)
        panic("tutorial queued Module reference underflow");
    --job->module->uses;
    tu_gpu_vm_hold_end(job->context);
    tu_context_put(job->context);
    job->context = NULL;
    job->result = result;
    job->state = TU_MODULE_JOB_TERMINAL;
    if (result == TU_UAPI_EXECUTION || result == TU_UAPI_STALE)
        job->module->poisoned = true;
}

```

尚未开始的 Job 取消只需撤销模块 uses、VM hold 与 Context 引用。NOT_READY 不可当作取消结果，因此先规范为执行错误。这里不会碰已在硬件里的 PARAM 或 DISPATCH。

```c
int tu_module_job_prepare(TuTask *owner, u64 context_handle,
                          u64 function_handle, const void *params,
                          u32 param_bytes, u32 grid, u32 block,
                          u32 shared_bytes, u64 *job_handle, u32 *device)
{
    TuModule *module;
    TuModuleJob *job = NULL;
    TuContext *context;
    u32 generation;
    int status;

    if (!owner || !job_handle || !device || (!params && param_bytes) ||
        !grid || grid > 16U || block < 32U || block > 128U ||
        (block & 31U) || shared_bytes > 4096U)
        return TU_UAPI_INVALID;
    module = tu_module_owned(owner, function_handle, true);
    if (!module || module->context_handle != context_handle)
        return TU_UAPI_STALE;
    if (param_bytes != module->param_bytes)
        return TU_UAPI_INVALID;
    if (module->poisoned)
        return TU_UAPI_EXECUTION;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context != module->context ||
        tu_context_resource_epoch(context) != module->resource_epoch) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
#if TU_HAS_UNIT_18
    if (tu_pool_context_closing(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    if (!module->workspace || !module->workspace->active ||
        module->uses == ~0U) {
        tu_context_put(context);
```

准备先验证形状和函数句柄，再把函数的 Context 与资源 epoch 对上。任何身份错误都在取得新作业槽前返回。参数长度也必须精确等于装载时声明的长度。

> **示意片段**：示意仍有排队或执行中引用时返回 BUSY，保持 Module 有效。

```c
        return TU_UAPI_BUSY;
    }
    for (u32 i = 0; i < TU_MODULE_JOB_CAPACITY; ++i)
        if (!tu_module_jobs[i].active &&
            tu_module_jobs[i].generation != ~0U) {
            job = &tu_module_jobs[i];
            break;
        }
    if (!job) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    status = tu_gpu_vm_hold_begin(context);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
    generation = job->generation + 1U;
    *job = (TuModuleJob){0};
    job->generation = generation;
    job->owner = owner;
    job->module = module;
    job->context = context;
    job->context_handle = context_handle;
    job->param_bytes = param_bytes;
    job->grid = grid;
    job->block = block;
    job->shared = shared_bytes;
    job->state = TU_MODULE_JOB_PREPARED;
    job->active = true;
    if (param_bytes)
        memcpy(job->params, params, param_bytes);
    ++module->uses;
    *device = tu_context_device(context);
    *job_handle = ((u64)generation << 32) |
                  (u32)(job - tu_module_jobs + 1U);
    return TU_UAPI_OK;
}

```

验证完成后取得作业槽，复制参数到 Job 私有缓冲并增加模块 uses。复制发生在接受阶段，后续 BUSY 重试不再读用户原缓冲。句柄和设备号只有准备成功时才发布。

```c
int tu_module_job_start(u64 job_handle)
{
    TuModuleJob *job = tu_module_job_get(job_handle);
    TuModule *module;
    TuContext *current;
    int status;

    if (!job || job->state != TU_MODULE_JOB_PREPARED)
        return TU_UAPI_STALE;
    module = job->module;
    if (module->job_active || module->workspace->busy)
        return TU_UAPI_BUSY;
    if (module->poisoned) {
        tu_module_job_fail_prepared(job, TU_UAPI_EXECUTION);
        return TU_UAPI_OK;
    }
    status = tu_context_acquire(job->owner, job->context_handle, &current);
    if (status != TU_UAPI_OK) {
        tu_module_job_fail_prepared(job, status);
        return TU_UAPI_OK;
    }
    if (current != job->context ||
        tu_context_resource_epoch(current) != module->resource_epoch)
        status = TU_UAPI_STALE;
    tu_context_put(current);
    if (status != TU_UAPI_OK) {
        tu_module_job_fail_prepared(job, status);
        return TU_UAPI_OK;
    }
    module->job_active = true;
    module->workspace->busy = true;
    if (!job->param_bytes) {
        (void)tu_module_job_dispatch(job);
        return TU_UAPI_OK;
    }
    status = tu_bo_module_stage_start(job->owner, job->context_handle,
                                       module->workspace->bo, job->params,
                                       job->param_bytes, &job->stage);
    if (status != TU_UAPI_OK) {
        (void)tu_module_job_finish(job, status);
        return TU_UAPI_OK;
    }
    job->state = TU_MODULE_JOB_STAGING;
    return TU_UAPI_OK;
}

```

start 重新确认模块与工作区未被别的作业占用，再取得需要的执行状态。参数阶段通过私有 BO 发起；若硬件未接纳则保留待重试，若确定失败则落终态。只有实际受理之后才转为 STAGING。

```c
int tu_module_job_poll(u64 job_handle)
{
    TuModuleJob *job = tu_module_job_get(job_handle);
    int status;

    if (!job)
        return TU_UAPI_STALE;
    if (job->state == TU_MODULE_JOB_TERMINAL)
        return job->result;
    if (job->state == TU_MODULE_JOB_UNSAFE)
        return TU_UAPI_NOT_READY; /* Retain every unknown-quiet reference. */
    if (job->state == TU_MODULE_JOB_PREPARED)
        return TU_UAPI_NOT_READY;
#if TU_HAS_UNIT_36
    if (job->state == TU_MODULE_JOB_DISPATCH_READY)
        return tu_module_job_dispatch(job);
#endif
    if (job->state == TU_MODULE_JOB_STAGING) {
        status = tu_bo_module_stage_poll(&job->stage);
        if (status == TU_UAPI_NOT_READY)
            return status;
        if (status != TU_UAPI_OK)
            return tu_module_job_finish(job, status);
        return tu_module_job_dispatch(job);
    }
    status = tu_fence_observe_ring(job->owner, job->ticket);
    if (status == TU_UAPI_NOT_READY)
        return status;
    return tu_module_job_finish(job, status);
}

```

poll 分别处理 PREPARED、STAGING、DISPATCH_READY、RUNNING 与不安全终态。参数完成之后才会发布计算，不能跨过前一阶段。未知静止返回 NOT_READY 并继续持有对象。

```c
int tu_module_job_reap(u64 job_handle, int *result)
{
    TuModuleJob *job = tu_module_job_get(job_handle);

    if (!job || !result)
        return TU_UAPI_INVALID;
    if (job->state != TU_MODULE_JOB_TERMINAL)
        return TU_UAPI_BUSY;
    *result = job->result;
    job->active = false;
    return TU_UAPI_OK;
}

```

收获结果要求 Job 已是终态，不能用读取结果动作强制设备静止。结果交给调用者后才将 Job 槽置为空闲。Context 与模块引用的释放已由终态路径成对处理。

```c
int tu_module_job_cancel(u64 job_handle)
{
    TuModuleJob *job = tu_module_job_get(job_handle);

    if (!job)
        return TU_UAPI_STALE;
    if (job->state != TU_MODULE_JOB_PREPARED)
        return TU_UAPI_BUSY;
    tu_module_job_fail_prepared(job, TU_UAPI_OK);
    job->active = false;
    return TU_UAPI_OK;
}
#endif

```

取消只允许 PREPARED 状态，已启动作业返回 BUSY。取消路径复用 prepared-failure 的 put 配对。它不对正在运行的 GPU 命令发伪取消。

## 作用域与 Task 清理

### 作用域预检

```c
int tu_module_scope_preflight(TuContext *context)
{
    if (!context)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_MODULE_CAPACITY; ++i) {
        const TuModule *module = &tu_modules[i];

        if (!module->active || module->context != context)
            continue;
        if (module->job_active || module->uses)
            return TU_UAPI_BUSY;
        if (module->poisoned)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_OK;
}

```

作用域预检逐个查 Context 下的活跃模块。job_active、uses 或中毒状态都阻止静默 Reset。没有通过预检时不能进入破坏性资源清理。

```c
int tu_module_scope_drop(TuContext *context)
{
    int status = tu_module_scope_preflight(context);

    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_MODULE_CAPACITY; ++i) {
        TuModule *module = &tu_modules[i];

        if (!module->active || module->context != context)
            continue;
        tu_context_put(module->context);
        module->context = NULL;
        module->active = false;
    }
    for (u32 i = 0; i < TU_CONTEXT_CAPACITY; ++i)
        if (tu_workspaces[i].active &&
            tu_workspaces[i].context == context)
            tu_workspaces[i] = (TuModuleWorkspace){0};
    return TU_UAPI_OK;
}

```

通过预检后，scope drop 才归还对应 Context 引用并清空工作区。这里按 Context 精确筛选，而不是扫掉同卡其他 Task 的模块。释放顺序要与 Primary Reset 的其他作用域对象协同。

```c
int tu_module_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_MODULE_CAPACITY; ++i) {
        TuModule *module = &tu_modules[i];
#if !TU_HAS_UNIT_30
        int status;
#endif

        if (!module->active || module->owner_slot != owner->slot ||
            module->owner_generation != owner->generation)
            continue;
#if !TU_HAS_UNIT_30
        if (module->job_ticket) {
            status = tu_fence_drain_ring(owner, module->job_ticket);
            if (status == TU_UAPI_TIMEOUT)
                return TU_UAPI_EXECUTION;
            status = tu_module_finish_job(module, status);
            if (status == TU_UAPI_EXECUTION)
                return status;
        }
#endif
        if (module->job_active || module->poisoned)
            return TU_UAPI_EXECUTION;
    }
    for (u32 i = 0; i < TU_MODULE_CAPACITY; ++i) {
        TuModule *module = &tu_modules[i];

        if (module->active && module->owner_slot == owner->slot &&
            module->owner_generation == owner->generation) {
            tu_context_put(module->context);
            module->context = NULL;
            module->active = false;
        }
    }
    for (u32 i = 0; i < TU_CONTEXT_CAPACITY; ++i)
        if (tu_workspaces[i].active &&
            tu_workspaces[i].owner_slot == owner->slot &&
            tu_workspaces[i].owner_generation == owner->generation)
            tu_workspaces[i] = (TuModuleWorkspace){0};
    return TU_UAPI_OK;
}
```

Task 退出按 owner slot/generation 筛选，旧同步路径还要先排干 Fence。所有模块资源安静以后才清空槽与工作区。跨 Task 的模块对象不受这次 owner 清理影响。

## 独立运行与边界

```sh
make -C examples/tutorial run UNIT=29 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=29 PROFILE=development DEVICES=6
```

两条命令固定本章 UNIT 和设备数量，验收读取当次运行的真实标记与数值。参数副本在 Fence 退休前由作业持有，失败时仍按引用和设备 quiet 回收。仅看到请求返回不能证明计算已完成。

Task 退出按 owner slot/generation 清理，仍在途的 Fence 必须先到终态。[U30](31-streams.md) 将作业按接受顺序放入 Stream FIFO，按真实前缀退休。

## 本章可重放的完整文件增量

本章加入同步 Module 加载、执行与清理。既有 U18 FREE-only Stream 若占用设备，Module load/unload 必须返回 BUSY；后续可执行 Stream Job 仍留到 U30。

- {download}`kernel/bo.c <../../examples/tutorial/chapter_sources/u29/kernel/bo.c>`（替换）。
<!-- tu-source-file unit=29 path=kernel/bo.c source=examples/tutorial/chapter_sources/u29/kernel/bo.c mode=replace -->

- {download}`kernel/bo.h <../../examples/tutorial/chapter_sources/u29/kernel/bo.h>`（替换）。
<!-- tu-source-file unit=29 path=kernel/bo.h source=examples/tutorial/chapter_sources/u29/kernel/bo.h mode=replace -->

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u29/kernel/gpu_vm.c>`（替换）。
<!-- tu-source-file unit=29 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u29/kernel/gpu_vm.c mode=replace -->

- {download}`kernel/gpu_vm.h <../../examples/tutorial/chapter_sources/u29/kernel/gpu_vm.h>`（替换）。
<!-- tu-source-file unit=29 path=kernel/gpu_vm.h source=examples/tutorial/chapter_sources/u29/kernel/gpu_vm.h mode=replace -->

- {download}`kernel/gpuva.c <../../examples/tutorial/chapter_sources/u29/kernel/gpuva.c>`（替换）。
<!-- tu-source-file unit=29 path=kernel/gpuva.c source=examples/tutorial/chapter_sources/u29/kernel/gpuva.c mode=replace -->

- {download}`kernel/gpuva.h <../../examples/tutorial/chapter_sources/u29/kernel/gpuva.h>`（替换）。
<!-- tu-source-file unit=29 path=kernel/gpuva.h source=examples/tutorial/chapter_sources/u29/kernel/gpuva.h mode=replace -->

- {download}`kernel/module.c <../../examples/tutorial/chapter_sources/u29/kernel/module.c>`（新建）。
<!-- tu-source-file unit=29 path=kernel/module.c source=examples/tutorial/chapter_sources/u29/kernel/module.c mode=create -->

- {download}`kernel/module.h <../../examples/tutorial/chapter_sources/u29/kernel/module.h>`（新建）。
<!-- tu-source-file unit=29 path=kernel/module.h source=examples/tutorial/chapter_sources/u29/kernel/module.h mode=create -->

- {download}`kernel/primary.c <../../examples/tutorial/chapter_sources/u29/kernel/primary.c>`（替换）。
<!-- tu-source-file unit=29 path=kernel/primary.c source=examples/tutorial/chapter_sources/u29/kernel/primary.c mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u29/kernel/task.c>`（替换）。
<!-- tu-source-file unit=29 path=kernel/task.c source=examples/tutorial/chapter_sources/u29/kernel/task.c mode=replace -->

- {download}`kernel/uapi.c <../../examples/tutorial/chapter_sources/u29/kernel/uapi.c>`（替换）。
<!-- tu-source-file unit=29 path=kernel/uapi.c source=examples/tutorial/chapter_sources/u29/kernel/uapi.c mode=replace -->
