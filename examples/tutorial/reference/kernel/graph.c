#include "graph.h"
#include "bo.h"
#include "event.h"
#include "fence.h"
#include "gpu_vm.h"
#include "gpuva.h"
#include "managed.h"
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
    u32 mapping_count;
    u32 device;
    bool active;
    bool public_handle;
    u16 topo[TU_GRAPH_NODE_LIMIT];
    TuGraphNode topology[TU_GRAPH_NODE_LIMIT];
    TuGraphResource resources[TU_GRAPH_NODE_LIMIT];
    TuVmMapping *mappings[TU_GPUVA_CAPACITY];
    TuGraphVersion banks[2];
} TuGraphExec;

#if TU_HAS_UNIT_40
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

#if TU_HAS_UNIT_39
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
#if TU_HAS_UNIT_39
    TuGraph *source = tu_graph_owned(owner, graph);
    TuGraphExec *candidate = NULL;
    TuContext *context;
    u32 generation;
    int status;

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

int tu_graph_launch(TuTask *owner, u64 exec, u64 stream)
{
#if TU_HAS_UNIT_40
    return tu_stream_graph_launch_async(owner, exec, stream);
#else
    (void)owner; (void)exec; (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
#endif
}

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
