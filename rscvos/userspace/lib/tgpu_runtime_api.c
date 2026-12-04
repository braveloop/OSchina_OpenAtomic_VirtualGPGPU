#include <rvos/tgpu_runtime_api.h>
#include <rvos/gpgpu_abi.h>
#include <rvos/pci.h>
#include <rvos/string.h>
/* Access the explicit-context implementation hidden by facade macros. */
#undef tgpuGetDeviceProperties
#undef tgpuMalloc
#undef tgpuMallocManaged
#undef tgpuFree
#undef tgpuMemcpy
#undef tgpuMemcpyAsync
#undef tgpuMemcpy2DAsync
#undef tgpuMallocHost
#undef tgpuFreeHost
#undef tgpuHostRegister
#undef tgpuHostUnregister
#undef tgpuStreamCreate
#undef tgpuStreamCreateWithFlags
#undef tgpuStreamCreateWithPriority
#undef tgpuStreamDestroy
#undef tgpuStreamQuery
#undef tgpuStreamSynchronize
#undef tgpuStreamGetFlags
#undef tgpuStreamGetPriority
#undef tgpuStreamWaitEvent
#undef tgpuEventCreate
#undef tgpuEventCreateWithFlags
#undef tgpuEventDestroy
#undef tgpuEventRecord
#undef tgpuEventQuery
#undef tgpuEventSynchronize
#undef tgpuEventElapsedTime
#undef tgpuStreamBeginCapture
#undef tgpuStreamEndCapture
#undef tgpuGraphInstantiate
#undef tgpuGraphLaunch
#undef tgpuGraphDestroy
#undef tgpuGraphExecDestroy
#define TGPU_RUNTIME_MAX_ALLOCATIONS 64U
#define TGPU_RUNTIME_MAX_HOST_REGIONS 16U
#define TGPU_RUNTIME_MAX_GRAPHS 8U
#define TGPU_RUNTIME_MAX_GRAPH_EXECS 8U
#define TGPU_RUNTIME_CAPTURE_STREAMS 9U
#define TGPU_RUNTIME_CAPTURE_EVENTS 16U
#define TGPU_RUNTIME_NODE_WORDS ((TGPU_GRAPH_MAX_NODES + 63U) / 64U)
#define TGPU_RUNTIME_STATE_COLD 0x54474330U
#define TGPU_RUNTIME_STATE_READY 0x54474331U
typedef struct {
    bool active;
    bool managed;
    TgpuContext context;
    TgpuMemory memory;
    u64 address;
    u64 size;
} TgpuRuntimeAllocation;
typedef struct {
    bool active;
    bool allocated;
    TgpuContext context;
    TgpuHostMemory host_memory;
    u64 address;
    u64 size;
} TgpuRuntimeHostRegion;
typedef struct {
    u64 words[TGPU_RUNTIME_NODE_WORDS];
} TgpuRuntimeNodeSet;
typedef struct {
    TgpuGraphNode node;
    TgpuRuntimeNodeSet dependencies;
} TgpuRuntimeGraphNode;
typedef struct {
    bool active;
    u32 generation;
    TgpuContext context;
    u32 node_count;
    TgpuRuntimeGraphNode nodes[TGPU_GRAPH_MAX_NODES];
} TgpuRuntimeGraph;
typedef struct {
    bool active;
    u32 generation;
    TgpuContext context;
    TgpuGraphExecutable kmd_exec;
} TgpuRuntimeGraphExec;
typedef struct {
    bool active;
    tgpuStream_t stream;
    bool has_last;
    u32 last_node;
    TgpuRuntimeNodeSet pending_dependencies;
} TgpuRuntimeCaptureStream;
typedef struct {
    bool active;
    tgpuEvent_t event;
    TgpuRuntimeNodeSet dependencies;
} TgpuRuntimeCaptureEvent;
typedef struct {
    bool active;
    bool invalidated;
    tgpuError_t error;
    tgpuStream_t origin_stream;
    u32 node_count;
    TgpuRuntimeGraphNode nodes[TGPU_GRAPH_MAX_NODES];
    TgpuRuntimeCaptureStream streams[TGPU_RUNTIME_CAPTURE_STREAMS];
    TgpuRuntimeCaptureEvent events[TGPU_RUNTIME_CAPTURE_EVENTS];
} TgpuRuntimeCapture;

typedef struct {
    bool active;
    int device;
    TgpuContext context;
    u32 resource_epoch;
    TgpuRuntimeAllocation allocations[TGPU_RUNTIME_MAX_ALLOCATIONS];
    TgpuRuntimeHostRegion host_regions[TGPU_RUNTIME_MAX_HOST_REGIONS];
    TgpuRuntimeGraph graphs[TGPU_RUNTIME_MAX_GRAPHS];
    TgpuRuntimeGraphExec graph_execs[TGPU_RUNTIME_MAX_GRAPH_EXECS];
    TgpuRuntimeCapture capture;
} TgpuRuntimeDeviceState;
#define TGPU_RUNTIME_MAX_CONTEXTS 16U

static int runtime_device = -1;
static int runtime_state_index = -1;
static tgpuError_t runtime_last_error = tgpuSuccess;
static u32 runtime_graph_generation;
static TgpuRuntimeDeviceState runtime_contexts[TGPU_RUNTIME_MAX_CONTEXTS];
static TgpuContext runtime_primary_contexts[GPU_MAX_DEVICES];
#define runtime_state_for_device \
    runtime_contexts[runtime_state_index < 0 ? 0 : runtime_state_index]
#define runtime_context runtime_state_for_device.context
#define runtime_allocations runtime_state_for_device.allocations
#define runtime_host_regions runtime_state_for_device.host_regions
#define runtime_graphs runtime_state_for_device.graphs
#define runtime_graph_execs runtime_state_for_device.graph_execs
#define runtime_capture runtime_state_for_device.capture
/* Topological output is needed only during synchronous Instantiate.  A
 * single workspace avoids duplicating 64 nodes in every executable handle. */
static TgpuGraphNode runtime_instantiate_nodes[TGPU_GRAPH_MAX_NODES];
/* Non-zero initializers stay in .data even on the minimal RVOS ELF loader. */
static u32 runtime_state = TGPU_RUNTIME_STATE_COLD;
static void runtime_initialize(void)
{
    if (runtime_state == TGPU_RUNTIME_STATE_READY) {
        return;
    }
    runtime_device = -1;
    runtime_last_error = tgpuSuccess;
    runtime_graph_generation = 0;
    runtime_state_index = -1;
    memset(runtime_contexts, 0, sizeof(runtime_contexts));
    memset(runtime_primary_contexts, 0, sizeof(runtime_primary_contexts));
    runtime_state = TGPU_RUNTIME_STATE_READY;
}
static tgpuError_t remember_error(tgpuError_t status)
{
    runtime_initialize();
    runtime_last_error = status;
    return status;
}
static tgpuError_t select_context_state(TgpuContext context,
                                        const TgpuContextInfoRequest *info)
{
    int free_index = -1;
    if (!context || !info || info->device >= GPU_MAX_DEVICES ||
        !info->resources_active) {
        return tgpuErrorInvalidValue;
    }
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_CONTEXTS; index++) {
        TgpuRuntimeDeviceState *state = &runtime_contexts[index];
        if (state->active && state->context == context) {
            if (state->resource_epoch != info->resource_epoch) {
                memset(state, 0, sizeof(*state));
                state->active = true;
                state->context = context;
                state->device = (int)info->device;
                state->resource_epoch = info->resource_epoch;
            }
            runtime_state_index = (int)index;
            runtime_device = (int)info->device;
            return tgpuSuccess;
        }
        if (!state->active && free_index < 0) {
            free_index = (int)index;
        }
    }
    if (free_index < 0) {
        return tgpuErrorMemoryAllocation;
    }
    TgpuRuntimeDeviceState *state = &runtime_contexts[free_index];
    memset(state, 0, sizeof(*state));
    state->active = true;
    state->context = context;
    state->device = (int)info->device;
    state->resource_epoch = info->resource_epoch;
    runtime_state_index = free_index;
    runtime_device = state->device;
    return tgpuSuccess;
}
static tgpuError_t ensure_device_primary(int device, TgpuContext *context)
{
    TgpuContextInfoRequest info;
    tgpuError_t status;
    if (device < 0 || device >= (int)GPU_MAX_DEVICES || !context) {
        return tgpuErrorInvalidValue;
    }
    if (!runtime_primary_contexts[device]) {
        status = tgpuDevicePrimaryContextRetain(
            &runtime_primary_contexts[device], device);
        if (status != tgpuSuccess) {
            return status;
        }
    } else {
        TgpuContext retained = 0;

        status = tgpuContextGetInfo(runtime_primary_contexts[device], &info);
        if (status != tgpuSuccess || info.device != (u32)device ||
            info.kind != TGPU_CONTEXT_KIND_PRIMARY) {
            return status == tgpuSuccess ? tgpuErrorInvalidValue : status;
        }
        if (!info.resources_active) {
            status = tgpuDevicePrimaryContextRetain(&retained, device);
            if (status != tgpuSuccess ||
                retained != runtime_primary_contexts[device]) {
                return status == tgpuSuccess
                     ? tgpuErrorInvalidValue : status;
            }
        }
    }
    *context = runtime_primary_contexts[device];
    return tgpuSuccess;
}
static tgpuError_t ensure_context(void)
{
    TgpuContext context = 0;
    TgpuContextInfoRequest info;
    tgpuError_t status;
    runtime_initialize();
    status = tgpuContextGetCurrent(&context);
    if (status != tgpuSuccess) {
        return status;
    }
    if (!context) {
        int device = runtime_device < 0 ? 0 : runtime_device;
        status = ensure_device_primary(device, &context);
        if (status != tgpuSuccess) {
            return status;
        }
        status = tgpuContextSetCurrent(context);
        if (status != tgpuSuccess) {
            return status;
        }
    }
    status = tgpuContextGetInfo(context, &info);
    if (status != tgpuSuccess) {
        return status;
    }
    if (info.kind == TGPU_CONTEXT_KIND_PRIMARY) {
        TgpuContext retained = 0;
        bool was_inactive = !info.resources_active;

        if (info.device >= GPU_MAX_DEVICES) {
            return tgpuErrorInvalidValue;
        }
        status = ensure_device_primary((int)info.device, &retained);
        if (status != tgpuSuccess || retained != context) {
            return status == tgpuSuccess
                 ? tgpuErrorInvalidValue : status;
        }
        if (was_inactive) {
            status = tgpuContextGetInfo(context, &info);
            if (status != tgpuSuccess) {
                return status;
            }
        }
    }
    return select_context_state(context, &info);
}
static TgpuRuntimeAllocation *find_allocation_in_state(
    TgpuRuntimeDeviceState *state, const void *pointer,
    size_t size, bool exact_start)
{
    u64 address = (u64)pointer;
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_ALLOCATIONS; index++) {
        TgpuRuntimeAllocation *allocation = &state->allocations[index];
        u64 offset;
        if (!allocation->active || allocation->context != state->context ||
            address < allocation->address) {
            continue;
        }
        offset = address - allocation->address;
        if ((exact_start && offset) || offset > allocation->size ||
            size > allocation->size - offset) {
            continue;
        }
        return allocation;
    }
    return NULL;
}
static TgpuRuntimeAllocation *find_allocation(const void *pointer,
                                              size_t size,
                                              bool exact_start)
{
    return find_allocation_in_state(&runtime_state_for_device, pointer,
                                    size, exact_start);
}

static TgpuRuntimeDeviceState *state_for_context(TgpuContext context)
{
    TgpuContextInfoRequest info;

    if (!context || tgpuContextGetInfo(context, &info) != tgpuSuccess ||
        !info.resources_active) {
        return NULL;
    }
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_CONTEXTS; index++) {
        TgpuRuntimeDeviceState *state = &runtime_contexts[index];

        if (state->active && state->context == context &&
            state->device == (int)info.device &&
            state->resource_epoch == info.resource_epoch) {
            return state;
        }
    }
    return NULL;
}

tgpuError_t tgpuRuntimeTransportWindow(TgpuTransport *transport,
                                       TgpuContext source_context,
                                       const void *source,
                                       TgpuContext target_context,
                                       void *target, size_t size)
{
    TgpuRuntimeDeviceState *source_state = state_for_context(source_context);
    TgpuRuntimeDeviceState *target_state = state_for_context(target_context);
    TgpuRuntimeAllocation *source_allocation;
    TgpuRuntimeAllocation *target_allocation;
    int status;

    /* Callers zero-initialize a new transport. Reuse never replaces an
     * active window or a transfer that still owns a staging slot. */
    if (!transport || !source_state || !target_state || !size) {
        return remember_error(tgpuErrorInvalidValue);
    }
    if (transport->state != TGPU_TRANSPORT_DISCONNECTED &&
        transport->state != TGPU_TRANSPORT_ABORTED &&
        transport->state != TGPU_TRANSPORT_CONNECTED &&
        transport->state != TGPU_TRANSPORT_COMPLETE) {
        return remember_error(tgpuErrorResourceBusy);
    }
    if ((transport->state == TGPU_TRANSPORT_CONNECTED ||
         transport->state == TGPU_TRANSPORT_COMPLETE) &&
        (transport->source_context != source_context ||
         transport->target_context != target_context)) {
        return remember_error(tgpuErrorInvalidValue);
    }
    source_allocation = find_allocation_in_state(source_state, source,
                                                 size, false);
    target_allocation = find_allocation_in_state(target_state, target,
                                                 size, false);
    if (!source_allocation || !target_allocation) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuSuccess;
    if (transport->state == TGPU_TRANSPORT_DISCONNECTED ||
        transport->state == TGPU_TRANSPORT_ABORTED) {
        status = tgpuTransportConnect(transport, source_context,
                                      target_context);
    }
    if (status == tgpuSuccess) {
        status = tgpuTransportRegisterWindow(
            transport, source_allocation->memory, (u64)source,
            target_allocation->memory, (u64)target, size);
    }
    return remember_error(status);
}
static TgpuRuntimeHostRegion *find_host_region(const void *pointer,
                                               size_t size,
                                               bool exact_start)
{
    u64 address = (u64)pointer;
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_HOST_REGIONS; index++) {
        TgpuRuntimeHostRegion *region = &runtime_host_regions[index];
        u64 offset;
        if (!region->active || region->context != runtime_context ||
            address < region->address) {
            continue;
        }
        offset = address - region->address;
        if ((exact_start && offset) || offset > region->size ||
            size > region->size - offset) {
            continue;
        }
        return region;
    }
    return NULL;
}
static int runtime_rectangle_span(size_t pitch, size_t width,
                                  size_t height, size_t *span)
{
    size_t rows;
    if (!span || !width || !height || width > pitch) {
        return -1;
    }
    rows = height - 1;
    if (rows && pitch > (~(size_t)0 - width) / rows) {
        return -1;
    }
    *span = rows * pitch + width;
    return 0;
}
static TgpuRuntimeAllocation *runtime_free_allocation_slot(void)
{
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_ALLOCATIONS; index++) {
        if (!runtime_allocations[index].active) {
            return &runtime_allocations[index];
        }
    }
    return NULL;
}
static bool runtime_has_managed_allocation(void)
{
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_ALLOCATIONS; index++) {
        if (runtime_allocations[index].active &&
            runtime_allocations[index].context == runtime_context &&
            runtime_allocations[index].managed) {
            return true;
        }
    }
    return false;
}
static TgpuRuntimeHostRegion *runtime_free_host_region_slot(void)
{
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_HOST_REGIONS; index++) {
        if (!runtime_host_regions[index].active) {
            return &runtime_host_regions[index];
        }
    }
    return NULL;
}
static tgpuMemcpyKind runtime_resolve_memcpy_kind(
    const void *destination, size_t destination_span,
    const void *source, size_t source_span, tgpuMemcpyKind kind)
{
    if (kind != tgpuMemcpyDefault) {
        return kind;
    }
    bool destination_device =
        find_allocation(destination, destination_span, false) != NULL;
    bool source_device =
        find_allocation(source, source_span, false) != NULL;
    return destination_device && !source_device ? tgpuMemcpyHostToDevice :
           !destination_device && source_device ? tgpuMemcpyDeviceToHost :
           !destination_device && !source_device ? tgpuMemcpyHostToHost :
           tgpuMemcpyDeviceToDevice;
}
typedef struct {
    TgpuRuntimeAllocation *allocation;
    const void *host_pointer;
    u64 memory_offset;
    tgpuMemcpyKind kind;
} TgpuRuntimeMemcpyEndpoints;

static tgpuError_t runtime_memcpy_endpoints(
    void *destination, size_t destination_span, const void *source,
    size_t source_span, tgpuMemcpyKind kind,
    TgpuRuntimeMemcpyEndpoints *endpoints)
{
    TgpuRuntimeAllocation *allocation = NULL;
    const void *device_pointer = NULL;

    kind = runtime_resolve_memcpy_kind(destination, destination_span,
                                       source, source_span, kind);
    if (kind == tgpuMemcpyHostToDevice) {
        device_pointer = destination;
        allocation = find_allocation(destination, destination_span, false);
        endpoints->host_pointer = source;
    } else if (kind == tgpuMemcpyDeviceToHost) {
        device_pointer = source;
        allocation = find_allocation(source, source_span, false);
        endpoints->host_pointer = destination;
    } else {
        endpoints->kind = kind;
        return kind == tgpuMemcpyHostToHost ? tgpuSuccess :
               kind == tgpuMemcpyDeviceToDevice ? tgpuErrorNotSupported :
               tgpuErrorInvalidValue;
    }
    if (!allocation || allocation->managed) {
        return tgpuErrorInvalidValue;
    }
    endpoints->allocation = allocation;
    endpoints->memory_offset = (u64)device_pointer - allocation->address;
    endpoints->kind = kind;
    return tgpuSuccess;
}

static void runtime_publish_allocation(TgpuRuntimeAllocation *slot,
                                       TgpuMemory memory, u64 address,
                                       u64 size, bool managed)
{
    *slot = (TgpuRuntimeAllocation) {
        .active = true,
        .managed = managed,
        .context = runtime_context,
        .memory = memory,
        .address = address,
        .size = size,
    };
}

static void runtime_publish_host_region(TgpuRuntimeHostRegion *slot,
                                        TgpuHostMemory handle,
                                        const void *pointer, u64 size,
                                        bool allocated)
{
    *slot = (TgpuRuntimeHostRegion) {
        .active = true,
        .allocated = allocated,
        .context = runtime_context,
        .host_memory = handle,
        .address = (u64)pointer,
        .size = size,
    };
}
static u32 runtime_next_generation(void)
{
    runtime_graph_generation++;
    if (!runtime_graph_generation) {
        runtime_graph_generation = 1U;
    }
    return runtime_graph_generation;
}
static u32 runtime_graph_handle(u32 index, u32 generation)
{
    return generation << 8 | (index + 1U);
}
static int runtime_graph_decode(u32 handle, u32 limit,
                                u32 *index, u32 *generation)
{
    u32 slot = handle & 0xffU;
    if (!slot || slot > limit || !(handle >> 8)) {
        return -1;
    }
    *index = slot - 1U;
    *generation = handle >> 8;
    return 0;
}
static TgpuRuntimeGraph *runtime_get_graph(tgpuGraph_t handle)
{
    u32 index;
    u32 generation;
    if (runtime_graph_decode(handle, TGPU_RUNTIME_MAX_GRAPHS,
                             &index, &generation) != 0 ||
        !runtime_graphs[index].active ||
        runtime_graphs[index].generation != generation ||
        runtime_graphs[index].context != runtime_context) {
        return NULL;
    }
    return &runtime_graphs[index];
}
static TgpuRuntimeGraphExec *runtime_get_graph_exec(
    tgpuGraphExec_t handle)
{
    u32 index;
    u32 generation;
    if (runtime_graph_decode(handle, TGPU_RUNTIME_MAX_GRAPH_EXECS,
                             &index, &generation) != 0 ||
        !runtime_graph_execs[index].active ||
        runtime_graph_execs[index].generation != generation ||
        runtime_graph_execs[index].context != runtime_context) {
        return NULL;
    }
    return &runtime_graph_execs[index];
}
static TgpuRuntimeCaptureStream *capture_find_stream(tgpuStream_t stream)
{
    if (!runtime_capture.active) {
        return NULL;
    }
    for (u32 index = 0; index < TGPU_RUNTIME_CAPTURE_STREAMS; index++) {
        TgpuRuntimeCaptureStream *state = &runtime_capture.streams[index];
        if (state->active && state->stream == stream) {
            return state;
        }
    }
    return NULL;
}
static TgpuRuntimeCaptureStream *capture_add_stream(tgpuStream_t stream)
{
    TgpuRuntimeCaptureStream *state = capture_find_stream(stream);
    if (state) {
        return state;
    }
    for (u32 index = 0; index < TGPU_RUNTIME_CAPTURE_STREAMS; index++) {
        state = &runtime_capture.streams[index];
        if (!state->active) {
            memset(state, 0, sizeof(*state));
            state->active = true;
            state->stream = stream;
            return state;
        }
    }
    return NULL;
}
static TgpuRuntimeCaptureEvent *capture_find_event(tgpuEvent_t event)
{
    for (u32 index = 0; index < TGPU_RUNTIME_CAPTURE_EVENTS; index++) {
        TgpuRuntimeCaptureEvent *state = &runtime_capture.events[index];
        if (state->active && state->event == event) {
            return state;
        }
    }
    return NULL;
}
static void capture_invalidate(tgpuError_t error)
{
    if (runtime_capture.active) {
        runtime_capture.invalidated = true;
        if (runtime_capture.error == tgpuSuccess) {
            runtime_capture.error = error;
        }
    }
}
static void runtime_nodes_set(TgpuRuntimeNodeSet *set, u32 node)
{
    set->words[node / 64U] |= 1ULL << (node % 64U);
}
static void runtime_nodes_clear(TgpuRuntimeNodeSet *set, u32 node)
{
    set->words[node / 64U] &= ~(1ULL << (node % 64U));
}
static bool runtime_nodes_has(const TgpuRuntimeNodeSet *set, u32 node)
{
    return set->words[node / 64U] & (1ULL << (node % 64U));
}
static bool runtime_nodes_empty(const TgpuRuntimeNodeSet *set)
{
    for (u32 word = 0; word < TGPU_RUNTIME_NODE_WORDS; word++) {
        if (set->words[word]) {
            return false;
        }
    }
    return true;
}
static bool runtime_nodes_intersect(const TgpuRuntimeNodeSet *left,
                                    const TgpuRuntimeNodeSet *right)
{
    for (u32 word = 0; word < TGPU_RUNTIME_NODE_WORDS; word++) {
        if (left->words[word] & right->words[word]) {
            return true;
        }
    }
    return false;
}
static void runtime_nodes_or(TgpuRuntimeNodeSet *destination,
                             const TgpuRuntimeNodeSet *source)
{
    for (u32 word = 0; word < TGPU_RUNTIME_NODE_WORDS; word++) {
        destination->words[word] |= source->words[word];
    }
}
static bool runtime_nodes_equal(const TgpuRuntimeNodeSet *left,
                                const TgpuRuntimeNodeSet *right)
{
    for (u32 word = 0; word < TGPU_RUNTIME_NODE_WORDS; word++) {
        if (left->words[word] != right->words[word]) {
            return false;
        }
    }
    return true;
}
static TgpuRuntimeNodeSet runtime_node_mask(u32 node_count)
{
    TgpuRuntimeNodeSet result = { 0 };
    for (u32 node = 0; node < node_count; node++) {
        runtime_nodes_set(&result, node);
    }
    return result;
}
/* Returns 1 when the node was captured, 0 when the stream is not part of the
 * active capture, and a negative tgpu error when capture was invalidated. */
static int capture_append_node(tgpuStream_t stream,
                               const TgpuGraphNode *node)
{
    TgpuRuntimeCaptureStream *state = capture_find_stream(stream);
    TgpuRuntimeGraphNode *destination;
    u32 index;
    if (!state) {
        return 0;
    }
    if (runtime_capture.invalidated || !node ||
        runtime_capture.node_count >= TGPU_GRAPH_MAX_NODES) {
        capture_invalidate(tgpuErrorResourceBusy);
        return runtime_capture.error;
    }
    index = runtime_capture.node_count++;
    destination = &runtime_capture.nodes[index];
    memset(destination, 0, sizeof(*destination));
    destination->node = *node;
    destination->dependencies = state->pending_dependencies;
    if (state->has_last) {
        runtime_nodes_set(&destination->dependencies, state->last_node);
    }
    memset(&state->pending_dependencies, 0,
           sizeof(state->pending_dependencies));
    state->has_last = true;
    state->last_node = index;
    return 1;
}
static void capture_ancestor_set(u32 node, TgpuRuntimeNodeSet *result)
{
    TgpuRuntimeNodeSet previous;
    memset(result, 0, sizeof(*result));
    runtime_nodes_set(result, node);
    do {
        previous = *result;
        for (u32 index = 0; index < runtime_capture.node_count; index++) {
            if (runtime_nodes_has(result, index)) {
                runtime_nodes_or(result,
                    &runtime_capture.nodes[index].dependencies);
            }
        }
    } while (!runtime_nodes_equal(result, &previous));
}
tgpuError_t tgpuGetDeviceCount(int *count)
{
    TgpuDeviceProperties properties;
    tgpuError_t status;
    runtime_initialize();
    if (!count) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuGetDevicePropertiesRaw(&properties, 0);
    *count = status == tgpuSuccess ? (int)properties.device_count : 0;
    return remember_error(status);
}
tgpuError_t tgpuRuntimeGetDeviceProperties(tgpuDeviceProp *properties,
                                           int device)
{
    runtime_initialize();
    if (!properties || device < 0) {
        return remember_error(tgpuErrorInvalidValue);
    }
    return remember_error(tgpuGetDevicePropertiesRaw(properties, device));
}
tgpuError_t tgpuSetDevice(int device)
{
    TgpuContext context;
    tgpuError_t status;
    TgpuDeviceProperties properties;

    runtime_initialize();
    if (device < 0 || tgpuGetDevicePropertiesRaw(&properties, device) !=
                      tgpuSuccess) {
        return remember_error(tgpuErrorInvalidValue);
    }
    if (runtime_device >= 0 && runtime_device != device &&
        runtime_capture.active) {
        return remember_error(tgpuErrorNotSupported);
    }
    status = ensure_device_primary(device, &context);
    if (status == tgpuSuccess) {
        status = tgpuContextSetCurrent(context);
    }
    if (status == tgpuSuccess) {
        runtime_device = device;
        status = ensure_context();
    }
    return remember_error(status);
}
tgpuError_t tgpuGetDevice(int *device)
{
    TgpuContext context = 0;
    int current_device;
    runtime_initialize();
    if (!device) {
        return remember_error(tgpuErrorInvalidValue);
    }
    if (tgpuContextGetCurrent(&context) == tgpuSuccess && context) {
        if (tgpuContextGetDevice(context, &current_device) != tgpuSuccess) {
            return remember_error(tgpuErrorInvalidValue);
        }
        *device = current_device;
        return remember_error(tgpuSuccess);
    }
    *device = runtime_device < 0 ? 0 : runtime_device;
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuGetCurrentContext(TgpuContext *context)
{
    if (!context) {
        return remember_error(tgpuErrorInvalidValue);
    }
    return remember_error(tgpuContextGetCurrent(context));
}
tgpuError_t tgpuDeviceReset(void)
{
    TgpuContext current = 0;
    int device = runtime_device < 0 ? 0 : runtime_device;
    tgpuError_t status;

    if (tgpuContextGetCurrent(&current) == tgpuSuccess && current) {
        status = tgpuContextGetDevice(current, &device);
        if (status != tgpuSuccess) {
            return remember_error(status);
        }
    }
    status = tgpuDevicePrimaryContextReset(device);
    if (status == tgpuSuccess) {
        for (u32 index = 0; index < TGPU_RUNTIME_MAX_CONTEXTS; index++) {
            if (runtime_contexts[index].active &&
                runtime_contexts[index].device == device &&
                runtime_contexts[index].context ==
                    runtime_primary_contexts[device]) {
                memset(&runtime_contexts[index], 0,
                       sizeof(runtime_contexts[index]));
            }
        }
        runtime_state_index = -1;
    }
    return remember_error(status);
}
tgpuError_t tgpuDeviceSynchronize(void)
{
    tgpuError_t status = ensure_context();
    if (status == tgpuSuccess) {
        status = tgpuContextSynchronize(runtime_context);
    }
    return remember_error(status);
}
tgpuError_t tgpuRuntimeMalloc(void **device_pointer, size_t size)
{
    TgpuRuntimeAllocation *slot = NULL;
    TgpuMemory memory;
    u64 address;
    tgpuError_t status;
    if (!device_pointer || !size) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    slot = runtime_free_allocation_slot();
    if (!slot) {
        return remember_error(tgpuErrorMemoryAllocation);
    }
    status = tgpuMalloc(runtime_context, &memory, &address, size);
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    runtime_publish_allocation(slot, memory, address, size, false);
    *device_pointer = (void *)address;
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuRuntimeMallocManaged(void **pointer, size_t size)
{
    TgpuRuntimeAllocation *allocation;
    TgpuMemory memory = 0;
    u64 address = 0;
    tgpuError_t status = ensure_context();

    if (!pointer || !size) {
        return remember_error(tgpuErrorInvalidValue);
    }
    *pointer = NULL;
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    allocation = runtime_free_allocation_slot();
    if (!allocation) {
        return remember_error(tgpuErrorMemoryAllocation);
    }
    status = tgpuManagedAlloc(runtime_context, &memory, &address, size);
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    runtime_publish_allocation(allocation, memory, address, size, true);
    *pointer = (void *)address;
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuRuntimeManagedGetInfo(const void *pointer,
                                      TgpuManagedRequest *query)
{
    TgpuRuntimeAllocation *allocation;
    tgpuError_t status = ensure_context();

    if (status != tgpuSuccess || !pointer || !query) {
        return remember_error(status != tgpuSuccess
                            ? status : tgpuErrorInvalidValue);
    }
    allocation = find_allocation(pointer, 1, false);
    if (!allocation || !allocation->managed ||
        (u64)pointer != allocation->address) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuManagedQuery(runtime_context, allocation->memory, query);
    return remember_error(status);
}
tgpuError_t tgpuImportPreloaded(TgpuPreloadKind kind,
                                void **device_pointer, size_t *size)
{
    TgpuRuntimeAllocation *slot = NULL;
    TgpuMemory memory;
    u64 address;
    u64 imported_size;
    tgpuError_t status;
    if (!device_pointer || !size ||
        (kind != TGPU_PRELOAD_WEIGHTS && kind != TGPU_PRELOAD_SINCOS)) {
        return remember_error(tgpuErrorInvalidValue);
    }
    *device_pointer = NULL;
    *size = 0;
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    slot = runtime_free_allocation_slot();
    if (!slot) {
        return remember_error(tgpuErrorMemoryAllocation);
    }
    status = tgpuPreloadImport(runtime_context, kind, &memory,
                               &address, &imported_size);
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    runtime_publish_allocation(slot, memory, address, imported_size, false);
    *device_pointer = (void *)address;
    *size = imported_size;
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuRuntimeFree(void *device_pointer)
{
    TgpuRuntimeAllocation *allocation;
    tgpuError_t status;
    if (!device_pointer || ensure_context() != tgpuSuccess) {
        return remember_error(tgpuErrorInvalidValue);
    }
    allocation = find_allocation(device_pointer, 0, true);
    if (!allocation) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuFree(runtime_context, allocation->memory);
    if (status == tgpuSuccess) {
        memset(allocation, 0, sizeof(*allocation));
    }
    return remember_error(status);
}
static tgpuError_t runtime_malloc_async(void **device_pointer, size_t size,
                                        tgpuMemPool_t pool,
                                        tgpuStream_t stream)
{
    TgpuRuntimeAllocation *slot;
    TgpuMemory memory = 0;
    u64 address = 0;
    tgpuError_t status;

    if (!device_pointer) {
        return remember_error(tgpuErrorInvalidValue);
    }
    *device_pointer = NULL;
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (runtime_capture.active) {
        capture_invalidate(tgpuErrorNotSupported);
        return remember_error(tgpuErrorNotSupported);
    }
    if (!size) {
        status = tgpuMemoryAllocAsync(runtime_context, &memory, &address,
                                      size, stream, pool);
        return remember_error(status);
    }
    slot = runtime_free_allocation_slot();
    if (!slot) {
        return remember_error(tgpuErrorMemoryAllocation);
    }
    status = tgpuMemoryAllocAsync(runtime_context, &memory, &address,
                                  size, stream, pool);
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    runtime_publish_allocation(slot, memory, address, size, false);
    *device_pointer = (void *)address;
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuRuntimeMallocAsync(void **device_pointer, size_t size,
                                   tgpuStream_t stream)
{
    return runtime_malloc_async(device_pointer, size, 0, stream);
}
tgpuError_t tgpuRuntimeMallocFromPoolAsync(void **device_pointer,
                                           size_t size,
                                           tgpuMemPool_t pool,
                                           tgpuStream_t stream)
{
    if (device_pointer) {
        *device_pointer = NULL;
    }
    if (!pool) {
        return remember_error(tgpuErrorInvalidValue);
    }
    return runtime_malloc_async(device_pointer, size, pool, stream);
}
tgpuError_t tgpuRuntimeFreeAsync(void *device_pointer,
                                 tgpuStream_t stream)
{
    TgpuRuntimeAllocation *allocation;
    tgpuError_t status;

    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (runtime_capture.active) {
        capture_invalidate(tgpuErrorNotSupported);
        return remember_error(tgpuErrorNotSupported);
    }
    if (!device_pointer) {
        status = tgpuMemoryFreeAsync(runtime_context, 0, 0, stream);
        return remember_error(status);
    }
    allocation = find_allocation(device_pointer, 0, true);
    if (!allocation) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuMemoryFreeAsync(runtime_context, allocation->memory,
                                 allocation->address, stream);
    if (status == tgpuSuccess) {
        memset(allocation, 0, sizeof(*allocation));
    }
    return remember_error(status);
}
tgpuError_t tgpuRuntimeMemPoolCreate(tgpuMemPool_t *pool,
                                     const tgpuMemPoolProps *properties)
{
    tgpuError_t status = ensure_context();

    if (!pool || !properties || properties->reserved[0] ||
        properties->reserved[1] || properties->reserved[2] ||
        properties->reserved[3] || status != tgpuSuccess) {
        return remember_error(status != tgpuSuccess
                            ? status : tgpuErrorInvalidValue);
    }
    status = tgpuMemPoolCreateRaw(runtime_context, pool,
                                  properties->allocType,
                                  properties->handleTypes,
                                  properties->location.type,
                                  properties->location.id);
    return remember_error(status);
}
tgpuError_t tgpuRuntimeMemPoolDestroy(tgpuMemPool_t pool)
{
    tgpuError_t status = ensure_context();

    if (!pool || status != tgpuSuccess) {
        return remember_error(status != tgpuSuccess
                            ? status : tgpuErrorInvalidValue);
    }
    return remember_error(tgpuMemPoolDestroyRaw(runtime_context, pool));
}
static bool runtime_pool_boolean_attribute(tgpuMemPoolAttr attribute)
{
    return attribute == tgpuMemPoolReuseFollowEventDependencies ||
           attribute == tgpuMemPoolReuseAllowOpportunistic ||
           attribute == tgpuMemPoolReuseAllowInternalDependencies;
}
static bool runtime_pool_u64_set_attribute(tgpuMemPoolAttr attribute)
{
    return attribute == tgpuMemPoolAttrReleaseThreshold ||
           attribute == tgpuMemPoolAttrReservedMemHigh ||
           attribute == tgpuMemPoolAttrUsedMemHigh;
}
static bool runtime_pool_u64_get_attribute(tgpuMemPoolAttr attribute)
{
    return runtime_pool_u64_set_attribute(attribute) ||
           attribute == tgpuMemPoolAttrReservedMemCurrent ||
           attribute == tgpuMemPoolAttrUsedMemCurrent;
}
tgpuError_t tgpuRuntimeMemPoolSetAttribute(tgpuMemPool_t pool,
                                           tgpuMemPoolAttr attribute,
                                           const void *value)
{
    u64 scalar;
    tgpuError_t status = ensure_context();

    if (!pool || !value || status != tgpuSuccess) {
        return remember_error(status != tgpuSuccess
                            ? status : tgpuErrorInvalidValue);
    }
    if (runtime_pool_boolean_attribute(attribute)) {
        scalar = (u64)*(const int *)value;
    } else if (runtime_pool_u64_set_attribute(attribute)) {
        scalar = *(const u64 *)value;
    } else {
        return remember_error(tgpuErrorInvalidValue);
    }
    return remember_error(tgpuMemPoolSetAttributeRaw(
        runtime_context, pool, (TgpuMemPoolAttribute)attribute, scalar));
}
tgpuError_t tgpuRuntimeMemPoolGetAttribute(tgpuMemPool_t pool,
                                           tgpuMemPoolAttr attribute,
                                           void *value)
{
    u64 scalar = 0;
    tgpuError_t status = ensure_context();

    if (!pool || !value || status != tgpuSuccess ||
        (!runtime_pool_boolean_attribute(attribute) &&
         !runtime_pool_u64_get_attribute(attribute))) {
        return remember_error(status != tgpuSuccess
                            ? status : tgpuErrorInvalidValue);
    }
    status = tgpuMemPoolGetAttributeRaw(
        runtime_context, pool, (TgpuMemPoolAttribute)attribute, &scalar);
    if (status == tgpuSuccess) {
        if (runtime_pool_boolean_attribute(attribute)) {
            *(int *)value = (int)scalar;
        } else {
            *(u64 *)value = scalar;
        }
    }
    return remember_error(status);
}
tgpuError_t tgpuRuntimeDeviceSetMemPool(int device, tgpuMemPool_t pool)
{
    TgpuContext context;
    tgpuError_t status = ensure_device_primary(device, &context);

    if (!pool || status != tgpuSuccess) {
        return remember_error(status != tgpuSuccess
                            ? status : tgpuErrorInvalidValue);
    }
    return remember_error(tgpuDeviceSetMemPoolRaw(context, device, pool));
}
tgpuError_t tgpuRuntimeDeviceGetMemPool(tgpuMemPool_t *pool, int device)
{
    TgpuContext context;
    tgpuError_t status = ensure_device_primary(device, &context);

    if (!pool || status != tgpuSuccess) {
        return remember_error(status != tgpuSuccess
                            ? status : tgpuErrorInvalidValue);
    }
    return remember_error(tgpuDeviceGetMemPoolRaw(context, device, pool));
}
tgpuError_t tgpuRuntimeDeviceGetDefaultMemPool(tgpuMemPool_t *pool,
                                               int device)
{
    TgpuContext context;
    tgpuError_t status = ensure_device_primary(device, &context);

    if (!pool || status != tgpuSuccess) {
        return remember_error(status != tgpuSuccess
                            ? status : tgpuErrorInvalidValue);
    }
    return remember_error(tgpuDeviceGetDefaultMemPoolRaw(
        context, device, pool));
}
tgpuError_t tgpuRuntimeMemcpy(void *destination, const void *source,
                              size_t size, tgpuMemcpyKind kind)
{
    TgpuRuntimeMemcpyEndpoints endpoints = { 0 };
    tgpuError_t status;
    if (!destination || !source || !size) {
        return remember_error(tgpuErrorInvalidValue);
    }
    if (kind == tgpuMemcpyHostToHost) {
        memcpy(destination, source, size);
        return remember_error(tgpuSuccess);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (runtime_resolve_memcpy_kind(destination, size, source, size,
                                    kind) == tgpuMemcpyDeviceToDevice) {
        TgpuRuntimeAllocation *target = find_allocation(
            destination, size, false);
        TgpuRuntimeAllocation *origin = find_allocation(
            source, size, false);

        if (!target || !origin || target->managed || origin->managed) {
            return remember_error(tgpuErrorInvalidValue);
        }
        status = tgpuMemcpyD2DAsync(runtime_context, target->memory,
                                     (u64)destination, origin->memory,
                                     (u64)source, size, TGPU_STREAM_DEFAULT);
        return remember_error(status == tgpuSuccess
            ? tgpuStreamSynchronize(runtime_context, TGPU_STREAM_DEFAULT)
            : status);
    }
    status = runtime_memcpy_endpoints(destination, size, source, size,
                                      kind, &endpoints);
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (endpoints.kind == tgpuMemcpyHostToHost) {
        memcpy(destination, source, size);
        return remember_error(tgpuSuccess);
    }
    status = tgpuMemcpy(runtime_context, endpoints.allocation->memory,
                        endpoints.memory_offset,
                        (void *)endpoints.host_pointer, size,
                        endpoints.kind == tgpuMemcpyHostToDevice
                            ? TGPU_MEMCPY_HOST_TO_DEVICE
                            : TGPU_MEMCPY_DEVICE_TO_HOST);
    return remember_error(status);
}
tgpuError_t tgpuRuntimeMemcpyAsync(void *destination, const void *source,
                                   size_t size, tgpuMemcpyKind kind,
                                   tgpuStream_t stream)
{
    TgpuRuntimeMemcpyEndpoints endpoints = { 0 };
    tgpuError_t status;
    if (!destination || !source || !size) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (runtime_resolve_memcpy_kind(destination, size, source, size,
                                    kind) == tgpuMemcpyDeviceToDevice) {
        TgpuRuntimeAllocation *target = find_allocation(
            destination, size, false);
        TgpuRuntimeAllocation *origin = find_allocation(
            source, size, false);

        if (runtime_capture.active && capture_find_stream(stream)) {
            capture_invalidate(tgpuErrorNotSupported);
            return remember_error(tgpuErrorNotSupported);
        }
        if (!target || !origin || target->managed || origin->managed) {
            return remember_error(tgpuErrorInvalidValue);
        }
        return remember_error(tgpuMemcpyD2DAsync(
            runtime_context, target->memory, (u64)destination,
            origin->memory, (u64)source, size, stream));
    }
    status = runtime_memcpy_endpoints(destination, size, source, size,
                                      kind, &endpoints);
    if (status != tgpuSuccess) {
        if (runtime_capture.active && capture_find_stream(stream)) {
            capture_invalidate(tgpuErrorNotSupported);
            return remember_error(tgpuErrorNotSupported);
        }
        return remember_error(status);
    }
    if (runtime_capture.active && capture_find_stream(stream)) {
        TgpuGraphNode node;
        int captured;
        if (endpoints.kind == tgpuMemcpyHostToHost ||
            !find_host_region(endpoints.host_pointer, size, false)) {
            capture_invalidate(tgpuErrorNotSupported);
            return remember_error(tgpuErrorNotSupported);
        }
        memset(&node, 0, sizeof(node));
        node.type = TGPU_GRAPH_NODE_MEMCPY;
        node.payload.memcpy.memory = endpoints.allocation->memory;
        node.payload.memcpy.kind = endpoints.kind == tgpuMemcpyHostToDevice
            ? TGPU_MEMCPY_HOST_TO_DEVICE : TGPU_MEMCPY_DEVICE_TO_HOST;
        node.payload.memcpy.memory_offset = endpoints.memory_offset;
        node.payload.memcpy.user_ptr = (u64)endpoints.host_pointer;
        node.payload.memcpy.size = size;
        captured = capture_append_node(stream, &node);
        return remember_error(captured == 1 ? tgpuSuccess : captured);
    }
    if (endpoints.kind == tgpuMemcpyHostToHost) {
        /* NVIDIA likewise defines H2H Async as host-synchronous.  Validate
         * the stream handle without requiring it to be idle. */
        status = tgpuStreamQuery(runtime_context, stream);
        if (status != tgpuSuccess && status != tgpuErrorNotReady) {
            return remember_error(status);
        }
        memcpy(destination, source, size);
        return remember_error(tgpuSuccess);
    }
    status = tgpuMemcpyAsync(
        runtime_context, endpoints.allocation->memory,
        endpoints.memory_offset, (void *)endpoints.host_pointer, size,
        endpoints.kind == tgpuMemcpyHostToDevice
            ? TGPU_MEMCPY_HOST_TO_DEVICE : TGPU_MEMCPY_DEVICE_TO_HOST,
        stream);
    return remember_error(status);
}
tgpuError_t tgpuRuntimeMemcpy2DAsync(void *destination,
                                     size_t destination_pitch,
                                     const void *source,
                                     size_t source_pitch,
                                     size_t width, size_t height,
                                     tgpuMemcpyKind kind,
                                     tgpuStream_t stream)
{
    TgpuRuntimeMemcpyEndpoints endpoints = { 0 };
    size_t destination_span;
    size_t source_span;
    tgpuError_t status;
    if (!destination || !source ||
        runtime_rectangle_span(destination_pitch, width, height,
                               &destination_span) != 0 ||
        runtime_rectangle_span(source_pitch, width, height,
                               &source_span) != 0) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    status = runtime_memcpy_endpoints(destination, destination_span,
                                      source, source_span, kind,
                                      &endpoints);
    if (status != tgpuSuccess) {
        if (runtime_capture.active && capture_find_stream(stream)) {
            capture_invalidate(tgpuErrorNotSupported);
            return remember_error(tgpuErrorNotSupported);
        }
        return remember_error(status);
    }
    if (runtime_capture.active && capture_find_stream(stream)) {
        capture_invalidate(tgpuErrorNotSupported);
        return remember_error(tgpuErrorNotSupported);
    }
    if (endpoints.kind == tgpuMemcpyHostToHost) {
        status = tgpuStreamQuery(runtime_context, stream);
        if (status != tgpuSuccess && status != tgpuErrorNotReady) {
            return remember_error(status);
        }
        for (size_t row = 0; row < height; row++) {
            memcpy((u8 *)destination + row * destination_pitch,
                   (const u8 *)source + row * source_pitch, width);
        }
        return remember_error(tgpuSuccess);
    }
    status = tgpuMemcpy2DAsync(
        runtime_context, endpoints.allocation->memory,
        endpoints.memory_offset,
        endpoints.kind == tgpuMemcpyHostToDevice
            ? destination_pitch : source_pitch,
        (void *)endpoints.host_pointer,
        endpoints.kind == tgpuMemcpyHostToDevice
            ? source_pitch : destination_pitch,
        width, height,
        endpoints.kind == tgpuMemcpyHostToDevice
            ? TGPU_MEMCPY_HOST_TO_DEVICE : TGPU_MEMCPY_DEVICE_TO_HOST,
        stream);
    return remember_error(status);
}
tgpuError_t tgpuRuntimeMallocHost(void **pointer, size_t size)
{
    TgpuRuntimeHostRegion *slot = NULL;
    TgpuHostMemory host_memory;
    tgpuError_t status;
    if (!pointer || !size) {
        return remember_error(tgpuErrorInvalidValue);
    }
    *pointer = NULL;
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    slot = runtime_free_host_region_slot();
    if (!slot) {
        return remember_error(tgpuErrorMemoryAllocation);
    }
    status = tgpuHostAlloc(runtime_context, &host_memory,
                           pointer, size, 0);
    if (status != tgpuSuccess) {
        *pointer = NULL;
        return remember_error(status);
    }
    runtime_publish_host_region(slot, host_memory, *pointer, size, true);
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuRuntimeFreeHost(void *pointer)
{
    TgpuRuntimeHostRegion *region;
    tgpuError_t status;
    if (!pointer) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    region = find_host_region(pointer, 0, true);
    if (!region || !region->allocated) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuHostFree(runtime_context, region->host_memory, pointer);
    if (status == tgpuSuccess) {
        memset(region, 0, sizeof(*region));
    }
    return remember_error(status);
}
tgpuError_t tgpuRuntimeHostRegister(void *pointer, size_t size, u32 flags)
{
    TgpuRuntimeHostRegion *slot = NULL;
    TgpuHostMemory host_memory;
    tgpuError_t status;
    if (!pointer || !size || flags != tgpuHostRegisterDefault) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (find_host_region(pointer, size, false)) {
        return remember_error(tgpuErrorResourceBusy);
    }
    if (find_allocation(pointer, size, false)) {
        return remember_error(tgpuErrorNotSupported);
    }
    slot = runtime_free_host_region_slot();
    if (!slot) {
        return remember_error(tgpuErrorMemoryAllocation);
    }
    status = tgpuHostRegister(runtime_context, &host_memory,
                              pointer, size, flags);
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    runtime_publish_host_region(slot, host_memory, pointer, size, false);
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuRuntimeHostUnregister(void *pointer)
{
    TgpuRuntimeHostRegion *region;
    tgpuError_t status;
    if (!pointer) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    region = find_host_region(pointer, 0, true);
    if (!region || region->allocated) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuHostUnregister(runtime_context, region->host_memory,
                                pointer);
    if (status == tgpuSuccess) {
        memset(region, 0, sizeof(*region));
    }
    return remember_error(status);
}
#define RUNTIME_FORWARD(name, declaration, call) \
tgpuError_t name declaration \
{ \
    tgpuError_t status = ensure_context(); \
    return remember_error(status == tgpuSuccess ? (call) : status); \
}
RUNTIME_FORWARD(tgpuRuntimeStreamCreate, (tgpuStream_t *stream),
                tgpuStreamCreate(runtime_context, stream))
RUNTIME_FORWARD(tgpuRuntimeStreamCreateWithFlags,
                (tgpuStream_t *stream, u32 flags),
                tgpuStreamCreateWithFlags(runtime_context, stream, flags))
RUNTIME_FORWARD(tgpuRuntimeStreamCreateWithPriority,
                (tgpuStream_t *stream, u32 flags, int priority),
                tgpuStreamCreateWithPriority(runtime_context, stream,
                                             flags, priority))
RUNTIME_FORWARD(tgpuRuntimeStreamDestroy, (tgpuStream_t stream),
                tgpuStreamDestroy(runtime_context, stream))
RUNTIME_FORWARD(tgpuRuntimeStreamQuery, (tgpuStream_t stream),
                tgpuStreamQuery(runtime_context, stream))
RUNTIME_FORWARD(tgpuRuntimeStreamSynchronize, (tgpuStream_t stream),
                tgpuStreamSynchronize(runtime_context, stream))
RUNTIME_FORWARD(tgpuRuntimeStreamGetFlags,
                (tgpuStream_t stream, u32 *flags),
                tgpuStreamGetFlags(runtime_context, stream, flags))
RUNTIME_FORWARD(tgpuRuntimeStreamGetPriority,
                (tgpuStream_t stream, int *priority),
                tgpuStreamGetPriority(runtime_context, stream, priority))
tgpuError_t tgpuDeviceGetStreamPriorityRange(int *least_priority,
                                             int *greatest_priority)
{
    tgpuError_t status = ensure_context();
    if (status == tgpuSuccess) {
        status = tgpuStreamGetPriorityRange(runtime_context,
                                            least_priority,
                                            greatest_priority);
    }
    return remember_error(status);
}
tgpuError_t tgpuRuntimeStreamWaitEvent(tgpuStream_t stream,
                                       tgpuEvent_t event, u32 flags)
{
    tgpuError_t status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (runtime_capture.active) {
        TgpuRuntimeCaptureEvent *captured = capture_find_event(event);
        TgpuRuntimeCaptureStream *target = capture_find_stream(stream);
        if (flags || (!captured && target)) {
            capture_invalidate(tgpuErrorInvalidValue);
            return remember_error(tgpuErrorInvalidValue);
        }
        if (captured) {
            target = capture_add_stream(stream);
            if (!target) {
                capture_invalidate(tgpuErrorResourceBusy);
                return remember_error(tgpuErrorResourceBusy);
            }
            runtime_nodes_or(&target->pending_dependencies,
                             &captured->dependencies);
            return remember_error(tgpuSuccess);
        }
    }
    status = tgpuStreamWaitEvent(runtime_context, stream, event, flags);
    return remember_error(status);
}
tgpuError_t tgpuRuntimeStreamBeginCapture(tgpuStream_t stream,
                                          tgpuStreamCaptureMode mode)
{
    tgpuError_t status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (runtime_capture.active || stream == tgpuStreamDefault ||
        (mode != tgpuStreamCaptureModeGlobal &&
         mode != tgpuStreamCaptureModeThreadLocal &&
         mode != tgpuStreamCaptureModeRelaxed)) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuStreamQuery(runtime_context, stream);
    if (status != tgpuSuccess && status != tgpuErrorNotReady) {
        return remember_error(status);
    }
    memset(&runtime_capture, 0, sizeof(runtime_capture));
    runtime_capture.active = true;
    runtime_capture.origin_stream = stream;
    runtime_capture.error = tgpuSuccess;
    if (!capture_add_stream(stream)) {
        memset(&runtime_capture, 0, sizeof(runtime_capture));
        return remember_error(tgpuErrorResourceBusy);
    }
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuRuntimeStreamEndCapture(tgpuStream_t stream,
                                        tgpuGraph_t *graph)
{
    TgpuRuntimeCaptureStream *origin;
    TgpuRuntimeGraph *slot = NULL;
    TgpuRuntimeNodeSet ancestors;
    tgpuError_t status = tgpuSuccess;
    if (!graph || !runtime_capture.active ||
        stream != runtime_capture.origin_stream) {
        return remember_error(tgpuErrorInvalidValue);
    }
    *graph = 0;
    origin = capture_find_stream(stream);
    if (runtime_capture.invalidated) {
        status = runtime_capture.error;
    } else if (!origin || !origin->has_last || !runtime_capture.node_count) {
        status = tgpuErrorInvalidValue;
    } else {
        capture_ancestor_set(origin->last_node, &ancestors);
        for (u32 index = 0;
             index < TGPU_RUNTIME_CAPTURE_STREAMS; index++) {
            TgpuRuntimeCaptureStream *state =
                &runtime_capture.streams[index];
            if (state->active && state->stream != stream &&
                state->has_last &&
                !runtime_nodes_has(&ancestors, state->last_node)) {
                status = tgpuErrorInvalidValue;
                break;
            }
        }
    }
    if (status == tgpuSuccess) {
        for (u32 index = 0; index < TGPU_RUNTIME_MAX_GRAPHS; index++) {
            if (!runtime_graphs[index].active) {
                slot = &runtime_graphs[index];
                slot->generation = runtime_next_generation();
                slot->context = runtime_context;
                slot->active = true;
                slot->node_count = runtime_capture.node_count;
                memcpy(slot->nodes, runtime_capture.nodes,
                       slot->node_count * sizeof(slot->nodes[0]));
                *graph = runtime_graph_handle(index, slot->generation);
                break;
            }
        }
        if (!slot) {
            status = tgpuErrorMemoryAllocation;
        }
    }
    memset(&runtime_capture, 0, sizeof(runtime_capture));
    return remember_error(status);
}
RUNTIME_FORWARD(tgpuRuntimeEventCreate, (tgpuEvent_t *event),
                tgpuEventCreate(runtime_context, event))
RUNTIME_FORWARD(tgpuRuntimeEventCreateWithFlags,
                (tgpuEvent_t *event, u32 flags),
                tgpuEventCreateWithFlags(runtime_context, event, flags))
RUNTIME_FORWARD(tgpuRuntimeEventDestroy, (tgpuEvent_t event),
                tgpuEventDestroy(runtime_context, event))
tgpuError_t tgpuRuntimeEventRecord(tgpuEvent_t event,
                                   tgpuStream_t stream)
{
    tgpuError_t status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (runtime_capture.active && capture_find_stream(stream)) {
        TgpuRuntimeCaptureStream *source = capture_find_stream(stream);
        TgpuRuntimeCaptureEvent *captured = capture_find_event(event);
        TgpuGraphNode node;
        int node_status;
        if (!captured) {
            for (u32 index = 0;
                 index < TGPU_RUNTIME_CAPTURE_EVENTS; index++) {
                if (!runtime_capture.events[index].active) {
                    captured = &runtime_capture.events[index];
                    break;
                }
            }
        }
        if (!captured) {
            capture_invalidate(tgpuErrorResourceBusy);
            return remember_error(tgpuErrorResourceBusy);
        }
        memset(&node, 0, sizeof(node));
        node.type = TGPU_GRAPH_NODE_EVENT_RECORD;
        node.payload.event.event = event;
        node_status = capture_append_node(stream, &node);
        if (node_status != 1) {
            return remember_error(node_status);
        }
        source = capture_find_stream(stream);
        captured->active = true;
        captured->event = event;
        memset(&captured->dependencies, 0,
               sizeof(captured->dependencies));
        runtime_nodes_set(&captured->dependencies, source->last_node);
        return remember_error(tgpuSuccess);
    }
    status = tgpuEventRecord(runtime_context, event, stream);
    return remember_error(status);
}
RUNTIME_FORWARD(tgpuRuntimeEventQuery, (tgpuEvent_t event),
                tgpuEventQuery(runtime_context, event))
RUNTIME_FORWARD(tgpuRuntimeEventSynchronize, (tgpuEvent_t event),
                tgpuEventSynchronize(runtime_context, event))
/* Convert nanoseconds/1,000,000 to a positive IEEE-754 binary32 value using
 * integer arithmetic.  RVOS user programs use an RV64IMAC soft-float ABI and
 * are linked without libgcc, so emitting an ordinary float division here
 * would introduce an unavailable compiler-runtime helper. */
static u32 event_milliseconds_bits(u64 nanoseconds)
{
    const u64 divisor = 1000000ULL;
    u64 significand;
    int exponent;
    if (!nanoseconds) {
        return 0;
    }
    if (nanoseconds >= divisor) {
        u64 whole = nanoseconds / divisor;
        exponent = 0;
        while (whole >>= 1) {
            exponent++;
        }
    } else {
        u64 scaled = nanoseconds;
        exponent = 0;
        do {
            scaled <<= 1;
            exponent--;
        } while (scaled < divisor);
    }
    if (exponent >= 23) {
        u64 rounding_divisor = divisor << (exponent - 23);
        u64 remainder;
        significand = nanoseconds / rounding_divisor;
        remainder = nanoseconds % rounding_divisor;
        if (remainder > rounding_divisor / 2 ||
            (remainder == rounding_divisor / 2 &&
             (significand & 1))) {
            significand++;
        }
    } else {
        u32 shift = (u32)(23 - exponent);
        u64 numerator = nanoseconds << shift;
        u64 remainder;
        significand = numerator / divisor;
        remainder = numerator % divisor;
        if (remainder > divisor / 2 ||
            (remainder == divisor / 2 && (significand & 1))) {
            significand++;
        }
    }
    if (significand >= (1ULL << 24)) {
        significand >>= 1;
        exponent++;
    }
    return (u32)(exponent + 127) << 23 |
           ((u32)significand & 0x7fffffU);
}
tgpuError_t tgpuRuntimeEventElapsedTime(float *milliseconds,
                                        tgpuEvent_t start,
                                        tgpuEvent_t stop)
{
    u64 elapsed_ns;
    u32 bits;
    tgpuError_t status;
    if (!milliseconds) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = ensure_context();
    if (status == tgpuSuccess) {
        status = tgpuEventElapsedTimeNs(runtime_context, &elapsed_ns,
                                        start, stop);
    }
    if (status == tgpuSuccess) {
        bits = event_milliseconds_bits(elapsed_ns);
        memcpy(milliseconds, &bits, sizeof(bits));
    }
    return remember_error(status);
}
tgpuError_t tgpuRuntimeGraphInstantiate(tgpuGraphExec_t *graph_exec,
                                        tgpuGraph_t graph)
{
    TgpuRuntimeGraph *source;
    TgpuRuntimeGraphExec *destination = NULL;
    TgpuRuntimeNodeSet remaining;
    TgpuRuntimeNodeSet valid;
    u32 ordered_count = 0;
    if (!graph_exec) {
        return remember_error(tgpuErrorInvalidValue);
    }
    *graph_exec = 0;
    runtime_initialize();
    source = runtime_get_graph(graph);
    if (!source || !source->node_count ||
        source->node_count > TGPU_GRAPH_MAX_NODES) {
        return remember_error(tgpuErrorInvalidValue);
    }
    for (u32 index = 0; index < TGPU_RUNTIME_MAX_GRAPH_EXECS; index++) {
        if (!runtime_graph_execs[index].active) {
            destination = &runtime_graph_execs[index];
            destination->generation = runtime_next_generation();
            destination->context = runtime_context;
            break;
        }
    }
    if (!destination) {
        return remember_error(tgpuErrorMemoryAllocation);
    }
    remaining = runtime_node_mask(source->node_count);
    valid = remaining;
    while (!runtime_nodes_empty(&remaining)) {
        bool progress = false;
        for (u32 index = 0; index < source->node_count; index++) {
            const TgpuRuntimeNodeSet *dependencies =
                &source->nodes[index].dependencies;
            if (!runtime_nodes_has(&remaining, index)) {
                continue;
            }
            for (u32 word = 0; word < TGPU_RUNTIME_NODE_WORDS; word++) {
                if (dependencies->words[word] & ~valid.words[word]) {
                    return remember_error(tgpuErrorInvalidValue);
                }
            }
            if (runtime_nodes_intersect(dependencies, &remaining)) {
                continue;
            }
            runtime_instantiate_nodes[ordered_count++] =
                source->nodes[index].node;
            runtime_nodes_clear(&remaining, index);
            progress = true;
        }
        if (!progress) {
            return remember_error(tgpuErrorInvalidValue);
        }
    }
    tgpuError_t instantiate_status = tgpuGraphInstantiateNodes(
        runtime_context, runtime_instantiate_nodes, ordered_count,
        &destination->kmd_exec);
    if (instantiate_status != tgpuSuccess) {
        destination->kmd_exec = 0;
        return remember_error(instantiate_status);
    }
    destination->active = true;
    *graph_exec = runtime_graph_handle(
        (u32)(destination - runtime_graph_execs),
        destination->generation);
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuRuntimeGraphLaunch(tgpuGraphExec_t graph_exec,
                                   tgpuStream_t stream)
{
    TgpuRuntimeGraphExec *executable;
    tgpuError_t status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    if (runtime_capture.active && capture_find_stream(stream)) {
        capture_invalidate(tgpuErrorNotSupported);
        return remember_error(tgpuErrorNotSupported);
    }
    executable = runtime_get_graph_exec(graph_exec);
    if (!executable) {
        return remember_error(tgpuErrorInvalidValue);
    }
    status = tgpuGraphLaunchExecutable(runtime_context, stream,
                                       executable->kmd_exec);
    return remember_error(status);
}
tgpuError_t tgpuRuntimeGraphDestroy(tgpuGraph_t graph)
{
    TgpuRuntimeGraph *object;
    runtime_initialize();
    object = runtime_get_graph(graph);
    if (!object) {
        return remember_error(tgpuErrorInvalidValue);
    }
    object->active = false;
    object->node_count = 0;
    memset(object->nodes, 0, sizeof(object->nodes));
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuRuntimeGraphExecDestroy(tgpuGraphExec_t graph_exec)
{
    TgpuRuntimeGraphExec *object;
    runtime_initialize();
    object = runtime_get_graph_exec(graph_exec);
    if (!object) {
        return remember_error(tgpuErrorInvalidValue);
    }
    tgpuError_t status = tgpuGraphDestroyExecutable(
        runtime_context, object->kmd_exec);
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    object->active = false;
    object->kmd_exec = 0;
    return remember_error(tgpuSuccess);
}
tgpuError_t tgpuLaunchKernelById(u32 kernel_id,
                                 const void *device_arguments,
                                 tgpuDim3 grid_dimension,
                                 tgpuDim3 block_dimension,
                                 size_t shared_memory,
                                 tgpuStream_t stream)
{
    TgpuRuntimeAllocation *allocation;
    u32 grid[3] = {
        grid_dimension.x, grid_dimension.y, grid_dimension.z,
    };
    u32 block[3] = {
        block_dimension.x, block_dimension.y, block_dimension.z,
    };
    u64 offset;
    tgpuError_t status = ensure_context();
    if (status != tgpuSuccess) {
        return remember_error(status);
    }
    allocation = find_allocation(device_arguments, sizeof(u32), false);
    if (!allocation || shared_memory > ~(u32)0) {
        return remember_error(tgpuErrorInvalidValue);
    }
    if ((shared_memory & GPGPU_FAST_KERNEL_MASK) ==
            GPGPU_FAST_KERNEL_MAGIC && runtime_has_managed_allocation()) {
        return remember_error(tgpuErrorNotSupported);
    }
    offset = (u64)device_arguments - allocation->address;
    if (runtime_capture.active && capture_find_stream(stream)) {
        TgpuGraphNode node;
        int captured;
        memset(&node, 0, sizeof(node));
        node.type = TGPU_GRAPH_NODE_KERNEL;
        node.payload.kernel.kernel_id = kernel_id;
        node.payload.kernel.args_memory = allocation->memory;
        node.payload.kernel.args_offset = offset;
        node.payload.kernel.grid[0] = grid_dimension.x;
        node.payload.kernel.grid[1] = grid_dimension.y;
        node.payload.kernel.grid[2] = grid_dimension.z;
        node.payload.kernel.block[0] = block_dimension.x;
        node.payload.kernel.block[1] = block_dimension.y;
        node.payload.kernel.block[2] = block_dimension.z;
        node.payload.kernel.shared_memory = (u32)shared_memory;
        captured = capture_append_node(stream, &node);
        return remember_error(captured == 1 ? tgpuSuccess : captured);
    }
    status = tgpuLaunchKernel(runtime_context, stream, kernel_id,
                              allocation->memory, offset,
                              grid, block, (u32)shared_memory);
    return remember_error(status);
}
const char *tgpuGetErrorName(tgpuError_t error)
{
    runtime_initialize();
    switch (error) {
    case tgpuSuccess: return "tgpuSuccess";
    case tgpuErrorInvalidValue: return "tgpuErrorInvalidValue";
    case tgpuErrorResourceBusy: return "tgpuErrorResourceBusy";
    case tgpuErrorLaunchTimeout: return "tgpuErrorLaunchTimeout";
    case tgpuErrorStale: return "tgpuErrorStale";
    case tgpuErrorMemoryAllocation: return "tgpuErrorMemoryAllocation";
    case tgpuErrorLaunchFailure: return "tgpuErrorLaunchFailure";
    case tgpuErrorNotSupported: return "tgpuErrorNotSupported";
    case tgpuErrorNotReady: return "tgpuErrorNotReady";
    default: return "tgpuErrorUnknown";
    }
}
const char *tgpuGetErrorString(tgpuError_t error)
{
    runtime_initialize();
    switch (error) {
    case tgpuSuccess: return "operation completed successfully";
    case tgpuErrorInvalidValue: return "invalid value, pointer or handle";
    case tgpuErrorResourceBusy: return "resource is busy";
    case tgpuErrorLaunchTimeout: return "GPU work timed out";
    case tgpuErrorStale: return "fence or handle belongs to an old reset generation";
    case tgpuErrorMemoryAllocation: return "GPU memory allocation failed";
    case tgpuErrorLaunchFailure: return "asynchronous GPU execution failed";
    case tgpuErrorNotSupported: return "operation is not supported";
    case tgpuErrorNotReady: return "asynchronous work is not complete";
    default: return "unrecognized tgpu error";
    }
}
tgpuError_t tgpuGetLastError(void)
{
    runtime_initialize();
    tgpuError_t error = runtime_last_error;
    runtime_last_error = tgpuSuccess;
    return error;
}
tgpuError_t tgpuPeekAtLastError(void)
{
    runtime_initialize();
    return runtime_last_error;
}
