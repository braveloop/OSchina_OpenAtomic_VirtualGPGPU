#include "module.h"
#include "bo.h"
#include "fence.h"
#include "gpu_vm.h"
#include "gpuva.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_56
#include "tu_device_abi.h"
#endif
#if TU_HAS_UNIT_18
#include "stream.h"
#endif

#define TU_MODULE_PAGE 65536ULL
#define TU_FUNCTION_TAG 0x80000000U

typedef struct TuModuleWorkspace {
    TuContext *context; /* Each live Module owns its own Context reference. */
    u64 context_handle;
    u64 bo;
    u64 va;
    u32 owner_slot;
    u32 owner_generation;
    u32 modules;
    bool active;
    bool mapped;
    bool bo_private;
    bool va_private;
    bool busy;
} TuModuleWorkspace;

typedef struct TuModule {
    TuTask *owner;
    TuContext *context;
    TuModuleWorkspace *workspace;
    u64 context_handle;
    u64 bo;
    u64 va;
#if !TU_HAS_UNIT_30
    u64 job_ticket;
#endif
    u64 resource_epoch;
    u32 generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 image_bytes;
    u32 param_bytes;
    u32 entry_offset;
#if TU_HAS_UNIT_56
    u32 fast_op;
#endif
    u32 uses;
    bool active;
    bool mapped;
    bool bo_private;
    bool va_private;
    bool job_active;
    bool poisoned;
} TuModule;

#if TU_HAS_UNIT_30
#define TU_MODULE_JOB_CAPACITY 16U
typedef enum TuModuleJobState {
    TU_MODULE_JOB_PREPARED,
    TU_MODULE_JOB_STAGING,
#if TU_HAS_UNIT_36
    TU_MODULE_JOB_DISPATCH_READY,
#endif
    TU_MODULE_JOB_RUNNING,
    TU_MODULE_JOB_TERMINAL,
    TU_MODULE_JOB_UNSAFE
} TuModuleJobState;

typedef struct TuModuleJob {
    TuTask *owner;
    TuModule *module;
    TuContext *context;
    TuBoModuleStage stage;
    u64 context_handle;
    u64 ticket;
    u32 generation;
    u32 param_bytes;
    u32 grid;
    u32 block;
    u32 shared;
    int result;
    TuModuleJobState state;
    bool active;
    u8 params[TU_MODULE_PARAMS_MAX];
} TuModuleJob;

static TuModuleJob tu_module_jobs[TU_MODULE_JOB_CAPACITY];

static TuModuleJob *tu_module_job_get(u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuModuleJob *job;

    if (!slot || slot > TU_MODULE_JOB_CAPACITY || !generation)
        return NULL;
    job = &tu_module_jobs[slot - 1U];
    return job->active && job->generation == generation ? job : NULL;
}
#endif

static TuModule tu_modules[TU_MODULE_CAPACITY];
static TuModuleWorkspace tu_workspaces[TU_CONTEXT_CAPACITY];

static TuModule *tu_module_owned(TuTask *owner, u64 handle, bool function)
{
    u32 lower = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    u32 slot = function ? (lower & ~TU_FUNCTION_TAG) : lower;
    TuModule *module;

    if (!owner || !generation || !slot || slot > TU_MODULE_CAPACITY ||
        (function ? !(lower & TU_FUNCTION_TAG) :
                    !!(lower & TU_FUNCTION_TAG)))
        return NULL;
    module = &tu_modules[slot - 1U];
    if (!module->active || module->generation != generation ||
        module->owner_slot != owner->slot ||
        module->owner_generation != owner->generation)
        return NULL;
    return module;
}

static u64 tu_module_handle(const TuModule *module, bool function)
{
    u32 slot = (u32)(module - tu_modules + 1U);

    return ((u64)module->generation << 32) |
           (function ? TU_FUNCTION_TAG | slot : slot);
}

#if TU_HAS_UNIT_38
int tu_module_graph_describe(TuTask *owner, u64 context_handle,
                             u64 function_handle, u32 param_bytes,
                             u32 grid, u32 block, u32 shared_bytes,
                             u64 *code_va)
{
    TuModule *module = tu_module_owned(owner, function_handle, true);
    TuContext *context;
    int status;

    if (!code_va || !grid || grid > 16U || block < 32U ||
        block > 128U || (block & 31U) || shared_bytes > 4096U)
        return TU_UAPI_INVALID;
    if (!module || module->context_handle != context_handle)
        return TU_UAPI_STALE;
    if (param_bytes != module->param_bytes)
        return TU_UAPI_INVALID;
    if (module->poisoned)
        return TU_UAPI_EXECUTION;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    status = context == module->context &&
             tu_context_resource_epoch(context) == module->resource_epoch ?
             TU_UAPI_OK : TU_UAPI_STALE;
    tu_context_put(context);
    if (status == TU_UAPI_OK)
        *code_va = module->va + module->entry_offset;
    return status;
}
#if TU_HAS_UNIT_39
int tu_module_graph_acquire(TuTask *owner, u64 context_handle,
                            u64 function_handle, u32 param_bytes,
                            u32 grid, u32 block, u32 shared_bytes,
                            TuModule **token, u64 *code_va)
{
    TuModule *module;
    int status;

    if (!token)
        return TU_UAPI_INVALID;
    *token = NULL;
    status = tu_module_graph_describe(owner, context_handle,
                                      function_handle, param_bytes,
                                      grid, block, shared_bytes, code_va);
    if (status != TU_UAPI_OK)
        return status;
    module = tu_module_owned(owner, function_handle, true);
    if (!module || module->uses == ~0U)
        return TU_UAPI_BUSY;
    ++module->uses;
    *token = module;
    return TU_UAPI_OK;
}

void tu_module_graph_release(TuModule *module)
{
    if (!module || !module->active || !module->uses)
        panic("tutorial Graph Module reference underflow");
    --module->uses;
}
#endif
#endif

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

int tu_module_load(TuTask *owner, u64 context_handle,
                   const void *image, u32 image_bytes, u32 param_bytes,
                   u32 entry_offset, u64 *module_handle)
{
    TuContext *context;
    TuModule *module = NULL;
    TuModuleWorkspace *workspace;
    int status;
#if TU_HAS_UNIT_56
    u32 fast_op = 0;
#endif

    if (!owner || !module_handle || !image || !image_bytes ||
        image_bytes > TU_MODULE_IMAGE_MAX || (image_bytes & 3U) ||
        param_bytes > TU_MODULE_PARAMS_MAX || (entry_offset & 3U) ||
        entry_offset >= image_bytes)
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_56
    if (image_bytes >= sizeof(u32)) {
        u32 tag[4] = {0};
        u32 head;
        memcpy(&head, image, sizeof(head));
        if (head == TU_FAST_MAGIC) {
            if (image_bytes >= sizeof(tag))
                memcpy(tag, image, sizeof(tag));
            if (image_bytes != 4U * sizeof(u32) ||
                tag[1] != TU_FAST_VERSION || tag[3] || entry_offset ||
                (tag[2] != TU_FAST_GEMV &&
                 tag[2] != TU_FAST_RESIDUAL) ||
                param_bytes != (tag[2] == TU_FAST_GEMV ? 28U : 16U))
                return TU_UAPI_INVALID;
            fast_op = tag[2];
        }
    }
#endif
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
#if TU_HAS_UNIT_18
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
    module->context = context;
    module->context_handle = context_handle;
    module->image_bytes = image_bytes;
    module->param_bytes = param_bytes;
    module->entry_offset = entry_offset;
#if TU_HAS_UNIT_56
    module->fast_op = fast_op;
#endif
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

#if !TU_HAS_UNIT_30
static int tu_module_finish_job(TuModule *module, int status)
{
    int close;

    if (module->job_ticket) {
        close = tu_fence_destroy(module->owner, module->job_ticket);
        if (close != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        module->job_ticket = 0;
    }
    if (!module->job_active || !module->uses ||
        !module->workspace || !module->workspace->busy)
        return TU_UAPI_EXECUTION;
    tu_gpu_vm_hold_end(module->context);
    --module->uses;
    module->job_active = false;
    module->workspace->busy = false;
    if (status == TU_UAPI_EXECUTION || status == TU_UAPI_STALE)
        module->poisoned = true; /* Quiet failure remains fail-stop. */
    return status;
}
#endif

int tu_module_launch_sync(TuTask *owner, u64 context_handle,
                           u64 function_handle, const void *params,
                           u32 param_bytes, u32 grid, u32 block,
                           u32 shared_bytes)
{
#if TU_HAS_UNIT_30
    return tu_stream_launch_sync(owner, context_handle, function_handle,
                                 params, param_bytes, grid, block,
                                 shared_bytes);
#else
    TuModule *module;
    TuContext *context;
    bool upload_quiet = true;
    int status;

    if (!owner || (!params && param_bytes) || !grid || grid > 16U ||
        block < 32U || block > 128U || (block & 31U) ||
        shared_bytes > 4096U)
        return TU_UAPI_INVALID;
    module = tu_module_owned(owner, function_handle, true);
    if (!module)
        return TU_UAPI_STALE;
    if (module->context_handle != context_handle)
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
    if (module->job_active || !module->workspace ||
        module->workspace->busy) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    status = tu_gpu_vm_hold_begin(context);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
    module->job_active = true;
    ++module->uses;
    module->workspace->busy = true;
    status = param_bytes ?
        tu_bo_module_upload(owner, context_handle, module->workspace->bo,
                             params, param_bytes, &upload_quiet) :
        TU_UAPI_OK;
    if (status != TU_UAPI_OK) {
        if (!upload_quiet) {
            module->poisoned = true;
            tu_context_put(context);
            return status; /* Unquiet DMA retains the Module job hold. */
        }
        status = tu_module_finish_job(module, status);
        tu_context_put(context);
        return status;
    }
    status = tu_gpu_vm_submit_fenced(owner, context_handle,
                                      module->va + module->entry_offset,
                                      module->workspace->va, grid, block,
                                      shared_bytes, &module->job_ticket);
    if (status != TU_UAPI_OK) {
        status = tu_module_finish_job(module, status);
        tu_context_put(context);
        return status;
    }
    status = tu_fence_drain_ring(owner, module->job_ticket);
    if (status == TU_UAPI_TIMEOUT) {
        tu_context_put(context);
        return status; /* Ticket and both holds remain live until quiet. */
    }
    status = tu_module_finish_job(module, status);
    tu_context_put(context);
    return status;
#endif
}

#if TU_HAS_UNIT_30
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

#if TU_HAS_UNIT_56
static int tu_fast_check_span(TuTask *owner, TuContext *context,
                              u32 address, u32 bytes, u32 access)
{
    TuVmCopyEndpoint endpoint;
    int status;

    if (address < (1U << TU_VM_PAGE_SHIFT) || (address & 3U) || !bytes ||
        bytes > (1U << TU_VM_PAGE_SHIFT) -
                (address & ((1U << TU_VM_PAGE_SHIFT) - 1U)))
        return TU_UAPI_INVALID;
    status = tu_gpu_vm_copy_endpoint_acquire(owner, context, address,
                                              bytes, access, &endpoint);
    if (status == TU_UAPI_OK)
        tu_gpu_vm_copy_endpoint_release(&endpoint);
    return status;
}

static int tu_fast_check_params(TuTask *owner, TuContext *context,
                                 u32 op, const void *params, u32 bytes)
{
    u32 p[7] = {0};
    u32 k, n;
    int status;

    if (!params || bytes != (op == TU_FAST_GEMV ? 28U : 16U))
        return TU_UAPI_INVALID;
    memcpy(p, params, bytes);
    if (op == TU_FAST_GEMV) {
        k = p[4];
        n = p[5];
        if (!k || !n || k > 32U || n > 32U || k * n > 256U ||
            p[6] > 1U)
            return TU_UAPI_INVALID;
        status = tu_fast_check_span(owner, context, p[0], k * n * 4U,
                                     TU_VM_ACCESS_R);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_fast_check_span(owner, context, p[1], k * 4U,
                                     TU_VM_ACCESS_R);
        if (status != TU_UAPI_OK)
            return status;
        if (p[6]) {
            status = tu_fast_check_span(owner, context, p[2], n * 4U,
                                         TU_VM_ACCESS_R);
            if (status != TU_UAPI_OK)
                return status;
        }
        return tu_fast_check_span(owner, context, p[3], n * 4U,
                                   TU_VM_ACCESS_W);
    }
    n = p[3];
    if (!n || n > 32U)
        return TU_UAPI_INVALID;
    status = tu_fast_check_span(owner, context, p[0], n * 4U,
                                 TU_VM_ACCESS_R);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_fast_check_span(owner, context, p[1], n * 4U,
                                 TU_VM_ACCESS_R);
    if (status != TU_UAPI_OK)
        return status;
    return tu_fast_check_span(owner, context, p[2], n * 4U,
                               TU_VM_ACCESS_W);
}
#endif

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
        return TU_UAPI_BUSY;
    }
#if TU_HAS_UNIT_56
    if (module->fast_op) {
        status = tu_fast_check_params(owner, context, module->fast_op,
                                       params, param_bytes);
        if (status != TU_UAPI_OK) {
            tu_context_put(context);
            return status;
        }
    }
#endif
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
