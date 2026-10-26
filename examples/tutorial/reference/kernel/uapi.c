#include "uapi.h"
#include "usercopy.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_13
#include "context.h"
#endif
#if TU_HAS_UNIT_14
#include "bo.h"
#endif
#if TU_HAS_UNIT_15
#include "gpuva.h"
#endif
#if TU_HAS_UNIT_16
#include "gpu_vm.h"
#endif
#if TU_HAS_UNIT_26
#include "fence.h"
#endif
#if TU_HAS_UNIT_28
#include "primary.h"
#endif
#if TU_HAS_UNIT_29
#include "module.h"
#endif
#if TU_HAS_UNIT_18
#include "stream.h"
#endif
#if TU_HAS_UNIT_31
#include "event.h"
#endif
#if TU_HAS_UNIT_33
#include "pin.h"
#endif
#if TU_HAS_UNIT_17
#include "pool.h"
#endif
#if TU_HAS_UNIT_38
#include "graph.h"
#endif

static bool tu_header_valid(const TuUapiHeader *header, u32 exact)
{
    return header->version == TU_UAPI_VERSION &&
           header->size == exact &&
           !header->reserved[0] && !header->reserved[1];
}

#if TU_HAS_UNIT_30
static TuS64 tu_capture_error(TuTask *task, int status)
{
#if TU_HAS_UNIT_38
    return tu_graph_capturing(task) ?
           tu_graph_invalidate(task, status) : status;
#else
    (void)task;
    return status;
#endif
}
#endif

#if TU_HAS_UNIT_38
static TuS64 tu_graph_request(TuTask *task, u64 operation, u64 address,
                              u64 bytes)
{
    TuGraphBegin begin;
    TuGraphEnd end;
    TuGraphHandle graph;
    TuGraphInstantiate instantiate;
    TuGraphLaunch launch;
    TuGraphExecUpdate update;
    TuGraphExecDestroy destroy;
    u64 handle;
    int status;

    if (operation == TU_UAPI_GRAPH_BEGIN) {
        if (bytes != sizeof(begin) ||
            tu_copy_from_user(&task->user_table, &begin, address,
                              sizeof(begin)) != 0)
            return tu_capture_error(task, bytes == sizeof(begin) ?
                                     TU_UAPI_FAULT : TU_UAPI_INVALID);
        if (!tu_header_valid(&begin.header, sizeof(begin)) ||
            begin.flags || begin.reserved)
            return tu_capture_error(task, TU_UAPI_INVALID);
        return tu_graph_begin(task, begin.context, begin.stream);
    }
    if (operation == TU_UAPI_GRAPH_END) {
        if (bytes != sizeof(end) ||
            tu_copy_from_user(&task->user_table, &end, address,
                              sizeof(end)) != 0)
            return tu_capture_error(task, bytes == sizeof(end) ?
                                     TU_UAPI_FAULT : TU_UAPI_INVALID);
        if (!tu_header_valid(&end.header, sizeof(end)) || end.graph)
            return tu_capture_error(task, TU_UAPI_INVALID);
        if (tu_user_access(&task->user_table, address, sizeof(end),
                           PTE_W) != 0)
            return tu_capture_error(task, TU_UAPI_FAULT);
        status = tu_graph_end(task, end.stream, &handle);
        if (status != TU_UAPI_OK)
            return status;
        end.graph = handle;
        if (tu_copy_to_user(&task->user_table, address, &end,
                            sizeof(end)) != 0) {
            (void)tu_graph_destroy(task, handle);
            return TU_UAPI_FAULT;
        }
        return TU_UAPI_OK;
    }
    if (operation == TU_UAPI_GRAPH_DESTROY) {
        if (bytes != sizeof(graph) ||
            tu_copy_from_user(&task->user_table, &graph, address,
                              sizeof(graph)) != 0)
            return bytes == sizeof(graph) ? TU_UAPI_FAULT : TU_UAPI_INVALID;
        return tu_header_valid(&graph.header, sizeof(graph)) ?
               tu_graph_destroy(task, graph.graph) : TU_UAPI_INVALID;
    }
    if (operation == TU_UAPI_GRAPH_INSTANTIATE) {
        if (bytes != sizeof(instantiate) ||
            tu_copy_from_user(&task->user_table, &instantiate, address,
                              sizeof(instantiate)) != 0)
            return bytes == sizeof(instantiate) ? TU_UAPI_FAULT :
                                                   TU_UAPI_INVALID;
        if (!tu_header_valid(&instantiate.header, sizeof(instantiate)) ||
            instantiate.exec)
            return TU_UAPI_INVALID;
        if (tu_user_access(&task->user_table, address,
                           sizeof(instantiate), PTE_W) != 0)
            return TU_UAPI_FAULT;
        status = tu_graph_instantiate(task, instantiate.graph, &handle);
        if (status != TU_UAPI_OK)
            return status;
        instantiate.exec = handle;
        if (tu_copy_to_user(&task->user_table, address, &instantiate,
                            sizeof(instantiate)) != 0) {
            (void)tu_graph_exec_destroy(task, handle);
            return TU_UAPI_FAULT;
        }
        return TU_UAPI_OK;
    }
    if (operation == TU_UAPI_GRAPH_LAUNCH) {
        if (bytes != sizeof(launch) ||
            tu_copy_from_user(&task->user_table, &launch, address,
                              sizeof(launch)) != 0)
            return bytes == sizeof(launch) ? TU_UAPI_FAULT : TU_UAPI_INVALID;
        return tu_header_valid(&launch.header, sizeof(launch)) ?
               tu_graph_launch(task, launch.exec, launch.stream) :
               TU_UAPI_INVALID;
    }
#if TU_HAS_UNIT_60
    if (operation == TU_UAPI_GRAPH_LAUNCH_EXIT_TEST) {
        if (bytes != sizeof(launch) ||
            tu_copy_from_user(&task->user_table, &launch, address,
                              sizeof(launch)) != 0)
            return bytes == sizeof(launch) ? TU_UAPI_FAULT : TU_UAPI_INVALID;
        if (!tu_header_valid(&launch.header, sizeof(launch)))
            return TU_UAPI_INVALID;
        status = tu_graph_launch(task, launch.exec, launch.stream);
        if (status != TU_UAPI_OK)
            return status;
        /* The scheduler cancels this real queued Graph before progressing
         * another Stream; this test-only exit boundary avoids a timing race. */
        tu_task_exit(0);
    }
#endif
    if (operation == TU_UAPI_GRAPH_EXEC_UPDATE) {
        if (bytes != sizeof(update) ||
            tu_copy_from_user(&task->user_table, &update, address,
                              sizeof(update)) != 0)
            return bytes == sizeof(update) ? TU_UAPI_FAULT : TU_UAPI_INVALID;
        return tu_header_valid(&update.header, sizeof(update)) ?
               tu_graph_exec_update(task, update.exec, update.graph) :
               TU_UAPI_INVALID;
    }
    if (operation == TU_UAPI_GRAPH_EXEC_DESTROY) {
        if (bytes != sizeof(destroy) ||
            tu_copy_from_user(&task->user_table, &destroy, address,
                              sizeof(destroy)) != 0)
            return bytes == sizeof(destroy) ? TU_UAPI_FAULT : TU_UAPI_INVALID;
        return tu_header_valid(&destroy.header, sizeof(destroy)) ?
               tu_graph_exec_destroy(task, destroy.exec) :
               TU_UAPI_INVALID;
    }
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

#if TU_HAS_UNIT_29
/* A syscall cannot reschedule this hart; the bounded copy precedes mutation. */
static u8 tu_module_image_copy[TU_MODULE_IMAGE_MAX];
static u8 tu_module_params_copy[TU_MODULE_PARAMS_MAX];

static TuS64 tu_module_load_request(TuTask *task, u64 address)
{
    TuModuleLoad request;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.reserved || request.module || !request.image_bytes ||
        request.image_bytes > TU_MODULE_IMAGE_MAX ||
        (request.image_bytes & 3U) ||
        (request.entry_offset & 3U) ||
        request.entry_offset >= request.image_bytes ||
        request.param_bytes > TU_MODULE_PARAMS_MAX)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0 ||
        tu_user_access(&task->user_table, request.image_uva,
                       request.image_bytes, PTE_R) != 0)
        return TU_UAPI_FAULT;
    if (tu_copy_from_user(&task->user_table, tu_module_image_copy,
                          request.image_uva, request.image_bytes) != 0)
        return TU_UAPI_FAULT;
    status = tu_module_load(task, request.context, tu_module_image_copy,
                            request.image_bytes, request.param_bytes,
                            request.entry_offset, &handle);
    if (status != TU_UAPI_OK)
        return status;
    request.module = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        if (tu_module_unload(task, handle) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION; /* The owner cleanup retains it. */
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}

static TuS64 tu_module_unload_request(TuTask *task, u64 address)
{
    TuModuleUnload request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_module_unload(task, request.module);
}

static TuS64 tu_function_get_request(TuTask *task, u64 address)
{
    TuFunctionGet request;
    u64 function;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.function)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_module_function_get(task, request.module, request.name,
                                    &function);
    if (status != TU_UAPI_OK)
        return status;
    request.function = function;
    return tu_copy_to_user(&task->user_table, address, &request,
                           sizeof(request)) == 0 ? TU_UAPI_OK :
                                                  TU_UAPI_FAULT;
}

static TuS64 tu_launch_sync_request(TuTask *task, u64 address)
{
    TuLaunchSync request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.param_bytes > TU_MODULE_PARAMS_MAX ||
        !request.grid || request.grid > 16U || request.block < 32U ||
        request.block > 128U || (request.block & 31U) ||
        request.shared_bytes > 4096U)
        return TU_UAPI_INVALID;
    if (request.param_bytes &&
        (tu_user_access(&task->user_table, request.params_uva,
                        request.param_bytes, PTE_R) != 0 ||
         tu_copy_from_user(&task->user_table, tu_module_params_copy,
                            request.params_uva, request.param_bytes) != 0))
        return TU_UAPI_FAULT;
    return tu_module_launch_sync(task, request.context, request.function,
                                  tu_module_params_copy, request.param_bytes,
                                  request.grid, request.block,
                                  request.shared_bytes);
}
#endif

#if TU_HAS_UNIT_18
static TuS64 tu_stream_create_request(TuTask *task, u64 address)
{
    TuStreamCreate request;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.reserved || request.stream)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_stream_create(task, request.context, &handle);
    if (status != TU_UAPI_OK)
        return status;
    request.stream = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        if (tu_stream_destroy(task, handle) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}

static TuS64 tu_stream_handle_request(TuTask *task, u64 address,
                                       u64 operation)
{
    TuStreamHandle request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    if (operation == TU_UAPI_STREAM_DESTROY)
        return tu_stream_destroy(task, request.stream);
    if (operation == TU_UAPI_STREAM_QUERY)
        return tu_stream_query(task, request.stream);
#if TU_HAS_UNIT_32
    if (operation == TU_UAPI_STREAM_CANCEL_QUEUED)
        return tu_stream_cancel_queued(task, request.stream);
#endif
    return tu_stream_sync(task, request.stream);
}

#if TU_HAS_UNIT_30
static TuS64 tu_launch_async_request(TuTask *task, u64 address)
{
    TuLaunchAsync request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
#if TU_HAS_UNIT_38
        return tu_capture_error(task, TU_UAPI_FAULT);
#else
        return TU_UAPI_FAULT;
#endif
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.param_bytes > TU_MODULE_PARAMS_MAX || !request.grid ||
        request.grid > 16U || request.block < 32U ||
        request.block > 128U || (request.block & 31U) ||
        request.shared_bytes > 4096U)
        return tu_capture_error(task, TU_UAPI_INVALID);
    if (request.param_bytes &&
        (tu_user_access(&task->user_table, request.params_uva,
                        request.param_bytes, PTE_R) != 0 ||
         tu_copy_from_user(&task->user_table, tu_module_params_copy,
                            request.params_uva, request.param_bytes) != 0))
        return tu_capture_error(task, TU_UAPI_FAULT);
    return tu_stream_launch_async(task, request.context, request.stream,
                                   request.function, tu_module_params_copy,
                                   request.param_bytes, request.grid,
                                   request.block, request.shared_bytes);
}
#endif
#endif

#if TU_HAS_UNIT_31
static TuS64 tu_event_create_request(TuTask *task, u64 address)
{
    TuEventCreate request;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.reserved || request.event)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_event_create(task, request.context, &handle);
    if (status != TU_UAPI_OK)
        return status;
    request.event = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        if (tu_event_destroy(task, handle) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}

static TuS64 tu_event_handle_request(TuTask *task, u64 address,
                                      u64 operation)
{
    TuEventHandle request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    if (operation == TU_UAPI_EVENT_DESTROY)
        return tu_event_destroy(task, request.event);
    if (operation == TU_UAPI_EVENT_QUERY)
        return tu_event_query(task, request.event);
    return tu_event_sync(task, request.event);
}

static TuS64 tu_event_stream_request(TuTask *task, u64 address,
                                      u64 operation)
{
    TuEventStreamOp request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
#if TU_HAS_UNIT_38
        return tu_capture_error(task, TU_UAPI_FAULT);
#else
        return TU_UAPI_FAULT;
#endif
    if (!tu_header_valid(&request.header, sizeof(request)))
#if TU_HAS_UNIT_38
        return tu_capture_error(task, TU_UAPI_INVALID);
#else
        return TU_UAPI_INVALID;
#endif
    if (operation == TU_UAPI_EVENT_RECORD)
        return tu_event_record(task, request.event, request.stream);
    return tu_event_stream_wait(task, request.event, request.stream);
}
#endif

static TuS64 tu_query(TuTask *task, u64 address)
{
    TuDeviceQuery request;
    volatile u32 *regs;
    u64 size;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.ordinal >= tu_device_count || request.count ||
        request.device_version || request.caps || request.vram_bytes)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    regs = (volatile u32 *)tu_devices[request.ordinal].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    request.count = tu_device_count;
    request.device_version = regs[GPGPU_REG_DEV_VERSION / sizeof(u32)];
    request.caps = regs[GPGPU_REG_DEV_CAPS / sizeof(u32)];
    size = regs[GPGPU_REG_VRAM_SIZE_HI / sizeof(u32)];
    size = (size << 32) | regs[GPGPU_REG_VRAM_SIZE_LO / sizeof(u32)];
    request.vram_bytes = size;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_13
static TuS64 tu_create(TuTask *task, u64 address)
{
    TuContextCreate request;
    u64 handle;
    int result;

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
    result = tu_context_create(task, request.device, &handle);
    if (result != TU_UAPI_OK)
        return result;
    request.handle = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        tu_context_rollback(task, handle);
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}

static TuS64 tu_destroy(TuTask *task, u64 address)
{
    TuContextDestroy request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    return tu_context_destroy(task, request.handle);
}

static TuS64 tu_info(TuTask *task, u64 address)
{
    TuContextInfo request;
    u32 device;
    u64 generation;
    int result;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.device || request.state || request.device_generation)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    result = tu_context_info(task, request.handle, &device,
                             &generation);
    if (result != TU_UAPI_OK)
        return result;
    request.device = device;
    request.state = TU_CONTEXT_ACTIVE;
    request.device_generation = generation;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_27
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
#endif
#if TU_HAS_UNIT_28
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

static TuS64 tu_runtime_resolve_request(TuTask *task, u64 address)
{
    TuRuntimeResolve request;
    TuPrimaryUndo undo;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.device || request.reserved || request.context ||
        request.resource_epoch)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_primary_runtime_resolve(task, &request.device,
                                        &request.context,
                                        &request.resource_epoch, &undo);
    if (status != TU_UAPI_OK)
        return status;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        if (undo.changed)
            tu_primary_rollback(task, &undo);
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}
#endif
#endif

#if TU_HAS_UNIT_15
static TuS64 tu_va_reserve_request(TuTask *task, u64 address)
{
    TuVaReserve request;
    u64 reserved;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.reserved)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_gpuva_reserve(task, request.context, request.address,
                              request.bytes, &reserved);
    if (status != TU_UAPI_OK)
        return status;
    request.address = reserved;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        if (tu_gpuva_release(task, request.context, reserved,
                             request.bytes) != TU_UAPI_OK)
            panic("tutorial GPUVA reserve rollback failed");
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}

static TuS64 tu_va_release_request(TuTask *task, u64 address)
{
    TuVaRelease request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_gpuva_release(task, request.context, request.address,
                            request.bytes);
}
#endif

#if TU_HAS_UNIT_16
static TuS64 tu_vm_map_request(TuTask *task, u64 address)
{
    TuVmMap request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.reserved || !request.permissions ||
        (request.permissions & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W |
                                 TU_VM_ACCESS_X)))
        return TU_UAPI_INVALID;
    return tu_gpu_vm_map(task, request.context, request.address,
                         request.bo_handle, request.bo_offset,
                         request.bytes, request.permissions);
}

static TuS64 tu_vm_unmap_request(TuTask *task, u64 address)
{
    TuVmUnmap request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_gpu_vm_unmap(task, request.context, request.address,
                           request.bytes);
}
#if TU_HAS_UNIT_25
static TuS64 tu_vm_bind_request(TuTask *task, u64 address)
{
    TuVmBind request;
    TuVmBindOp operations[TU_VM_BIND_MAX_OPS];

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || !request.count ||
        request.count > TU_VM_BIND_MAX_OPS)
        return TU_UAPI_INVALID;
    if (tu_copy_from_user(&task->user_table, operations,
                          request.operations,
                          request.count * sizeof(operations[0])) != 0)
        return TU_UAPI_FAULT;
    return tu_gpu_vm_bind(task, request.context, operations,
                          request.count);
}
#endif
#if TU_HAS_UNIT_26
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

static TuS64 tu_fence_query_request(TuTask *task, u64 address)
{
    TuFenceQuery request;
    u32 state;
    int result;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.state || request.reserved || request.result)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_fence_query(task, request.handle, &state, &result);
    if (status != TU_UAPI_OK)
        return status;
    request.state = state;
    request.result = result;
    return tu_copy_to_user(&task->user_table, address, &request,
                            sizeof(request)) == 0 ? TU_UAPI_OK :
                                                   TU_UAPI_FAULT;
}

static TuS64 tu_fence_destroy_request(TuTask *task, u64 address)
{
    TuFenceDestroy request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_fence_destroy(task, request.handle);
}
#endif
#endif

#if TU_HAS_UNIT_14
static TuS64 tu_bo_create_request(TuTask *task, u64 address)
{
    TuBoCreate request;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.handle || request.flags || request.reserved)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_bo_create(task, request.context, request.bytes, &handle);
    if (status != TU_UAPI_OK)
        return status;
    request.handle = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        if (tu_bo_destroy(task, request.context, handle) != TU_UAPI_OK)
            panic("tutorial BO create rollback failed");
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}

static TuS64 tu_bo_destroy_request(TuTask *task, u64 address)
{
    TuBoDestroy request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_bo_destroy(task, request.context, request.handle);
}

static TuS64 tu_bo_copy_request(TuTask *task, u64 address)
{
    TuBoCopy request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.reserved || request.direction > TU_BO_COPY_D2H)
        return TU_UAPI_INVALID;
    return tu_bo_copy_user(task, request.context, request.handle,
                           request.offset, request.user_va, request.bytes,
                           request.direction);
}
#endif

#if TU_HAS_UNIT_33
static TuS64 tu_host_register_request(TuTask *task, u64 address)
{
    TuHostRegister request;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.reserved || request.pin ||
        (request.access != TU_HOST_ACCESS_READ &&
         request.access != (TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE)))
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_pin_register(task, request.user_va, request.bytes,
                              request.access, &handle);
    if (status != TU_UAPI_OK)
        return status;
    request.pin = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        if (tu_pin_unregister(task, handle) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}

static TuS64 tu_host_unregister_request(TuTask *task, u64 address)
{
    TuHostUnregister request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_pin_unregister(task, request.pin);
}

static TuS64 tu_copy_async_request(TuTask *task, u64 address)
{
    TuCopyAsync request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
#if TU_HAS_UNIT_38
        return tu_capture_error(task, TU_UAPI_FAULT);
#else
        return TU_UAPI_FAULT;
#endif
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.reserved || !request.bytes ||
        request.direction > TU_BO_COPY_D2H)
        return tu_capture_error(task, TU_UAPI_INVALID);
    return tu_stream_copy_async(task, &request);
}
#if TU_HAS_UNIT_34
static TuS64 tu_copy_2d_async_request(TuTask *task, u64 address)
{
    TuCopy2DAsync request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.reserved || request.direction > TU_BO_COPY_D2H)
        return TU_UAPI_INVALID;
    return tu_stream_copy_2d_async(task, &request);
}
#endif
#if TU_HAS_UNIT_35
static TuS64 tu_copy_d2d_async_request(TuTask *task, u64 address)
{
    TuCopyD2DAsync request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.reserved)
        return TU_UAPI_INVALID;
    return tu_stream_copy_d2d_async(task, &request);
}
#endif
#endif

#if TU_HAS_UNIT_17
static TuS64 tu_pool_create_request(TuTask *task, u64 address)
{
    TuPoolCreate request;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.reserved || request.pool)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_pool_create(task, request.context, request.capacity_bytes,
                            &handle);
    if (status != TU_UAPI_OK)
        return status;
    request.pool = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) == 0)
        return TU_UAPI_OK;
    return tu_pool_destroy(task, handle) == TU_UAPI_OK ?
           TU_UAPI_FAULT : TU_UAPI_EXECUTION;
}

static TuS64 tu_pool_destroy_request(TuTask *task, u64 address)
{
    TuPoolDestroy request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_pool_destroy(task, request.pool);
}

static TuS64 tu_pool_alloc_request(TuTask *task, u64 address)
{
    TuPoolAlloc request;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.reserved || request.block || request.bo ||
        request.bo_offset || request.gpu_va)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_pool_alloc(task, request.pool, request.bytes,
                            &request.block, &request.bo,
                            &request.bo_offset, &request.gpu_va);
    if (status != TU_UAPI_OK)
        return status;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) == 0)
        return TU_UAPI_OK;
    return tu_pool_free(task, request.pool, request.block) == TU_UAPI_OK ?
           TU_UAPI_FAULT : TU_UAPI_EXECUTION;
}

static TuS64 tu_pool_free_request(TuTask *task, u64 address)
{
    TuPoolFree request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_pool_free(task, request.pool, request.block);
}
#if TU_HAS_UNIT_18
static TuS64 tu_pool_free_async_request(TuTask *task, u64 address)
{
    TuPoolFreeAsync request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_stream_pool_free_async(task, &request);
}
#endif
#endif

TuS64 tu_uapi_dispatch(TuTask *task, u64 operation, u64 address,
                       u64 bytes)
{
    if (!task)
        return TU_UAPI_EXECUTION;
#if TU_HAS_UNIT_38
    if (tu_graph_capturing(task) &&
        operation != TU_UAPI_GRAPH_END &&
        operation != TU_UAPI_GRAPH_BEGIN &&
        operation != TU_UAPI_LAUNCH_ASYNC &&
        operation != TU_UAPI_COPY_ASYNC &&
        operation != TU_UAPI_EVENT_RECORD &&
        operation != TU_UAPI_STREAM_WAIT_EVENT)
        return tu_graph_invalidate(task, TU_UAPI_NOT_SUPPORTED);
    if (operation >= TU_UAPI_GRAPH_BEGIN &&
        operation <= TU_UAPI_GRAPH_EXEC_DESTROY
#if TU_HAS_UNIT_60
        || operation == TU_UAPI_GRAPH_LAUNCH_EXIT_TEST
#endif
        )
        return tu_graph_request(task, operation, address, bytes);
#endif
    if (operation == TU_UAPI_DEVICE_QUERY) {
        if (bytes != sizeof(TuDeviceQuery))
            return TU_UAPI_INVALID;
        return tu_query(task, address);
    }
#if TU_HAS_UNIT_13
    if (operation == TU_UAPI_CONTEXT_CREATE) {
        if (bytes != sizeof(TuContextCreate))
            return TU_UAPI_INVALID;
        return tu_create(task, address);
    }
    if (operation == TU_UAPI_CONTEXT_DESTROY) {
        if (bytes != sizeof(TuContextDestroy))
            return TU_UAPI_INVALID;
        return tu_destroy(task, address);
    }
    if (operation == TU_UAPI_CONTEXT_INFO) {
        if (bytes != sizeof(TuContextInfo))
            return TU_UAPI_INVALID;
        return tu_info(task, address);
    }
#if TU_HAS_UNIT_27
    if (operation == TU_UAPI_DRIVER_CONTEXT_CREATE) {
        if (bytes != sizeof(TuContextCreate))
            return TU_UAPI_INVALID;
        return tu_driver_create(task, address);
    }
    if (operation == TU_UAPI_CONTEXT_PUSH ||
        operation == TU_UAPI_CONTEXT_POP ||
        operation == TU_UAPI_CONTEXT_GET ||
        operation == TU_UAPI_CONTEXT_SET) {
        if (bytes != sizeof(TuCurrent))
            return TU_UAPI_INVALID;
        return tu_current_request(task, address, operation);
    }
#endif
#if TU_HAS_UNIT_28
    if (operation == TU_UAPI_PRIMARY_RETAIN) {
        if (bytes != sizeof(TuPrimaryRetain))
            return TU_UAPI_INVALID;
        return tu_primary_retain_request(task, address);
    }
    if (operation == TU_UAPI_PRIMARY_RELEASE ||
        operation == TU_UAPI_PRIMARY_RESET ||
        operation == TU_UAPI_RUNTIME_SET_DEVICE) {
        if (bytes != sizeof(TuPrimaryDevice))
            return TU_UAPI_INVALID;
        return tu_primary_device_request(task, address, operation);
    }
    if (operation == TU_UAPI_PRIMARY_STATE) {
        if (bytes != sizeof(TuPrimaryState))
            return TU_UAPI_INVALID;
        return tu_primary_state_request(task, address);
    }
    if (operation == TU_UAPI_RUNTIME_RESOLVE) {
        if (bytes != sizeof(TuRuntimeResolve))
            return TU_UAPI_INVALID;
        return tu_runtime_resolve_request(task, address);
    }
#endif
#if TU_HAS_UNIT_29
    if (operation == TU_UAPI_MODULE_LOAD) {
        if (bytes != sizeof(TuModuleLoad))
            return TU_UAPI_INVALID;
        return tu_module_load_request(task, address);
    }
    if (operation == TU_UAPI_MODULE_UNLOAD) {
        if (bytes != sizeof(TuModuleUnload))
            return TU_UAPI_INVALID;
        return tu_module_unload_request(task, address);
    }
    if (operation == TU_UAPI_FUNCTION_GET) {
        if (bytes != sizeof(TuFunctionGet))
            return TU_UAPI_INVALID;
        return tu_function_get_request(task, address);
    }
    if (operation == TU_UAPI_LAUNCH_SYNC) {
        if (bytes != sizeof(TuLaunchSync))
            return TU_UAPI_INVALID;
        return tu_launch_sync_request(task, address);
    }
#endif
#if TU_HAS_UNIT_18
    if (operation == TU_UAPI_STREAM_CREATE) {
        if (bytes != sizeof(TuStreamCreate))
            return TU_UAPI_INVALID;
        return tu_stream_create_request(task, address);
    }
    if (operation == TU_UAPI_STREAM_DESTROY ||
        operation == TU_UAPI_STREAM_QUERY ||
        operation == TU_UAPI_STREAM_SYNC
#if TU_HAS_UNIT_32
        || operation == TU_UAPI_STREAM_CANCEL_QUEUED
#endif
        ) {
        if (bytes != sizeof(TuStreamHandle))
            return TU_UAPI_INVALID;
        return tu_stream_handle_request(task, address, operation);
    }
#if TU_HAS_UNIT_30
    if (operation == TU_UAPI_LAUNCH_ASYNC) {
        if (bytes != sizeof(TuLaunchAsync))
            return tu_capture_error(task, TU_UAPI_INVALID);
        return tu_launch_async_request(task, address);
    }
#endif
#endif
#if TU_HAS_UNIT_31
    if (operation == TU_UAPI_EVENT_CREATE) {
        if (bytes != sizeof(TuEventCreate))
            return TU_UAPI_INVALID;
        return tu_event_create_request(task, address);
    }
    if (operation == TU_UAPI_EVENT_DESTROY ||
        operation == TU_UAPI_EVENT_QUERY ||
        operation == TU_UAPI_EVENT_SYNC) {
        if (bytes != sizeof(TuEventHandle))
            return TU_UAPI_INVALID;
        return tu_event_handle_request(task, address, operation);
    }
    if (operation == TU_UAPI_EVENT_RECORD ||
        operation == TU_UAPI_STREAM_WAIT_EVENT) {
        if (bytes != sizeof(TuEventStreamOp))
            return tu_capture_error(task, TU_UAPI_INVALID);
        return tu_event_stream_request(task, address, operation);
    }
#endif
#if TU_HAS_UNIT_33
    if (operation == TU_UAPI_HOST_REGISTER) {
        if (bytes != sizeof(TuHostRegister))
            return TU_UAPI_INVALID;
        return tu_host_register_request(task, address);
    }
    if (operation == TU_UAPI_HOST_UNREGISTER) {
        if (bytes != sizeof(TuHostUnregister))
            return TU_UAPI_INVALID;
        return tu_host_unregister_request(task, address);
    }
    if (operation == TU_UAPI_COPY_ASYNC) {
        if (bytes != sizeof(TuCopyAsync))
            return tu_capture_error(task, TU_UAPI_INVALID);
        return tu_copy_async_request(task, address);
    }
#if TU_HAS_UNIT_34
    if (operation == TU_UAPI_COPY_2D_ASYNC) {
        if (bytes != sizeof(TuCopy2DAsync))
            return TU_UAPI_INVALID;
        return tu_copy_2d_async_request(task, address);
    }
#endif
#if TU_HAS_UNIT_35
    if (operation == TU_UAPI_COPY_D2D_ASYNC) {
        if (bytes != sizeof(TuCopyD2DAsync))
            return TU_UAPI_INVALID;
        return tu_copy_d2d_async_request(task, address);
    }
#endif
#endif
#endif
#if TU_HAS_UNIT_17
    if (operation == TU_UAPI_POOL_CREATE) {
        if (bytes != sizeof(TuPoolCreate))
            return TU_UAPI_INVALID;
        return tu_pool_create_request(task, address);
    }
    if (operation == TU_UAPI_POOL_DESTROY) {
        if (bytes != sizeof(TuPoolDestroy))
            return TU_UAPI_INVALID;
        return tu_pool_destroy_request(task, address);
    }
    if (operation == TU_UAPI_POOL_ALLOC) {
        if (bytes != sizeof(TuPoolAlloc))
            return TU_UAPI_INVALID;
        return tu_pool_alloc_request(task, address);
    }
    if (operation == TU_UAPI_POOL_FREE) {
        if (bytes != sizeof(TuPoolFree))
            return TU_UAPI_INVALID;
        return tu_pool_free_request(task, address);
    }
#if TU_HAS_UNIT_18
    if (operation == TU_UAPI_POOL_FREE_ASYNC) {
        if (bytes != sizeof(TuPoolFreeAsync))
            return TU_UAPI_INVALID;
        return tu_pool_free_async_request(task, address);
    }
#endif
#endif
#if TU_HAS_UNIT_14
    if (operation == TU_UAPI_BO_CREATE) {
        if (bytes != sizeof(TuBoCreate))
            return TU_UAPI_INVALID;
        return tu_bo_create_request(task, address);
    }
    if (operation == TU_UAPI_BO_DESTROY) {
        if (bytes != sizeof(TuBoDestroy))
            return TU_UAPI_INVALID;
        return tu_bo_destroy_request(task, address);
    }
    if (operation == TU_UAPI_BO_COPY) {
        if (bytes != sizeof(TuBoCopy))
            return TU_UAPI_INVALID;
        return tu_bo_copy_request(task, address);
    }
#endif
#if TU_HAS_UNIT_15
    if (operation == TU_UAPI_VA_RESERVE) {
        if (bytes != sizeof(TuVaReserve))
            return TU_UAPI_INVALID;
        return tu_va_reserve_request(task, address);
    }
    if (operation == TU_UAPI_VA_RELEASE) {
        if (bytes != sizeof(TuVaRelease))
            return TU_UAPI_INVALID;
        return tu_va_release_request(task, address);
    }
#endif
#if TU_HAS_UNIT_16
    if (operation == TU_UAPI_VM_MAP) {
        if (bytes != sizeof(TuVmMap))
            return TU_UAPI_INVALID;
        return tu_vm_map_request(task, address);
    }
    if (operation == TU_UAPI_VM_UNMAP) {
        if (bytes != sizeof(TuVmUnmap))
            return TU_UAPI_INVALID;
        return tu_vm_unmap_request(task, address);
    }
#if TU_HAS_UNIT_25
    if (operation == TU_UAPI_VM_BIND) {
        if (bytes != sizeof(TuVmBind))
            return TU_UAPI_INVALID;
        return tu_vm_bind_request(task, address);
    }
#endif
#if TU_HAS_UNIT_26
    if (operation == TU_UAPI_ASYNC_VM_BIND) {
        if (bytes != sizeof(TuVmBindAsync))
            return TU_UAPI_INVALID;
        return tu_vm_bind_async_request(task, address);
    }
    if (operation == TU_UAPI_FENCE_QUERY) {
        if (bytes != sizeof(TuFenceQuery))
            return TU_UAPI_INVALID;
        return tu_fence_query_request(task, address);
    }
    if (operation == TU_UAPI_FENCE_DESTROY) {
        if (bytes != sizeof(TuFenceDestroy))
            return TU_UAPI_INVALID;
        return tu_fence_destroy_request(task, address);
    }
#endif
#endif
    return TU_UAPI_NOT_SUPPORTED;
}
