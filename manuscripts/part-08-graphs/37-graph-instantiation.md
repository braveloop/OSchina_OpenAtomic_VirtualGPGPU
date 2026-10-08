# U37：Graph 实例化与资源闭包

[U36](36-graph-capture.md) 已固定 Task 私有的捕获模板、节点参数与依赖，U37 将其编译为独立 GraphExec。实例化先做稳定拓扑排序，再取得 Module、Pin、BO、Context 及 VM 映射引用，最后生成私有参数和命令页；全部成功才发布非零 handle。模板销毁不影响已发布 Exec，任何中途失败则逆序撤销取得的资源，不留下可 Launch 的半成品。

## 稳定 Kahn 顺序与信任边界

依赖位图有四个 64 位字，覆盖最多 256 个捕获节点。排序检查自环、越界和环；同一轮中总选择最小捕获索引，因而重复实例化结果确定。排序在实例化时生成稳定的执行次序，回放直接按该次序提交。跨流捕获的依赖进入排序，设备按编译结果顺序执行节点。

Kernel 使用 Module 已有的 Context、epoch、参数大小、grid/block/shared 与 poisoned 验证；Copy 使用固定页权限、BO 角色、范围和页分段机制。Graph 不复制另一套校验器。取得的是对象本体 token，不是仅保存可过期的公开 handle 数值。Module、pin、BO 和 GPUVA 在 Exec 销毁前保持有效。

## Graph handle、模板和 Exec 的公共边界

```c
#ifndef RVOS_TUTORIAL_GRAPH_H
#define RVOS_TUTORIAL_GRAPH_H

#include "context.h"

#define TU_GRAPH_NODE_LIMIT 256U
#define TU_GRAPH_DEP_WORDS 4U
#define TU_GRAPH_PARAM_LIMIT 65536U

int tu_graph_begin(TuTask *owner, u64 context, u64 stream);
int tu_graph_end(TuTask *owner, u64 stream, u64 *handle);
int tu_graph_destroy(TuTask *owner, u64 handle);
int tu_graph_instantiate(TuTask *owner, u64 graph, u64 *exec);
int tu_graph_launch(TuTask *owner, u64 exec, u64 stream);
int tu_graph_exec_update(TuTask *owner, u64 exec, u64 graph);
int tu_graph_exec_destroy(TuTask *owner, u64 exec);
#if TU_UNIT >= 38
int tu_graph_job_prepare(TuTask *owner, u64 exec, u64 *job, u32 *device);
int tu_graph_job_start(u64 job);
int tu_graph_job_poll(u64 job);
int tu_graph_job_reap(u64 job, int *result);
int tu_graph_job_cancel(u64 job);
bool tu_graph_job_context_matches(u64 job, TuContext *context);
#endif

bool tu_graph_capturing(TuTask *owner);
int tu_graph_invalidate(TuTask *owner, int result);
int tu_graph_capture_kernel(TuTask *owner, u64 context, u64 stream,
                            u64 function, const void *params,
                            u32 param_bytes, u32 grid, u32 block,
                            u32 shared_bytes);
int tu_graph_capture_copy(TuTask *owner, const TuCopyAsync *copy);
int tu_graph_capture_event_record(TuTask *owner, u64 event, u64 stream);
int tu_graph_capture_event_wait(TuTask *owner, u64 event, u64 stream);
int tu_graph_drop_owner(TuTask *owner);
int tu_graph_scope_preflight(TuContext *context);
int tu_graph_scope_drop(TuContext *context);
#if TU_UNIT >= 37
/* Fixed KMD test only: inject a malformed edge before trust-boundary checks. */
int tu_graph_test_set_edge(TuTask *owner, u64 graph, u32 node, u32 dep);
#endif

#endif
```

## 拓扑排序、引用、版本编译与失败回滚

下列代码展示稳定排序、每节点引用、64 KiB 私有参数 bank、最多 256 条编译命令，以及每页最多 64 条、最多八段的 resident IB 准备。U37 编译这些内容但不提交，U38/U39 分别验证作业与设备执行。大聚合体采用原位清零，避免在小内核栈上构造数百 KiB 的临时值。

```c
#if TU_UNIT >= 37
static TuGraphExec *tu_graph_exec_owned(TuTask *owner, u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuGraphExec *exec;

    if (!owner || !generation || !slot || slot > TU_GRAPH_EXEC_CAPACITY)
        return NULL;
    exec = &tu_graph_execs[slot - 1U];
    return exec->active && exec->public_handle &&
           exec->generation == generation &&
           exec->owner_slot == owner->slot &&
           exec->owner_generation == owner->generation ? exec : NULL;
}

static u64 tu_graph_exec_handle(TuGraphExec *exec)
{
    return ((u64)exec->generation << 32) |
           (u32)(exec - tu_graph_execs + 1U);
}

static int tu_graph_sort(const TuGraph *graph, u16 *order)
{
    u32 count = graph->node_count;

    if (!count || count > TU_GRAPH_NODE_LIMIT)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < count; ++i) {
        u32 indegree = 0;

        tu_graph_sort_done[i] = false;
        for (u32 word = 0; word < TU_GRAPH_DEP_WORDS; ++word) {
            u64 mask = graph->nodes[i].deps[word];

            for (u32 bit = 0; bit < 64U; ++bit) {
                u32 dep = word * 64U + bit;

                if (!(mask & (1ULL << bit)))
                    continue;
                if (dep >= count || dep == i)
                    return TU_UAPI_INVALID;
                ++indegree;
            }
        }
        tu_graph_sort_indegree[i] = indegree;
    }
    for (u32 position = 0; position < count; ++position) {
        u32 selected = count;

```

`tu_graph_sort_indegree` 计算未满足依赖，`tu_graph_sort_done` 只在所有节点被稳定 Kahn 顺序取出时为真。自环、越界或环使实例化返回错误，不取得半张 Exec 的资源。成功顺序固定后，设备执行不再重新解释捕获先后。

```c
        for (u32 i = 0; i < count; ++i)
            if (!tu_graph_sort_done[i] && !tu_graph_sort_indegree[i]) {
                selected = i;
                break; /* Stable Kahn: smallest ready capture index. */
            }
        if (selected == count)
            return TU_UAPI_INVALID;
        order[position] = (u16)selected;
        tu_graph_sort_done[selected] = true;
        for (u32 i = 0; i < count; ++i)
            if (!tu_graph_sort_done[i] &&
                (graph->nodes[i].deps[selected >> 6] &
                 (1ULL << (selected & 63U))))
                --tu_graph_sort_indegree[i];
    }
    return TU_UAPI_OK;
}

int tu_graph_test_set_edge(TuTask *owner, u64 handle, u32 node, u32 dep)
{
    TuGraph *graph = tu_graph_owned(owner, handle);

    if (!graph || node >= graph->node_count || dep >= TU_GRAPH_NODE_LIMIT)
        return TU_UAPI_INVALID;
    graph->nodes[node].deps[dep >> 6] |= 1ULL << (dep & 63U);
    return TU_UAPI_OK;
}

static int tu_graph_version_release(TuGraphExec *exec,
                                     TuGraphVersion *version)
{
    int status = TU_UAPI_OK;

```

`TU_UAPI_OK` 只表示当前资源验证通过，后续 `TU_UAPI_BUSY` 仍可能来自在途 BO、Pin 或 VM 引用。参数在实例化时深拷贝到私有版本，Exec 不能延后读取用户指针。失败按已取得的 Module、BO、Pin 顺序逆向释放。

```c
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

`tu_graph_exec_release` 负责已经取得的 Exec 对象引用，BUSY 表示仍有 Job 或资源持有者。BO、Module 和 Pin 在 Exec 生命周期中保持有效，关闭公开 handle 只阻止新 Launch。最后一个在途引用退出后才释放私有命令页。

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

`tu_gpu_vm_graph_acquire` 按 Context 与 resource epoch 取得 Graph 将访问的 GPUVA 映射引用。任一节点在此阶段失败，已取得引用和私有参数必须逆序撤销。只有所有节点、依赖和预算都通过才发布 Exec handle。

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

static int tu_graph_version_param_create(TuGraphExec *exec,
                                           TuGraphVersion *version)
{
    int status = tu_bo_module_create(exec->owner, exec->context_handle,
                                      65536ULL, &version->param_bo);

```

前一块处理到 `tu_bo_module_create`，后一块由 `TU_UAPI_OK` 推进下一步。实例化先验证依赖有向无环，再固定执行顺序。返回码仍由原调用链向上层传播。

```c
    if (status == TU_UAPI_OK)
        status = tu_gpuva_reserve(exec->owner, exec->context_handle, 0,
                                  65536ULL, &version->param_va);
    if (status == TU_UAPI_OK) {
        status = tu_gpu_vm_module_map(exec->owner, exec->context_handle,
                                      version->param_va, version->param_bo,
                                      65536ULL, TU_VM_ACCESS_R);
        version->mapped = status == TU_UAPI_OK;
    }
    if (status == TU_UAPI_OK) {
        status = tu_bo_graph_mark(exec->owner, exec->context_handle,
                                  version->param_bo);
        version->bo_private = status == TU_UAPI_OK;
    }
    if (status == TU_UAPI_OK) {
        status = tu_gpuva_module_mark(exec->owner, exec->context_handle,
                                      version->param_va, 65536ULL);
        version->va_private = status == TU_UAPI_OK;
    }
    return status;
}

static int tu_graph_emit(TuGraphVersion *version,
                          const GPGPUCommand *command)
{
    if (version->command_count == TU_GRAPH_NODE_LIMIT)
        return TU_UAPI_NO_MEMORY;
    version->commands[version->command_count++] = *command;
    return TU_UAPI_OK;
}

static int tu_graph_version_compile(TuGraphExec *exec,
                                     TuGraphVersion *version,
                                     const TuGraph *source)
{
    u32 param_offset = 0;
    int status;

    version->param_bytes = 0;
    version->command_count = 0;
    version->segment_count = 0;
    version->ready = false;
    if (!version->param_bo) {
        status = tu_graph_version_param_create(exec, version);
        if (status != TU_UAPI_OK)
            return status;
    }
    for (u32 position = 0; position < exec->node_count; ++position) {
        u32 index = exec->topo[position];
        const TuGraphNode *node = &source->nodes[index];
        const TuGraphResource *resource = &exec->resources[index];
        GPGPUCommand command = {.version = GPGPU_CMD_VERSION};

```

`TU_GRAPH_KERNEL` 节点把 Module function、grid/block/shared 和参数快照固定到编译命令。`tu_context_slot` 前置 owner/代际定位仍约束所有节点，不能用后续节点的成功掩盖先前错误。版本成功发布后才允许排队使用。

```c
        if (node->kind == TU_GRAPH_KERNEL) {
            param_offset = (param_offset + 3U) & ~3U;
            if (node->param_bytes > TU_GRAPH_PARAM_LIMIT - param_offset)
                return TU_UAPI_NO_MEMORY;
            memcpy(version->params + param_offset, node->params,
                    node->param_bytes);
            command.opcode = GPGPU_CMD_DISPATCH;
            command.kernel_addr = exec->topology[index].code_va;
            command.kernel_args = version->param_va +
                                  (param_offset == TU_GRAPH_PARAM_LIMIT ?
                                   0U : param_offset);
            command.grid_dim[0] = node->grid;
            command.grid_dim[1] = command.grid_dim[2] = 1U;
            command.block_dim[0] = node->block;
            command.block_dim[1] = command.block_dim[2] = 1U;
            command.shared_mem_size = node->shared_bytes;
            command.flags = GPGPU_CMD_FLAG_VM |
                            tu_context_slot(exec->context);
            status = tu_graph_emit(version, &command);
            if (status != TU_UAPI_OK)
                return status;
            param_offset += node->param_bytes;
        } else {
            u64 done = 0;

            while (done < node->copy.bytes) {
                u64 guest_phys;
                u32 chunk;

                status = tu_pin_segment(resource->pin,
                         node->copy.host_offset + done,
                         node->copy.bytes - done, &guest_phys, &chunk);
                if (status != TU_UAPI_OK)
                    return status;
                command.opcode = GPGPU_CMD_DMA;
                command.kernel_addr = guest_phys;
                command.kernel_args = tu_bo_graph_copy_physical(
                                           &resource->copy, done);
                command.grid_dim[0] = chunk;
                command.flags = node->copy.direction == TU_BO_COPY_D2H ?
                                GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0;
                status = tu_graph_emit(version, &command);
                if (status != TU_UAPI_OK)
                    return status;
                done += chunk;
            }
        }
    }
    version->param_bytes = param_offset;
    status = tu_bo_graph_write(exec->owner, exec->context_handle,
                               version->param_bo, 0, version->params,
                               param_offset);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 first = 0; first < version->command_count;) {
        TuGraphSegment *segment;
        u32 engine = version->commands[first].opcode == GPGPU_CMD_DISPATCH ?
                     TU_ENGINE_COMPUTE : TU_ENGINE_COPY;
        u32 count = 0;

```

在 `TU_ENGINE_COPY` 所在分支结束后，源码转入 `TU_GRAPH_SEGMENT_LIMIT` 所在路径。BO、Module 与 Pin 在 GraphExec 寿命内保持有效。只有满足后续条件才能发布完成状态。

```c
        if (version->segment_count == TU_GRAPH_SEGMENT_LIMIT)
            return TU_UAPI_NO_MEMORY;
        segment = &version->segments[version->segment_count++];
        segment->first = first;
        segment->engine = engine;
        while (first + count < version->command_count && count < 64U &&
               (version->commands[first + count].opcode ==
                    GPGPU_CMD_DISPATCH ? TU_ENGINE_COMPUTE :
                                          TU_ENGINE_COPY) == engine)
            ++count;
        segment->count = count;
        if (dma_alloc_pages(0, &segment->page) != 0)
            return TU_UAPI_NO_MEMORY;
        memcpy(segment->page.cpu_addr, &version->commands[first],
                count * sizeof(GPGPUCommand));
        first += count;
    }
    version->ready = true;
    return TU_UAPI_OK;
}
#endif

int tu_graph_instantiate(TuTask *owner, u64 graph, u64 *exec)
{
#if TU_UNIT >= 37
    TuGraph *source = tu_graph_owned(owner, graph);
    TuGraphExec *candidate = NULL;
    TuContext *context;
    u32 generation;
    int status;

```

`tu_graph_owned` 判定模板 owner 与当前 Task 是否一致，`TU_UAPI_INVALID` 拒绝不合法节点或拓扑输入。资源闭包在全部节点验证完成前只留在候选 Exec 中。失败撤销已取得的 BO、Module、Pin 与 VM 引用，不发布公开 handle。

```c
    if (!exec)
        return TU_UAPI_INVALID;
    *exec = 0;
    if (!source)
        return TU_UAPI_STALE;
    status = tu_context_acquire(owner, source->context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context != source->context ||
        tu_context_resource_epoch(context) != source->resource_epoch) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    for (u32 i = 0; i < TU_GRAPH_EXEC_CAPACITY; ++i)
        if (!tu_graph_execs[i].active &&
            tu_graph_execs[i].generation != ~0U) {
            candidate = &tu_graph_execs[i];
            break;
        }
    if (!candidate) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    generation = candidate->generation + 1U;
    memset(candidate, 0, sizeof(*candidate));
    candidate->generation = generation;
    candidate->owner = owner;
    candidate->owner_slot = owner->slot;
    candidate->owner_generation = owner->generation;
    candidate->context = context;
    candidate->context_handle = source->context_handle;
    candidate->resource_epoch = source->resource_epoch;
    candidate->node_count = source->node_count;
    candidate->device = tu_context_device(context);
    candidate->active = true;
    status = tu_graph_sort(source, candidate->topo);
    if (status == TU_UAPI_OK) {
        memcpy(candidate->topology, source->nodes,
                source->node_count * sizeof(TuGraphNode));
        status = tu_graph_hold_resources(candidate);
    }
```

`tu_graph_hold_resources` 为已排序节点逐一取得静态资源引用，只有全部成功才返回 `TU_UAPI_OK`。引用属于 Exec，而非原用户指针或临时捕获调用。中途失败逆序释放，保持 Context 容量可供下一次实例化。

```c
    if (status == TU_UAPI_OK)
        status = tu_graph_version_compile(candidate,
                                          &candidate->banks[0], source);
    if (status == TU_UAPI_OK)
        status = tu_graph_version_param_create(candidate,
                                                &candidate->banks[1]);
    if (status != TU_UAPI_OK) {
        if (tu_graph_exec_release(candidate) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        return status;
    }
    candidate->public_handle = true;
    *exec = tu_graph_exec_handle(candidate);
    return TU_UAPI_OK;
#else
    (void)owner; (void)graph;
    if (exec) *exec = 0;
    return TU_UAPI_NOT_SUPPORTED;
#endif
}
```

## Module 的既有验证与引用

Module uses 是空闲 Exec 的静态引用；运行时 VM execution hold 是另一层。在 Exec 仍存在时卸载 Module 必须返回 BUSY。

```c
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
#if TU_UNIT >= 37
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
```

## Pinned 页取得与分段

复制节点持有固定页对象后才允许编译多段 DMA，失效的 owner、权限或范围会在公开 Exec 前被拒绝。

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

void tu_pin_put(TuHostPin *pin)
{
    if (!pin || !pin->active || !pin->uses)
        panic("tutorial host pin use underflow");
    --pin->uses;
}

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

## 公开 BO 的复制 lease

```c
int tu_bo_graph_copy_acquire(TuTask *owner, TuContext *context,
                              u64 handle, u64 offset, u64 bytes,
                              TuBoCopyLease *lease)
{
    TuBo *bo;

    if (!owner || !context || !lease || !bytes)
        return TU_UAPI_INVALID;
    *lease = (TuBoCopyLease){0};
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->role != TU_BO_ROLE_PUBLIC)
        return TU_UAPI_NOT_SUPPORTED;
    return tu_bo_copy_lease_get(bo, offset, bytes, lease);
}

u64 tu_bo_graph_copy_physical(const TuBoCopyLease *lease,
                              u64 relative_offset)
{
    if (!lease || !lease->active || !lease->bo ||
        relative_offset >= lease->bytes)
        return 0;
    return TU_BO_RESERVED_BYTES + lease->bo->arena_offset +
           lease->offset + relative_offset;
}
#endif

```

## 私有参数 BO 的角色与写入

私有参数 BO 不可通过公共 BO 写路径暴露；只在实例化或更新时写入，回放不走 Context 的共享 Module 参数工作区。

```c
int tu_bo_graph_mark(TuTask *owner, u64 context_handle, u64 handle)
{
    TuContext *context;
    TuBo *bo;

    if (tu_context_resolve(owner, context_handle, &context) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->role != TU_BO_ROLE_PUBLIC || bo->quarantined)
        return TU_UAPI_BUSY;
    bo->role = TU_BO_ROLE_GRAPH_PARAMS;
    return TU_UAPI_OK;
}

int tu_bo_graph_write(TuTask *owner, u64 context_handle, u64 handle,
                       u64 offset, const void *bytes, u32 size)
{
    TuContext *context;
    TuBo *bo;
    volatile u8 *destination;
    const u8 *source = bytes;
    u64 physical;

    if ((!bytes && size) || size > 65536U)
        return TU_UAPI_INVALID;
    if (tu_context_resolve(owner, context_handle, &context) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->role != TU_BO_ROLE_GRAPH_PARAMS || bo->quarantined ||
        offset > bo->bytes || size > bo->bytes - offset)
        return TU_UAPI_BUSY;
    physical = TU_BO_RESERVED_BYTES + bo->arena_offset + offset;
    if (physical > TU_MAPPED_VRAM_SIZE ||
        size > TU_MAPPED_VRAM_SIZE - physical)
        return TU_UAPI_NO_MEMORY;
    destination = (volatile u8 *)tu_devices[bo->device].bar[2].addr +
                  physical;
    for (u32 i = 0; i < size; ++i)
        destination[i] = source[i];
    mmio_release();
    return TU_UAPI_OK;
}

int tu_bo_graph_destroy(TuTask *owner, u64 context_handle, u64 handle)
{
    return tu_bo_destroy_inner(owner, context_handle, handle,
                                TU_BO_ROLE_GRAPH_PARAMS, NULL);
}
```

## KMD 固定测试

测试先证明模板销毁后 Exec 保活，再通过 KMD 内部可信钩子注入自环、逆向环和越界边，逐一检查失败返回值为零且资源无残留。可信钩子不出现在用户 UAPI。

```c
#include "graph.h"
#include "module.h"
#include "stream.h"
#include "tu_contract.h"

extern const u8 tu_gpu_module_add_start[], tu_gpu_module_add_end[];

static TuTask owner;
static TuTask foreign;

static int capture(u64 context, u64 stream, u64 function,
                    u64 *graph, u32 nodes)
{
    u32 params[3] = {0x40000U, 0x50000U, 0x60000U};

    if (tu_graph_begin(&owner, context, stream) != TU_UAPI_OK)
        return -1;
    for (u32 i = 0; i < nodes; ++i)
        if (tu_graph_capture_kernel(&owner, context, stream, function,
                                     params, sizeof(params), 1, 32, 0) !=
            TU_UAPI_OK)
            return -1;
    return tu_graph_end(&owner, stream, graph) == TU_UAPI_OK ? 0 : -1;
}

static int one_card(u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 bytes = (u32)(tu_gpu_module_add_end - tu_gpu_module_add_start);
    u64 context = 0, module = 0, function = 0, stream = 0;
    u64 graph = 0, exec = 0, invalid = 0;
    int result = -1;

```

`tu_gpu_module_add_start` 的 Module 代码尺寸受 `TU_MODULE_IMAGE_MAX` 限制，Graph 只固定受检 function 和参数版本。原用户缓冲区在实例化返回后不再作为执行输入。任何节点编译失败都撤销候选版本与静态引用。

```c
    memset(&owner, 0, sizeof(owner));
    memset(&foreign, 0, sizeof(foreign));
    owner.slot = 0;
    owner.generation = 0x3700U + card;
    foreign.slot = 1;
    foreign.generation = 0x37f0U + card;
    if (!bytes || bytes > TU_MODULE_IMAGE_MAX || (bytes & 3U) ||
        tu_context_create(&owner, card, &context) != TU_UAPI_OK ||
        tu_module_load(&owner, context, tu_gpu_module_add_start, bytes,
                       12U, 0, &module) != TU_UAPI_OK ||
        tu_module_function_get(&owner, module, main_name,
                                &function) != TU_UAPI_OK ||
        tu_stream_create(&owner, context, &stream) != TU_UAPI_OK ||
        capture(context, stream, function, &graph, 2U) != 0 ||
        tu_graph_instantiate(&foreign, graph, &invalid) != TU_UAPI_STALE ||
        invalid ||
        tu_graph_instantiate(&owner, graph, &exec) != TU_UAPI_OK ||
        !exec ||
        tu_module_unload(&owner, module) != TU_UAPI_BUSY ||
        tu_graph_destroy(&owner, graph) != TU_UAPI_OK ||
        tu_graph_instantiate(&owner, graph, &invalid) != TU_UAPI_STALE)
        goto done;
    graph = 0;
    if (tu_graph_exec_destroy(&foreign, exec) != TU_UAPI_STALE ||
        tu_graph_exec_destroy(&owner, exec) != TU_UAPI_OK ||
        tu_graph_exec_destroy(&owner, exec) != TU_UAPI_STALE)
        goto done;
    exec = 0;
    if (capture(context, stream, function, &graph, 2U) != 0 ||
        tu_graph_test_set_edge(&owner, graph, 0U, 0U) != TU_UAPI_OK ||
        tu_graph_instantiate(&owner, graph, &invalid) != TU_UAPI_INVALID ||
        invalid ||
        tu_graph_destroy(&owner, graph) != TU_UAPI_OK)
        goto done;
    graph = 0;
    if (capture(context, stream, function, &graph, 2U) != 0 ||
        tu_graph_test_set_edge(&owner, graph, 0U, 1U) != TU_UAPI_OK ||
        tu_graph_instantiate(&owner, graph, &invalid) != TU_UAPI_INVALID ||
        invalid ||
        tu_graph_destroy(&owner, graph) != TU_UAPI_OK)
        goto done;
    graph = 0;
    if (capture(context, stream, function, &graph, 2U) != 0 ||
        tu_graph_test_set_edge(&owner, graph, 1U, 2U) != TU_UAPI_OK ||
        tu_graph_instantiate(&owner, graph, &invalid) != TU_UAPI_INVALID ||
        invalid ||
        tu_graph_destroy(&owner, graph) != TU_UAPI_OK)
        goto done;
```

这两项负例向模板写入自环或越界依赖，然后要求实例化返回 INVALID、输出 Exec handle 保持零。每次都由原 owner 销毁模板，验证拓扑拒绝后引用仍可正常回收。全部负例通过后 `graph` 清零并进入公共成功出口；失败则走同一清理路径而保留非零结果。

```c
    graph = 0;
    result = 0;
done:
    if (graph && tu_graph_destroy(&owner, graph) != TU_UAPI_OK)
        result = -1;
    if (exec && tu_graph_exec_destroy(&owner, exec) != TU_UAPI_OK)
        result = -1;
    if (tu_graph_drop_owner(&owner) != TU_UAPI_OK)
        result = -1;
    if (stream && tu_stream_destroy(&owner, stream) != TU_UAPI_OK)
        result = -1;
    if (module && tu_module_unload(&owner, module) != TU_UAPI_OK)
        result = -1;
    if (context && tu_context_destroy(&owner, context) != TU_UAPI_OK)
        result = -1;
    tu_task_release(&owner);
    tu_task_release(&foreign);
    if (result) {
        tu_puts("TU U37 FAIL card=");
        tu_print_dec(card);
        tu_puts("\n");
    }
    return result;
}

int tu_test_unit37(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card) != 0)
            return -1;
    tu_puts("TU U37 CHECK kahn=1 refs=1 rollback=1 owner=1\n");
    return 0;
}
```

## RV64 用户态 stale 入口

```c
#include "runtime.h"

int main(int slot)
{
    TuU64 exec = 0;

    (void)slot;
    if (tu_runtime_graph_instantiate(0, &exec) != TU_UAPI_STALE || exec ||
        tu_runtime_graph_destroy(0) != TU_UAPI_STALE ||
        tu_runtime_graph_instantiate(0, 0) != TU_UAPI_INVALID)
        return 37;
    return 0;
}
```

## 预算、验收与对照资料

逻辑节点与编译命令各有 256 上限；1D Copy 跨页可产生多条 DMA，故节点数小于 256 不保证编译成功。Kernel 参数逐节点最多 256 B，累计对齐后最多 64 KiB。每个 IB 只容纳同一引擎的最多 64 条 64 B 命令，且不得跨 4 KiB 页；超过八段直接拒绝，不留部分可启动 Exec。失败释放已取得的 Module、pin、BO、Context、IB 和私有映射，保证下一次有效实例化不被前一次耗尽容量。

服务端 reference 单卡/六卡分别使用 `python3 examples/tutorial/run.py --unit 37 --profile reference --devices 1` 和 `--devices 6`。固定标记是 `TU U37 CHECK kahn=1 refs=1 rollback=1 owner=1`，之后还须看到累计 `TU UNIT PASS unit=37`。development 当前验收范围为构建；完成实例化 TODO 后须另行运行同一数值与引用门禁。

[U38](38-graph-replay.md) 把已实例化的 Exec 当成一个 Stream FIFO 作业提交，排队实例须持有发布时的版本与静态资源。U37 的 Kahn 顺序、256 节点/命令预算和八段限制在执行前固定，失败不占公开 ticket。[Linux kref](https://docs.kernel.org/core-api/kref.html) 的引用终结规则可用于对照 Exec 与在途 Job 的释放时点，但本章对象表和错误码仍由 RVOS 私有合同定义。
