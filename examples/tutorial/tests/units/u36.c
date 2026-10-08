#include "graph.h"
#include "module.h"
#include "stream.h"
#include "event.h"
#include "bo.h"
#include "tu_contract.h"

extern const u8 tu_gpu_module_add_start[], tu_gpu_module_add_end[];

static TuTask owner;
static TuTask foreign;

static int one_card(u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 program_bytes = (u32)(tu_gpu_module_add_end -
                              tu_gpu_module_add_start);
    u32 params[3] = {0x40000U, 0x50000U, 0x60000U};
    u64 context = 0, module = 0, function = 0;
    u64 root = 0, fork = 0, event[2] = {0}, graph = 0;
    u64 nested = 0;
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    u32 before_tail;
    int result = -1;

    memset(&owner, 0, sizeof(owner));
    memset(&foreign, 0, sizeof(foreign));
    owner.slot = 0;
    owner.generation = 0x3600U + card;
    foreign.slot = 1;
    foreign.generation = 0x36f0U + card;
    if (!program_bytes || program_bytes > TU_MODULE_IMAGE_MAX ||
        (program_bytes & 3U) ||
        tu_context_create(&owner, card, &context) != TU_UAPI_OK ||
        tu_module_load(&owner, context, tu_gpu_module_add_start,
                       program_bytes, sizeof(params), 0,
                       &module) != TU_UAPI_OK ||
        tu_module_function_get(&owner, module, main_name,
                                &function) != TU_UAPI_OK ||
        tu_stream_create(&owner, context, &root) != TU_UAPI_OK ||
        tu_stream_create(&owner, context, &fork) != TU_UAPI_OK ||
        tu_event_create(&owner, context, &event[0]) != TU_UAPI_OK ||
        tu_event_create(&owner, context, &event[1]) != TU_UAPI_OK)
        goto done;
    before_tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_graph_begin(&owner, context, root) != TU_UAPI_OK ||
        tu_graph_capture_kernel(&owner, context, root, function,
                                 params, sizeof(params), 1, 32, 0) !=
            TU_UAPI_OK ||
        tu_graph_capture_event_record(&owner, event[0], root) !=
            TU_UAPI_OK ||
        tu_graph_capture_event_wait(&owner, event[0], fork) !=
            TU_UAPI_OK ||
        tu_graph_capture_kernel(&owner, context, fork, function,
                                 params, sizeof(params), 1, 32, 0) !=
            TU_UAPI_OK ||
        tu_graph_capture_event_record(&owner, event[1], fork) !=
            TU_UAPI_OK ||
        tu_graph_capture_event_wait(&owner, event[1], root) !=
            TU_UAPI_OK ||
        tu_graph_capture_kernel(&owner, context, root, function,
                                 params, sizeof(params), 1, 32, 0) !=
            TU_UAPI_OK ||
        tu_graph_end(&owner, root, &graph) != TU_UAPI_OK ||
        !graph ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != before_tail ||
        tu_stream_query(&owner, root) != TU_UAPI_OK ||
        tu_stream_query(&owner, fork) != TU_UAPI_OK ||
        tu_graph_destroy(&foreign, graph) != TU_UAPI_STALE ||
        tu_graph_destroy(&owner, graph) != TU_UAPI_OK ||
        tu_graph_destroy(&owner, graph) != TU_UAPI_STALE)
        goto done;
    graph = 0;
    /* An Event may relay an imported frontier without a new GPU node. */
    if (tu_graph_begin(&owner, context, root) != TU_UAPI_OK ||
        tu_graph_capture_kernel(&owner, context, root, function,
                                 params, sizeof(params), 1, 32, 0) !=
            TU_UAPI_OK ||
        tu_graph_capture_event_record(&owner, event[0], root) !=
            TU_UAPI_OK ||
        tu_graph_capture_event_wait(&owner, event[0], fork) !=
            TU_UAPI_OK ||
        tu_graph_capture_event_record(&owner, event[1], fork) !=
            TU_UAPI_OK ||
        tu_graph_capture_event_wait(&owner, event[1], root) !=
            TU_UAPI_OK ||
        tu_graph_capture_kernel(&owner, context, root, function,
                                 params, sizeof(params), 1, 32, 0) !=
            TU_UAPI_OK ||
        tu_graph_end(&owner, root, &graph) != TU_UAPI_OK || !graph ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != before_tail ||
        tu_graph_destroy(&owner, graph) != TU_UAPI_OK)
        goto done;
    graph = 0;
    if (tu_graph_begin(&owner, context, root) != TU_UAPI_OK ||
        tu_graph_begin(&owner, context, root) != TU_UAPI_INVALID ||
        tu_graph_capture_kernel(&owner, context, root, function,
                                 params, sizeof(params), 1, 32, 0) !=
            TU_UAPI_INVALID ||
        tu_graph_end(&owner, root, &nested) != TU_UAPI_INVALID || nested ||
        tu_graph_begin(&owner, context, root) != TU_UAPI_OK ||
        tu_graph_end(&owner, root, &nested) != TU_UAPI_INVALID || nested)
        goto done;
    if (tu_graph_begin(&owner, context, root) != TU_UAPI_OK ||
        tu_graph_capture_event_wait(&owner, event[0], fork) !=
            TU_UAPI_NOT_SUPPORTED ||
        tu_graph_capture_kernel(&owner, context, root, function,
                                 params, sizeof(params), 1, 32, 0) !=
            TU_UAPI_NOT_SUPPORTED ||
        tu_graph_end(&owner, root, &nested) != TU_UAPI_NOT_SUPPORTED ||
        nested ||
        tu_graph_begin(&owner, context, root) != TU_UAPI_OK ||
        tu_graph_capture_kernel(&owner, context, root, function,
                                 params, sizeof(params), 1, 32, 0) !=
            TU_UAPI_OK ||
        tu_graph_end(&owner, fork, &nested) != TU_UAPI_STALE || nested ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != before_tail)
        goto done;
    result = 0;
done:
    if (graph && tu_graph_destroy(&owner, graph) != TU_UAPI_OK)
        result = -1;
    if (tu_graph_drop_owner(&owner) != TU_UAPI_OK)
        result = -1;
    for (u32 i = 0; i < 2; ++i)
        if (event[i] && tu_event_destroy(&owner, event[i]) != TU_UAPI_OK)
            result = -1;
    if (fork && tu_stream_destroy(&owner, fork) != TU_UAPI_OK)
        result = -1;
    if (root && tu_stream_destroy(&owner, root) != TU_UAPI_OK)
        result = -1;
    if (module && tu_module_unload(&owner, module) != TU_UAPI_OK)
        result = -1;
    if (context && tu_context_destroy(&owner, context) != TU_UAPI_OK)
        result = -1;
    tu_task_release(&owner);
    tu_task_release(&foreign);
    if (result) {
        tu_puts("TU U36 FAIL card=");
        tu_print_dec(card);
        tu_puts("\n");
    }
    return result;
}

int tu_test_unit36(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card) != 0)
            return -1;
    tu_puts("TU U36 CHECK capture=1 frontier=1 no-submit=1 sticky=1 origin=1\n");
    return 0;
}
