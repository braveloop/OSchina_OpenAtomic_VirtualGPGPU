#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "graph.h"
#include "module.h"
#include "pin.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"

#define U38_PAGE 65536ULL
#define U38_WORDS 32U
#define U38_PROGRESS_LIMIT 20000000U
#define U38_USER_BASE 0x700000ULL
#define U38_USER_PAGE 4096ULL

extern const u8 tu_gpu_module_add_start[], tu_gpu_module_add_end[];

typedef struct TuU38Fixture {
    TuTask owner;
    DmaBuffer bounce;
    u64 context;
    u64 bo[3];
    u64 va[3];
    u64 module;
    u64 function;
    u64 stream;
    u64 graph;
    u64 exec;
    u64 user_physical[3];
    u64 pin[3];
    u32 card;
} TuU38Fixture;

static TuU38Fixture tu_u38_fixture;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U38 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int transfer(TuU38Fixture *fixture, u32 index, bool from_vram)
{
    TuBoTransfer token = {0};
    int status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                    fixture->bo[index], 0, fixture->bounce.phys_addr,
                    U38_WORDS * sizeof(u32), from_vram, &token);

    if (status != TU_UAPI_OK)
        return fail("transfer-begin", fixture->card, status);
    status = tu_bo_transfer_wait(&token);
    if (!token.quiet)
        return fail("transfer-not-quiet", fixture->card, status);
    tu_bo_transfer_end(&token);
    return status == TU_UAPI_OK ? 0 :
           fail("transfer-wait", fixture->card, status);
}

static int setup(TuU38Fixture *fixture, u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 image_bytes = (u32)(tu_gpu_module_add_end - tu_gpu_module_add_start);
    int status;

    fixture->card = card;
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x3800U + card;
    if (!image_bytes || image_bytes > TU_MODULE_IMAGE_MAX ||
        (image_bytes & 3U) || dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("bounce", card, -1);
    status = tu_context_create(&fixture->owner, card, &fixture->context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    for (u32 i = 0; i < 3U; ++i) {
        fixture->va[i] = 0x40000ULL + (u64)i * U38_PAGE;
        status = tu_bo_create(&fixture->owner, fixture->context,
                              U38_PAGE, &fixture->bo[i]);
        if (status != TU_UAPI_OK)
            return fail("bo", card, status);
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  fixture->va[i], U38_PAGE,
                                  &fixture->va[i]);
        if (status != TU_UAPI_OK)
            return fail("gpuva", card, status);
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[i], fixture->bo[i], 0,
                               U38_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W);
        if (status != TU_UAPI_OK)
            return fail("map", card, status);
    }
    status = tu_module_load(&fixture->owner, fixture->context,
                 tu_gpu_module_add_start, image_bytes, 12U, 0U,
                 &fixture->module);
    if (status != TU_UAPI_OK)
        return fail("module", card, status);
    status = tu_module_function_get(&fixture->owner, fixture->module,
                                     main_name, &fixture->function);
    if (status != TU_UAPI_OK)
        return fail("function", card, status);
    status = tu_stream_create(&fixture->owner, fixture->context,
                              &fixture->stream);
    if (status != TU_UAPI_OK)
        return fail("stream", card, status);
    for (u32 lane = 0; lane < U38_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = 100U + lane + card;
    if (transfer(fixture, 0U, false))
        return -1;
    for (u32 lane = 0; lane < U38_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = 900U + 3U * lane;
    return transfer(fixture, 1U, false);
}

static int capture(TuU38Fixture *fixture)
{
    u32 args[3] = {(u32)fixture->va[0], (u32)fixture->va[1],
                   (u32)fixture->va[2]};
    int status = tu_graph_begin(&fixture->owner, fixture->context,
                                 fixture->stream);

    if (status != TU_UAPI_OK)
        return fail("begin", fixture->card, status);
    for (u32 i = 0; i < 6U; ++i) {
        status = tu_graph_capture_kernel(&fixture->owner,
                   fixture->context, fixture->stream, fixture->function,
                   args, sizeof(args), 1U, 32U, 0U);
        if (status != TU_UAPI_OK)
            return fail("capture-six", fixture->card, status);
    }
    status = tu_graph_end(&fixture->owner, fixture->stream,
                           &fixture->graph);
    if (status != TU_UAPI_OK)
        return fail("end", fixture->card, status);
    status = tu_graph_instantiate(&fixture->owner, fixture->graph,
                                   &fixture->exec);
    if (status != TU_UAPI_OK)
        return fail("instantiate", fixture->card, status);
    status = tu_graph_destroy(&fixture->owner, fixture->graph);
    fixture->graph = 0;
    return status == TU_UAPI_OK ? 0 : fail("template-drop", fixture->card,
                                          status);
}

static int drain(TuU38Fixture *fixture)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U38_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, fixture->stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", fixture->card, -1);
    }
    return status == TU_UAPI_OK ? 0 : fail("terminal", fixture->card,
                                           status);
}

static int replay(TuU38Fixture *fixture)
{
    int status;

    if (tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                         fixture->va[2], U38_PAGE) != TU_UAPI_BUSY ||
        tu_gpuva_release(&fixture->owner, fixture->context,
                          fixture->va[2], U38_PAGE) != TU_UAPI_BUSY ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo[2]) != TU_UAPI_BUSY)
        return fail("idle-exec-mapping-ref", fixture->card, -1);
    for (u32 round = 0; round < 2U; ++round) {
        for (u32 item = 0; item < TU_STREAM_FIFO_CAPACITY; ++item) {
            status = tu_graph_launch(&fixture->owner, fixture->exec,
                                      fixture->stream);
            if (status != TU_UAPI_OK)
                return fail("fifo-four", fixture->card, status);
        }
        status = tu_graph_launch(&fixture->owner, fixture->exec,
                                  fixture->stream);
        if (status != TU_UAPI_BUSY)
            return fail("fifo-fifth", fixture->card, status);
        if (drain(fixture))
            return -1;
    }
    memset(fixture->bounce.cpu_addr, 0, U38_WORDS * sizeof(u32));
    if (transfer(fixture, 2U, true))
        return -1;
    for (u32 lane = 0; lane < U38_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
             100U + lane + fixture->card + 900U + 3U * lane)
            return fail("value", fixture->card, (int)lane);
    return 0;
}

static int mixed_copy(TuU38Fixture *fixture)
{
    u32 args[3] = {(u32)fixture->va[0], (u32)fixture->va[1],
                   (u32)fixture->va[2]};
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card].bar[0].addr;
    TuCopyAsync copy = {0};
    u64 root = 0, graph = 0, exec = 0;
    u32 before;
    u32 phase = 0;
    int result = -1;

    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE, &root) != 0)
        return fail("mixed-root", fixture->card, -1);
    phase = 1;
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    for (u32 i = 0; i < 3U; ++i) {
        phase = 10U + i * 3U;
        if (tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                                   &fixture->user_physical[i]) != 0)
            goto done;
        phase = 11U + i * 3U;
        if (tu_task_map_page(&fixture->owner,
                             U38_USER_BASE + (u64)i * U38_USER_PAGE,
                             fixture->user_physical[i],
                             PTE_U | PTE_R | PTE_W) != 0)
            goto done;
        phase = 12U + i * 3U;
        if (tu_pin_register(&fixture->owner,
                             U38_USER_BASE + (u64)i * U38_USER_PAGE,
                             U38_USER_PAGE,
                             i == 2U ? (TU_HOST_ACCESS_READ |
                                        TU_HOST_ACCESS_WRITE) :
                                       TU_HOST_ACCESS_READ,
                             &fixture->pin[i]) != TU_UAPI_OK)
            goto done;
        memset((void *)fixture->user_physical[i], 0, U38_USER_PAGE);
    }
    phase = 2;
    for (u32 lane = 0; lane < U38_WORDS; ++lane) {
        ((u32 *)fixture->user_physical[0])[lane] =
            100U + lane + fixture->card;
        ((u32 *)fixture->user_physical[1])[lane] = 900U + 3U * lane;
    }
    memset(fixture->bounce.cpu_addr, 0, U38_WORDS * sizeof(u32));
    for (u32 i = 0; i < 3U; ++i)
        if (transfer(fixture, i, false))
            goto done;
    phase = 3;
    before = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_graph_begin(&fixture->owner, fixture->context,
                       fixture->stream) != TU_UAPI_OK)
        goto done;
    phase = 4;
    copy.context = fixture->context;
    copy.stream = fixture->stream;
    copy.bytes = U38_WORDS * sizeof(u32);
    copy.direction = TU_BO_COPY_H2D;
    for (u32 i = 0; i < 2U; ++i) {
        copy.pin = fixture->pin[i];
        copy.bo = fixture->bo[i];
        if (tu_stream_copy_async(&fixture->owner, &copy) != TU_UAPI_OK)
            goto done;
    }
    phase = 5;
    if (tu_stream_launch_async(&fixture->owner, fixture->context,
                               fixture->stream, fixture->function,
                               args, sizeof(args), 1U, 32U, 0U) !=
        TU_UAPI_OK)
        goto done;
    phase = 6;
    copy.pin = fixture->pin[2];
    copy.bo = fixture->bo[2];
    copy.direction = TU_BO_COPY_D2H;
    if (tu_stream_copy_async(&fixture->owner, &copy) != TU_UAPI_OK ||
        tu_graph_end(&fixture->owner, fixture->stream, &graph) != TU_UAPI_OK ||
        !graph || regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != before ||
        tu_graph_instantiate(&fixture->owner, graph, &exec) != TU_UAPI_OK ||
        !exec ||
        tu_graph_destroy(&fixture->owner, graph) != TU_UAPI_OK)
        goto done;
    phase = 7;
    graph = 0;
    if (tu_pin_unregister(&fixture->owner, fixture->pin[0]) !=
            TU_UAPI_BUSY ||
        tu_graph_launch(&fixture->owner, exec,
                         fixture->stream) != TU_UAPI_OK ||
        drain(fixture))
        goto done;
    phase = 8;
    for (u32 lane = 0; lane < U38_WORDS; ++lane)
        if (((u32 *)fixture->user_physical[2])[lane] !=
            100U + lane + fixture->card + 900U + 3U * lane)
            goto done;
    result = 0;
done:
    if (exec && tu_graph_exec_destroy(&fixture->owner, exec) != TU_UAPI_OK)
        result = -1;
    if (graph && tu_graph_destroy(&fixture->owner, graph) != TU_UAPI_OK)
        result = -1;
    return result ? fail("mixed-copy", fixture->card, (int)phase) : 0;
}

static int cleanup(TuU38Fixture *fixture)
{
    int result = 0;

    if (fixture->graph && tu_graph_destroy(&fixture->owner,
                                           fixture->graph) != TU_UAPI_OK)
        result = -1;
    if (fixture->exec && tu_graph_exec_destroy(&fixture->owner,
                                                fixture->exec) != TU_UAPI_OK)
        result = -1;
    if (fixture->stream && tu_stream_destroy(&fixture->owner,
                                             fixture->stream) != TU_UAPI_OK)
        result = -1;
    if (fixture->module && tu_module_unload(&fixture->owner,
                                            fixture->module) != TU_UAPI_OK)
        result = -1;
    for (u32 i = 0; i < 3U; ++i)
        if (fixture->pin[i] &&
            tu_pin_unregister(&fixture->owner,
                               fixture->pin[i]) != TU_UAPI_OK)
            result = -1;
    for (u32 i = 0; i < 3U; ++i) {
        if (fixture->va[i] &&
            tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                             fixture->va[i], U38_PAGE) != TU_UAPI_OK)
            result = -1;
        if (fixture->va[i] &&
            tu_gpuva_release(&fixture->owner, fixture->context,
                              fixture->va[i], U38_PAGE) != TU_UAPI_OK)
            result = -1;
        if (fixture->bo[i] &&
            tu_bo_destroy(&fixture->owner, fixture->context,
                           fixture->bo[i]) != TU_UAPI_OK)
            result = -1;
    }
    if (fixture->context && tu_context_destroy(&fixture->owner,
                                                fixture->context) != TU_UAPI_OK)
        result = -1;
    if (fixture->bounce.cpu_addr)
        dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    return result;
}

int tu_test_unit38(void)
{
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuU38Fixture *fixture = &tu_u38_fixture;
        int status;

        memset(fixture, 0, sizeof(*fixture));
        status = setup(fixture, card);
        if (!status)
            status = capture(fixture);
        if (!status)
            status = replay(fixture);
        if (!status)
            status = mixed_copy(fixture);
        if (cleanup(fixture) || status)
            return -1;
    }
    tu_puts("TU U38 CHECK replay=1 fifo-one=1 multi-round=1 mixed-copy=1\n");
    return 0;
}
