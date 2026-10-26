# 第39章：Graph捕获实现

配套程序：U38；运行时使用 `UNIT=38`。

[U23](../part-04-memory-coherence/24-managed-ownership-transfer.md) 已让 BO/GPUVA、Stream 和 Managed lease 在设备 quiet 后安全收口；U38 在这些对象上记录 Task 私有的 Graph 模板。捕获只深拷贝节点参数与依赖，不提交 Ring 描述符，因而 Stream ticket、DMA 和 Managed lease 都保持原状。模板绑定一个 Task、Context、device 与 resource epoch，失败使捕获进入 INVALIDATED，End 仅在依赖完整时发布可实例化模板。

## 捕获边界与对象身份

入口先解析 Context 与 Stream 的 owner、代际、resource epoch，并要求根 Stream 没有排队项。Graph handle 采用 slot 加 generation；另一 Task 即使猜到数值也不能解析它。状态只有 IDLE、ACTIVE、INVALIDATED。首次不支持或非法操作把 ACTIVE 置为 INVALIDATED，并保存第一个错误；后续调用返回同一错误，End 清除捕获状态且不发布模板。空图也返回 INVALID。Graph 模板只保存描述，节点参数在进入 KMD 时深拷贝。

捕获是 Task 级状态，不是把实时 Stream 作业暂存在别处。这个区别可由测试直接观察：捕获前后的 Ring tail 相同，两个参与 Stream 都保持完成态。内部 Event record 保存其来源 Stream 的最后节点，另一个 Stream wait 只增加下一节点的依赖位；它不等待真实 Fence，也不产生独立的设备命令。根 Stream 最后必须 join 所有分支，End 才能发布模板。

下面是当前最终接口声明。U38 先提供捕获和模板寿命，后续 U39–U42 的入口有单独单元门禁。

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
#if TU_HAS_UNIT_40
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
#if TU_HAS_UNIT_39
/* Fixed KMD test only: inject a malformed edge before trust-boundary checks. */
int tu_graph_test_set_edge(TuTask *owner, u64 graph, u32 node, u32 dep);
#endif

#endif
```

## 节点、位图与捕获实现

每个节点携带四个 64 位依赖字，最多表示 256 个捕获节点。Kernel 节点保存 function 身份、grid/block/shared 参数和最多 256 B 的原始参数值；1D H2D/D2H 节点保存复制描述。Record/Wait 本身不计入这 256 个执行节点。跨流 Event 必须来自同一次内部捕获，错误来源或缺失来源会使本次捕获失效。这里没有子图、外部 Event、Host callback、二维/D2D/Pool 节点，也不暗示 DAG 并行回放。

直接代码包含 U39 以后条件编译的版本/作业结构定义，因为它们与捕获模板位于同一最终翻译单元；U38 的实际路径止于 `tu_graph_destroy`。大对象清零使用原位 `memset`，不能用可能在 RVOS 小内核栈上构造临时对象的整结构零值赋值。

> **示意片段**：展示 Graph 捕获层需要的接口与资源类型依赖。

```c
#include "graph.h"
#include "bo.h"
#include "event.h"
#include "fence.h"
#include "gpu_vm.h"
#include "gpuva.h"
#include "module.h"
#include "pin.h"
#include "stream.h"

#define TU_GRAPH_CAPACITY 2U
#define TU_GRAPH_EXEC_CAPACITY 2U
#define TU_GRAPH_SEGMENT_LIMIT 8U
#define TU_GRAPH_JOB_CAPACITY 16U

typedef enum TuCaptureState {
    TU_CAPTURE_IDLE,
    TU_CAPTURE_ACTIVE,
    TU_CAPTURE_INVALIDATED
} TuCaptureState;

typedef enum TuGraphNodeKind {
    TU_GRAPH_KERNEL = 1,
    TU_GRAPH_COPY = 2
} TuGraphNodeKind;

typedef struct TuGraphNode {
    u64 deps[TU_GRAPH_DEP_WORDS];
    u64 code_va;
    u64 function;
    TuCopyAsync copy;
    u32 kind;
    u32 param_bytes;
    u32 grid;
    u32 block;
    u32 shared_bytes;
    u8 params[TU_MODULE_PARAMS_MAX];
} TuGraphNode;

typedef struct TuCaptureStream {
    u64 handle;
    u64 pending[TU_GRAPH_DEP_WORDS];
    u32 last; /* One-based node index, zero for an empty frontier. */
    bool active;
} TuCaptureStream;

```

`TU_GRAPH_DEP_WORDS` 固定每节点依赖位图的容量，捕获只向 Task 私有模板追加节点和前沿。每次追加要在容量与 Context 校验通过后提交，失败保留首个错误并使捕获 INVALIDATED。此阶段 Ring tail 与设备 Fence 保持不变。

```c
typedef struct TuCaptureEvent {
    u64 handle;
    u64 frontier[TU_GRAPH_DEP_WORDS];
    bool active;
} TuCaptureEvent;

typedef struct TuGraph {
    TuTask *owner;
    TuContext *context;
    u64 context_handle;
    u64 resource_epoch;
    u64 root_stream;
    u32 owner_slot;
    u32 owner_generation;
    u32 generation;
    u32 node_count;
    u32 param_bytes;
    int first_error;
    TuCaptureState capture;
    bool active;
    bool public_handle;
    TuCaptureStream streams[TU_STREAM_CAPACITY];
    TuCaptureEvent events[TU_EVENT_CAPACITY];
    TuGraphNode nodes[TU_GRAPH_NODE_LIMIT];
} TuGraph;

#if TU_HAS_UNIT_39
typedef struct TuGraphResource {
    TuModule *module;
    TuHostPin *pin;
    TuBoCopyLease copy;
} TuGraphResource;

typedef struct TuGraphSegment {
    DmaBuffer page;
    u32 first;
    u32 count;
    u32 engine;
} TuGraphSegment;

typedef struct TuGraphVersion {
    u64 param_bo;
    u64 param_va;
    u32 param_bytes;
    u32 command_count;
    u32 segment_count;
    u32 refs;
    bool mapped;
    bool bo_private;
    bool va_private;
    bool ready;
    TuGraphSegment segments[TU_GRAPH_SEGMENT_LIMIT];
    GPGPUCommand commands[TU_GRAPH_NODE_LIMIT];
    u8 params[TU_GRAPH_PARAM_LIMIT];
} TuGraphVersion;

```

`TU_GRAPH_PARAM_LIMIT` 约束深拷贝的单节点参数，`TU_GRAPH_NODE_LIMIT` 限制模板节点数。Event 前沿只引用当前 Task 捕获范围内已记录的来源 Stream，跨 Context 或旧代 Event 被拒绝。容量失败进入 INVALIDATED，后续节点不得悄悄恢复成功。

> **示意片段**：说明实例化后 Graph Exec 持有节点与资源引用的边界。

```c
typedef struct TuGraphExec {
    TuTask *owner;
    TuContext *context;
    u64 context_handle;
    u64 resource_epoch;
    u32 owner_slot;
    u32 owner_generation;
    u32 generation;
    u32 node_count;
    u32 active_bank;
    u32 job_refs;
    u32 device;
    bool active;
    bool public_handle;
    u16 topo[TU_GRAPH_NODE_LIMIT];
    TuGraphNode topology[TU_GRAPH_NODE_LIMIT];
    TuGraphResource resources[TU_GRAPH_NODE_LIMIT];
    TuGraphVersion banks[2];
} TuGraphExec;

#if TU_UNIT >= 40
typedef enum TuGraphJobState {
    TU_GRAPH_JOB_PREPARED,
    TU_GRAPH_JOB_SUBMITTED,
    TU_GRAPH_JOB_TERMINAL
} TuGraphJobState;

typedef struct TuGraphJob {
    TuGraphExec *exec;
    TuGraphVersion *version;
    TuTask *owner;
    u64 fence_handle;
    u64 seqno;
    u32 generation;
    u32 cursor;
    int result;
    TuGraphJobState state;
    bool active;
    bool execution_hold;
} TuGraphJob;

static TuGraphJob tu_graph_jobs[TU_GRAPH_JOB_CAPACITY];
#endif

static TuGraphExec tu_graph_execs[TU_GRAPH_EXEC_CAPACITY];
static bool tu_graph_sort_done[TU_GRAPH_NODE_LIMIT];
static u32 tu_graph_sort_indegree[TU_GRAPH_NODE_LIMIT];
#endif

```

达到 `TU_GRAPH_NODE_LIMIT` 后，捕获不能再追加节点，`tu_graphs` 表也只保存验证通过的 Task 私有模板。End 对 INVALIDATED 状态返回原首错并撤销未发布的节点与引用。只有完整依赖和根 Stream join 成功才发布 handle。

```c
static TuGraph tu_graphs[TU_GRAPH_CAPACITY];

static TuGraph *tu_graph_capture(TuTask *owner)
{
    if (!owner)
        return NULL;
    for (u32 i = 0; i < TU_GRAPH_CAPACITY; ++i)
        if (tu_graphs[i].active && tu_graphs[i].owner_slot == owner->slot &&
            tu_graphs[i].owner_generation == owner->generation &&
            tu_graphs[i].capture != TU_CAPTURE_IDLE)
            return &tu_graphs[i];
    return NULL;
}

static TuGraph *tu_graph_owned(TuTask *owner, u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuGraph *graph;

    if (!owner || !slot || slot > TU_GRAPH_CAPACITY || !generation)
        return NULL;
    graph = &tu_graphs[slot - 1U];
    return graph->active && graph->public_handle &&
           graph->generation == generation &&
           graph->owner_slot == owner->slot &&
           graph->owner_generation == owner->generation ? graph : NULL;
}

static u64 tu_graph_handle(TuGraph *graph)
{
    return ((u64)graph->generation << 32) |
           (u32)(graph - tu_graphs + 1U);
}

static void tu_graph_release(TuGraph *graph)
{
    TuContext *context = graph->context;
    u32 generation = graph->generation;

    memset(graph, 0, sizeof(*graph));
    graph->generation = generation;
    if (context)
        tu_context_put(context);
}

```

`tu_context_put` 归还本次入口临时取得的 Context 引用，模板持有的 owner/epoch 身份仍留在 Graph 对象中。`tu_graph_capturing` 后续判定只对当前 Task 的 ACTIVE 捕获有效；Destroy 需等所有仍引用模板的对象退出。

```c
bool tu_graph_capturing(TuTask *owner)
{
    return tu_graph_capture(owner) != NULL;
}

int tu_graph_invalidate(TuTask *owner, int result)
{
    TuGraph *graph = tu_graph_capture(owner);

    if (!graph)
        return TU_UAPI_STALE;
    if (graph->capture == TU_CAPTURE_ACTIVE) {
        graph->capture = TU_CAPTURE_INVALIDATED;
        graph->first_error = result;
    }
    return graph->first_error;
}

static TuCaptureStream *tu_graph_stream(TuGraph *graph, u64 handle,
                                         bool create)
{
    TuCaptureStream *vacant = NULL;

    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuCaptureStream *stream = &graph->streams[i];

        if (stream->active && stream->handle == handle)
            return stream;
        if (!stream->active && !vacant)
            vacant = stream;
    }
    if (!create || !vacant)
        return NULL;
    *vacant = (TuCaptureStream){.handle = handle, .active = true};
    return vacant;
}

static TuCaptureEvent *tu_graph_event(TuGraph *graph, u64 handle,
                                       bool create)
{
    TuCaptureEvent *vacant = NULL;

    for (u32 i = 0; i < TU_EVENT_CAPACITY; ++i) {
        TuCaptureEvent *event = &graph->events[i];

```

`TU_EVENT_CAPACITY` 限制可记录的 Event 身份，`tu_graph_begin` 先核根 Stream 与 Context 再进入 ACTIVE。捕获随后只生成节点和依赖，不提交设备命令。任一校验失败保留原 Stream/Ring 状态并返回具体错误。

```c
        if (event->active && event->handle == handle)
            return event;
        if (!event->active && !vacant)
            vacant = event;
    }
    if (!create || !vacant)
        return NULL;
    *vacant = (TuCaptureEvent){.handle = handle, .active = true};
    return vacant;
}

int tu_graph_begin(TuTask *owner, u64 context_handle, u64 stream)
{
    TuContext *context;
    TuGraph *graph = NULL;
    u32 generation;
    int status;

    if (!owner || !stream)
        return TU_UAPI_INVALID;
    if (tu_graph_capturing(owner))
        return tu_graph_invalidate(owner, TU_UAPI_INVALID);
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_stream_capture_check(owner, stream, context);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
    for (u32 i = 0; i < TU_GRAPH_CAPACITY; ++i)
        if (!tu_graphs[i].active && tu_graphs[i].generation != ~0U) {
            graph = &tu_graphs[i];
            break;
        }
    if (!graph) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    generation = graph->generation + 1U;
    memset(graph, 0, sizeof(*graph));
    graph->generation = generation;
    graph->owner = owner;
    graph->owner_slot = owner->slot;
    graph->owner_generation = owner->generation;
    graph->context = context;
    graph->context_handle = context_handle;
    graph->resource_epoch = tu_context_resource_epoch(context);
    graph->root_stream = stream;
    graph->capture = TU_CAPTURE_ACTIVE;
    graph->active = true;
    (void)tu_graph_stream(graph, stream, true);
    return TU_UAPI_OK;
}

```

`tu_graph_capture_check` 每次操作都复核 Task、Context、device 与 resource epoch，旧代捕获不能接受新节点。Event 前沿只记录同一捕获范围的已接纳节点。失败使状态 INVALIDATED，End 传播首错而不发布模板。

```c
static int tu_graph_capture_check(TuGraph *graph, u64 context_handle,
                                   u64 stream_handle,
                                   TuCaptureStream **stream)
{
    int status;

    if (graph->capture == TU_CAPTURE_INVALIDATED)
        return graph->first_error;
    if (context_handle != graph->context_handle)
        return tu_graph_invalidate(graph->owner, TU_UAPI_STALE);
    status = tu_stream_capture_check(graph->owner, stream_handle,
                                     graph->context);
    if (status != TU_UAPI_OK)
        return tu_graph_invalidate(graph->owner, status);
    *stream = tu_graph_stream(graph, stream_handle, false);
    if (!*stream)
        return tu_graph_invalidate(graph->owner, TU_UAPI_NOT_SUPPORTED);
    return TU_UAPI_OK;
}

static int tu_graph_append(TuGraph *graph, TuCaptureStream *stream,
                            const TuGraphNode *source)
{
    TuGraphNode *node;
    u32 index = graph->node_count;

    if (index == TU_GRAPH_NODE_LIMIT ||
        source->param_bytes > TU_GRAPH_PARAM_LIMIT - graph->param_bytes)
        return tu_graph_invalidate(graph->owner, TU_UAPI_NO_MEMORY);
    node = &graph->nodes[index];
    *node = *source;
    for (u32 i = 0; i < TU_GRAPH_DEP_WORDS; ++i)
        node->deps[i] = stream->pending[i];
    if (stream->last) {
        u32 dep = stream->last - 1U;

        node->deps[dep >> 6] |= 1ULL << (dep & 63U);
    }
    graph->param_bytes += source->param_bytes;
    graph->node_count = index + 1U;
    stream->last = graph->node_count;
    for (u32 i = 0; i < TU_GRAPH_DEP_WORDS; ++i)
        stream->pending[i] = 0;
    return TU_UAPI_OK;
}

```

`tu_graph_capture_kernel` 先解析当前 Task 的 Module 与参数范围，随后把节点和依赖追加到 ACTIVE 模板。前一步虽返回 `TU_UAPI_OK`，后续深拷贝或容量失败仍使捕获 INVALIDATED。End 对残缺模板返回首错，不发布 Graph handle。

```c
int tu_graph_capture_kernel(TuTask *owner, u64 context, u64 stream_handle,
                            u64 function, const void *params,
                            u32 param_bytes, u32 grid, u32 block,
                            u32 shared_bytes)
{
    TuGraph *graph = tu_graph_capture(owner);
    TuCaptureStream *stream;
    TuGraphNode node = {0};
    int status;

    if (!graph)
        return TU_UAPI_STALE;
    status = tu_graph_capture_check(graph, context, stream_handle, &stream);
    if (status != TU_UAPI_OK)
        return status;
    if ((!params && param_bytes) || param_bytes > TU_MODULE_PARAMS_MAX)
        return tu_graph_invalidate(owner, TU_UAPI_INVALID);
    status = tu_module_graph_describe(owner, context, function, param_bytes,
                                      grid, block, shared_bytes,
                                      &node.code_va);
    if (status != TU_UAPI_OK)
        return tu_graph_invalidate(owner, status);
    node.kind = TU_GRAPH_KERNEL;
    node.function = function;
    node.param_bytes = param_bytes;
    node.grid = grid;
    node.block = block;
    node.shared_bytes = shared_bytes;
    if (param_bytes)
        memcpy(node.params, params, param_bytes);
    return tu_graph_append(graph, stream, &node);
}

int tu_graph_capture_copy(TuTask *owner, const TuCopyAsync *copy)
{
    TuGraph *graph = tu_graph_capture(owner);
    TuCaptureStream *stream;
    TuHostPin *pin;
    TuBoCopyLease lease;
    TuGraphNode node = {0};
    u32 access;
    int status;

```

`tu_graph_capture` 深拷贝输入参数并按依赖位图追加节点，先确认 handle 属于当前 owner。`TU_UAPI_STALE` 使旧代模板拒绝新操作；模板仍被引用时 Destroy 等引用安全退出。只有根 Stream join 完整，End 才返回可实例化 handle。

```c
    if (!graph)
        return TU_UAPI_STALE;
    if (!copy || copy->reserved || !copy->bytes ||
        copy->direction > TU_BO_COPY_D2H)
        return tu_graph_invalidate(owner, TU_UAPI_INVALID);
    status = tu_graph_capture_check(graph, copy->context, copy->stream,
                                    &stream);
    if (status != TU_UAPI_OK)
        return status;
    access = copy->direction == TU_BO_COPY_H2D ?
             TU_HOST_ACCESS_READ : TU_HOST_ACCESS_WRITE;
    status = tu_pin_acquire(owner, copy->pin, copy->host_offset,
                            copy->bytes, access, &pin);
    if (status != TU_UAPI_OK)
        return tu_graph_invalidate(owner, status);
    status = tu_bo_graph_copy_acquire(owner, graph->context, copy->bo,
                                      copy->bo_offset, copy->bytes, &lease);
    if (status == TU_UAPI_OK)
        tu_bo_copy_release(&lease);
    tu_pin_put(pin);
    if (status != TU_UAPI_OK)
        return tu_graph_invalidate(owner, status);
    node.kind = TU_GRAPH_COPY;
    node.copy = *copy;
    return tu_graph_append(graph, stream, &node);
}

int tu_graph_capture_event_record(TuTask *owner, u64 handle,
                                   u64 stream_handle)
{
    TuGraph *graph = tu_graph_capture(owner);
    TuCaptureStream *stream;
    TuCaptureEvent *event;
    int status;

    if (!graph)
        return TU_UAPI_STALE;
    status = tu_graph_capture_check(graph, graph->context_handle,
                                    stream_handle, &stream);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_event_capture_check(owner, handle, graph->context);
    if (status != TU_UAPI_OK)
        return tu_graph_invalidate(owner, status);
    event = tu_graph_event(graph, handle, true);
    if (!event)
        return tu_graph_invalidate(owner, TU_UAPI_NO_MEMORY);
    memcpy(event->frontier, stream->pending, sizeof(event->frontier));
    if (stream->last) {
        u32 index = stream->last - 1U;

```

`TU_UAPI_NO_MEMORY` 表示节点参数或依赖存储未取得，已分配部分按模板对象寿命回滚。依赖位图由 `TU_GRAPH_DEP_WORDS` 限界，不能因中途失败留下半个可见节点。Ring 和 Stream ticket 未被提交，设备状态保持原值。

```c
        event->frontier[index >> 6] |= 1ULL << (index & 63U);
    }
    for (u32 word = 0; word < TU_GRAPH_DEP_WORDS; ++word)
        if (event->frontier[word])
            return TU_UAPI_OK;
    return tu_graph_invalidate(owner, TU_UAPI_INVALID);
}

int tu_graph_capture_event_wait(TuTask *owner, u64 handle,
                                 u64 stream_handle)
{
    TuGraph *graph = tu_graph_capture(owner);
    TuCaptureStream *stream;
    TuCaptureEvent *event;
    int status;

    if (!graph)
        return TU_UAPI_STALE;
    if (graph->capture == TU_CAPTURE_INVALIDATED)
        return graph->first_error;
    status = tu_stream_capture_check(owner, stream_handle, graph->context);
    if (status != TU_UAPI_OK)
        return tu_graph_invalidate(owner, status);
    status = tu_event_capture_check(owner, handle, graph->context);
    if (status != TU_UAPI_OK)
        return tu_graph_invalidate(owner, status);
    event = tu_graph_event(graph, handle, false);
    if (!event)
        return tu_graph_invalidate(owner, TU_UAPI_NOT_SUPPORTED);
    stream = tu_graph_stream(graph, stream_handle, true);
    if (!stream)
        return tu_graph_invalidate(owner, TU_UAPI_NO_MEMORY);
    for (u32 word = 0; word < TU_GRAPH_DEP_WORDS; ++word)
        stream->pending[word] |= event->frontier[word];
    return TU_UAPI_OK;
}

int tu_graph_end(TuTask *owner, u64 stream, u64 *handle)
{
    TuGraph *graph = tu_graph_capture(owner);
    u64 joined[TU_GRAPH_DEP_WORDS] = {0};
    u32 root;
    int status;

```

`TU_GRAPH_DEP_WORDS` 的每一位只引用同模板内的先前节点，Event wait 把来源 Stream 前沿纳入后继依赖。`TU_UAPI_STALE` 拒绝旧代 Event 或 Context；错误沿捕获首错返回。未满足根 Stream join 的模板不会发布。

```c
    if (!graph || !handle)
        return TU_UAPI_STALE;
    *handle = 0;
    if (stream != graph->root_stream)
        (void)tu_graph_invalidate(owner, TU_UAPI_STALE);
    status = graph->capture == TU_CAPTURE_INVALIDATED ?
             graph->first_error : TU_UAPI_OK;
    if (status == TU_UAPI_OK && !graph->node_count)
        status = TU_UAPI_INVALID;
    root = graph->streams[0].last;
    if (status == TU_UAPI_OK && !root)
        status = TU_UAPI_INVALID;
    /* Every branch must flow back into the root's final node. */
    if (status == TU_UAPI_OK) {
        joined[(root - 1U) >> 6] |= 1ULL << ((root - 1U) & 63U);
        for (u32 i = root; i; --i) {
            u32 index = i - 1U;

            if (!(joined[index >> 6] & (1ULL << (index & 63U))))
                continue;
            for (u32 word = 0; word < TU_GRAPH_DEP_WORDS; ++word)
                joined[word] |= graph->nodes[index].deps[word];
        }
        for (u32 i = 0; i < graph->node_count; ++i)
            if (!(joined[i >> 6] & (1ULL << (i & 63U)))) {
                status = TU_UAPI_INVALID;
                break;
            }
    }
    graph->capture = TU_CAPTURE_IDLE;
    if (status != TU_UAPI_OK) {
        tu_graph_release(graph);
        return status;
    }
    graph->public_handle = true;
    *handle = tu_graph_handle(graph);
    return TU_UAPI_OK;
}

int tu_graph_destroy(TuTask *owner, u64 handle)
{
    TuGraph *graph = tu_graph_owned(owner, handle);

    if (!graph)
        return TU_UAPI_STALE;
    tu_graph_release(graph);
    return TU_UAPI_OK;
}
```

## UAPI 与原有 Event 路径

用户层只传值和代际 handle，不传 KMD 对象指针。Graph Begin/End/Destroy 与后续 Instantiate/Launch/Update/ExecDestroy 使用不同 request 结构，End 成功时才返回非零模板 handle。UAPI 入口检查 header 版本、大小和 reserved 字段；处于捕获时，同步、切换设备或未经允许的操作必须显式拒绝并留下 sticky error。

```c
typedef struct TuGraphBegin {
    TuUapiHeader header;
    TuU64 context;
    TuU64 stream;
    TuU32 flags;
    TuU32 reserved;
} TuGraphBegin;

typedef struct TuGraphEnd {
    TuUapiHeader header;
    TuU64 stream;
    TuU64 graph;
} TuGraphEnd;

typedef struct TuGraphHandle {
    TuUapiHeader header;
    TuU64 graph;
} TuGraphHandle;

typedef struct TuGraphInstantiate {
    TuUapiHeader header;
    TuU64 graph;
    TuU64 exec;
} TuGraphInstantiate;

typedef struct TuGraphLaunch {
    TuUapiHeader header;
    TuU64 exec;
    TuU64 stream;
} TuGraphLaunch;

typedef struct TuGraphExecUpdate {
    TuUapiHeader header;
    TuU64 exec;
    TuU64 graph;
} TuGraphExecUpdate;

typedef struct TuGraphExecDestroy {
    TuUapiHeader header;
    TuU64 exec;
} TuGraphExecDestroy;

```

原有 Event 的普通路径依然用 Stream 前缀快照和 Fence；仅在同一 Task 正捕获时转到 Graph 前沿记录。这样已有非 Graph Event 语义不受 U38 改动。下面代码也显示 Query/Sync 是执行期动作，不能误认为捕获中的依赖节点。

```c
int tu_event_destroy(TuTask *owner, u64 handle)
{
    TuEvent *event = tu_event_owned(owner, handle);

    if (!event)
        return TU_UAPI_STALE;
    if (event->latest) {
        tu_event_snapshot_put(event->latest);
        event->latest = NULL;
    }
    tu_context_put(event->context);
    event->context = NULL;
    event->active = false;
    return TU_UAPI_OK;
}

int tu_event_record(TuTask *owner, u64 handle, u64 stream)
{
#if TU_HAS_UNIT_38
    if (tu_graph_capturing(owner))
        return tu_graph_capture_event_record(owner, handle, stream);
#endif
    TuEvent *event = tu_event_owned(owner, handle);
    TuEventSnapshot *snapshot = NULL;
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_EVENT_SNAPSHOT_CAPACITY; ++i)
        if (!tu_snapshots[i].active) {
            snapshot = &tu_snapshots[i];
            break;
        }
    if (!snapshot)
        return TU_UAPI_NO_MEMORY;
    *snapshot = (TuEventSnapshot){0};
    status = tu_stream_prefix_capture(owner, stream, event->context,
                                       &snapshot->prefix);
    if (status != TU_UAPI_OK)
        return status;
    snapshot->refs = 1;
    snapshot->active = true;
    /* Empty or already retired prefixes do not pin the source Stream. */
    (void)tu_event_wait_result(snapshot);
    TuEventSnapshot *old = event->latest;

```

`tu_event_wait_result` 只观察固定 Event 前缀，`tu_event_snapshot_put` 归还这次捕获取得的引用。来源 Stream 后续提交不会改写已记录的依赖。引用释放失败或前沿不完整使捕获 INVALIDATED，而不把残缺节点交给实例化。

```c
    event->latest = snapshot;
    if (old)
        tu_event_snapshot_put(old);
    return TU_UAPI_OK;
}

int tu_event_query(TuTask *owner, u64 handle)
{
    TuEvent *event = tu_event_owned(owner, handle);
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    return event->latest ? tu_event_wait_result(event->latest) : TU_UAPI_OK;
}

int tu_event_sync(TuTask *owner, u64 handle)
{
    TuEvent *event = tu_event_owned(owner, handle);
    TuEventSnapshot *snapshot;
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    snapshot = event->latest;
    if (!snapshot)
        return TU_UAPI_OK;
    tu_event_snapshot_get(snapshot);
    status = tu_task_wait_gpu_event(owner, snapshot);
    tu_event_snapshot_put(snapshot);
    return status;
}

int tu_event_stream_wait(TuTask *owner, u64 handle, u64 stream)
{
#if TU_HAS_UNIT_38
    if (tu_graph_capturing(owner))
        return tu_graph_capture_event_wait(owner, handle, stream);
#endif
    TuEvent *event = tu_event_owned(owner, handle);
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    return tu_stream_wait_event(owner, stream, event->context,
                                event->latest);
}
```

## 捕获检查

固定程序以两条 Stream 和 Event 构造依赖边，EndCapture 以根流 Join 收口并深拷贝节点与参数。捕获阶段只记录模板，不提交 Ring；模板和 Exec 的引用在销毁与错误回滚后归还。

| 检查 | 预期 |
|---|---|
| 非法捕获状态、跨 Context/Event | 返回精确错误；首错使本次捕获 `INVALIDATED` |
| End 根流 Join | 所有捕获分支已闭合才产生 Graph |
| 参数与 Event 快照 | 后续修改原缓冲不改变已捕获值 |

单卡和六卡都按相同捕获输入矩阵检查首错、Join 与参数快照。

## 验收边界与对照材料

以 `python3 examples/tutorial/build.py --unit 38 --profile reference` 构建，再以 `python3 examples/tutorial/run.py --unit 38 --profile reference --devices 1` 或 `--devices 6` 运行。核对 `TU U38 CHECK capture=1 frontier=1 no-submit=1 sticky=1 origin=1` 和累计 `TU UNIT PASS unit=38`。development 当前只验收构建，完成入口后再运行相同门禁。

[U39](40-graph-instantiation.md) 从已发布模板编译 GraphExec，并固定 Module、BO、Pin 与命令页引用。[CUDA Graph](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/cuda-graphs.html) 与 [HIP Graph](https://rocm.docs.amd.com/projects/HIP/en/latest/how-to/hip_runtime_api/hipgraph.html) 可用于对照模板和执行对象的寿命层次。

## Development 复现

`run` 先构建本章 development profile，再启动固定程序；以下两档分别覆盖单卡和六卡。

```bash
make -C examples/tutorial run UNIT=38 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=38 PROFILE=development DEVICES=6
```

单卡检查本章的局部状态、数值与错误边界。六卡沿同一机制逐卡核对对象身份和完成结果。通过与否以本次构建和运行输出为准。
