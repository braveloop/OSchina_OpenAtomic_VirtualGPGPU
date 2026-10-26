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
        tu_puts("TU U39 FAIL card=");
        tu_print_dec(card);
        tu_puts("\n");
    }
    return result;
}

int tu_test_unit39(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card) != 0)
            return -1;
    tu_puts("TU U39 CHECK kahn=1 refs=1 rollback=1 owner=1\n");
    return 0;
}
