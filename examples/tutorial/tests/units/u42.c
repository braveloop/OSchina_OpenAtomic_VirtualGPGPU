#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "graph.h"
#include "managed.h"
#include "module.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"

#define U42_PAGE 65536ULL
#define U42_WORDS 32U
#define U42_PROGRESS_LIMIT 20000000U

extern const u8 tu_gpu_module_add_start[], tu_gpu_module_add_end[];

typedef struct TuU40Fixture {
    TuTask owner;
    DmaBuffer bounce;
    u64 context;
    u64 bo[4];
    u64 va[4];
    u64 module;
    u64 function;
    u64 stream;
    u64 graph[2];
    u64 exec;
    u64 managed;
    u64 managed_va;
    u32 card;
} TuU40Fixture;

static TuU40Fixture tu_u40_fixture;
static TuTask tu_u40_foreign;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U42 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int transfer(TuU40Fixture *fixture, u32 index, bool from_vram)
{
    TuBoTransfer token = {0};
    int status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                    fixture->bo[index], 0, fixture->bounce.phys_addr,
                    U42_WORDS * sizeof(u32), from_vram, &token);

    if (status != TU_UAPI_OK)
        return fail("transfer-begin", fixture->card, status);
    status = tu_bo_transfer_wait(&token);
    if (!token.quiet)
        return fail("transfer-not-quiet", fixture->card, status);
    tu_bo_transfer_end(&token);
    return status == TU_UAPI_OK ? 0 :
           fail("transfer-wait", fixture->card, status);
}

static int setup(TuU40Fixture *fixture, u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 image_bytes = (u32)(tu_gpu_module_add_end - tu_gpu_module_add_start);
    int status;

    fixture->card = card;
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x4000U + card;
    if (!image_bytes || image_bytes > TU_MODULE_IMAGE_MAX ||
        (image_bytes & 3U) || dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("bounce", card, -1);
    status = tu_context_create(&fixture->owner, card, &fixture->context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    for (u32 i = 0; i < 4U; ++i) {
        fixture->va[i] = 0x40000ULL + (u64)i * U42_PAGE;
        status = tu_bo_create(&fixture->owner, fixture->context,
                              U42_PAGE, &fixture->bo[i]);
        if (status != TU_UAPI_OK)
            return fail("bo", card, status);
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  fixture->va[i], U42_PAGE,
                                  &fixture->va[i]);
        if (status != TU_UAPI_OK)
            return fail("gpuva", card, status);
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[i], fixture->bo[i], 0,
                               U42_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W);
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
    for (u32 lane = 0; lane < U42_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = 100U + lane + card;
    if (transfer(fixture, 0U, false))
        return -1;
    for (u32 lane = 0; lane < U42_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = 900U + 3U * lane;
    return transfer(fixture, 1U, false);
}

static int capture(TuU40Fixture *fixture, u32 output, u32 nodes,
                   u64 *graph)
{
    u32 args[3] = {(u32)fixture->va[0], (u32)fixture->va[1],
                   (u32)fixture->va[output]};
    int status = tu_graph_begin(&fixture->owner, fixture->context,
                                 fixture->stream);

    if (status != TU_UAPI_OK)
        return fail("begin", fixture->card, status);
    for (u32 i = 0; i < nodes; ++i) {
        status = tu_graph_capture_kernel(&fixture->owner,
                   fixture->context, fixture->stream, fixture->function,
                   args, sizeof(args), 1U, 32U, 0U);
        if (status != TU_UAPI_OK)
            return fail("capture", fixture->card, status);
    }
    status = tu_graph_end(&fixture->owner, fixture->stream, graph);
    return status == TU_UAPI_OK ? 0 : fail("end", fixture->card, status);
}

static int drain(TuU40Fixture *fixture)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U42_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, fixture->stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", fixture->card, -1);
    }
    return status == TU_UAPI_OK ? 0 : fail("terminal", fixture->card,
                                           status);
}

static int update_and_replay(TuU40Fixture *fixture)
{
    TuTask *foreign = &tu_u40_foreign;
    u64 incompatible = 0;
    int status;

    if (capture(fixture, 2U, 1U, &fixture->graph[0]) ||
        tu_graph_instantiate(&fixture->owner, fixture->graph[0],
                              &fixture->exec) != TU_UAPI_OK ||
        !fixture->exec)
        return fail("v1", fixture->card, -1);
    memset(foreign, 0, sizeof(*foreign));
    foreign->slot = 1U;
    foreign->generation = 0x40f0U + fixture->card;
    if (tu_graph_exec_destroy(foreign, fixture->exec) !=
            TU_UAPI_STALE ||
        tu_graph_exec_update(foreign, fixture->exec,
                              fixture->graph[0]) != TU_UAPI_STALE ||
        tu_graph_launch(foreign, fixture->exec,
                         fixture->stream) != TU_UAPI_STALE)
        return fail("foreign-owner", fixture->card, -1);
    if (capture(fixture, 3U, 2U, &incompatible))
        return -1;
    status = tu_graph_exec_update(&fixture->owner, fixture->exec,
                                   incompatible);
    if (status != TU_UAPI_STALE ||
        tu_graph_destroy(&fixture->owner, incompatible) != TU_UAPI_OK)
        return fail("failed-update", fixture->card, status);
    incompatible = 0;
    if (capture(fixture, 3U, 1U, &incompatible) ||
        tu_graph_test_set_edge(&fixture->owner, incompatible, 0U, 0U) !=
            TU_UAPI_OK)
        return fail("topology-setup", fixture->card, -1);
    status = tu_graph_exec_update(&fixture->owner, fixture->exec,
                                   incompatible);
    if (status != TU_UAPI_INVALID ||
        tu_graph_destroy(&fixture->owner, incompatible) != TU_UAPI_OK)
        return fail("topology-update", fixture->card, status);
    incompatible = 0;
    if (capture(fixture, 3U, 1U, &fixture->graph[1]))
        return -1;
    if (tu_graph_launch(&fixture->owner, fixture->exec,
                         fixture->stream) != TU_UAPI_OK)
        return fail("queued-v1", fixture->card, -1);
    status = tu_graph_exec_update(&fixture->owner, fixture->exec,
                                   fixture->graph[1]);
    if (status != TU_UAPI_OK)
        return fail("publish-v2", fixture->card, status);
    if (tu_graph_launch(&fixture->owner, fixture->exec,
                         fixture->stream) != TU_UAPI_OK)
        return fail("queued-v2", fixture->card, -1);
    status = tu_graph_exec_update(&fixture->owner, fixture->exec,
                                   fixture->graph[0]);
    if (status != TU_UAPI_BUSY)
        return fail("both-banks-busy", fixture->card, status);
    if (tu_graph_exec_destroy(&fixture->owner,
                               fixture->exec) != TU_UAPI_OK)
        return fail("destroy", fixture->card, -1);
    if (tu_graph_launch(&fixture->owner, fixture->exec,
                         fixture->stream) != TU_UAPI_STALE)
        return fail("destroy-stale", fixture->card, -1);
    fixture->exec = 0;
    if (drain(fixture))
        return -1;
    for (u32 output = 2U; output < 4U; ++output) {
        memset(fixture->bounce.cpu_addr, 0, U42_WORDS * sizeof(u32));
        if (transfer(fixture, output, true))
            return -1;
        for (u32 lane = 0; lane < U42_WORDS; ++lane)
            if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
                100U + lane + fixture->card + 900U + 3U * lane)
                return fail("version-value", fixture->card,
                            (int)(output * 32U + lane));
    }
    if (tu_graph_destroy(&fixture->owner,
                          fixture->graph[1]) != TU_UAPI_OK)
        return fail("v2-template-drop", fixture->card, -1);
    fixture->graph[1] = 0;
    return 0;
}

static int managed_replay(TuU40Fixture *fixture)
{
    TuManagedInfo info = {0};
    TuGpuWaitInfo wait = {0};
    TuRing *ring = tu_bo_device_ring(fixture->card);
    u64 root = 0, graph = 0, exec = 0;
    u32 args[3];
    u32 phase = 0;
    int status = TU_UAPI_NOT_READY;
    int result = -1;

    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE,
                               &root) != 0)
        return fail("managed-root", fixture->card, -1);
    phase = 1;
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_managed_alloc(&fixture->owner, fixture->context,
                          TU_MANAGED_BLOCK_BYTES,
                          &fixture->managed,
                          &fixture->managed_va) != TU_UAPI_OK ||
        tu_managed_query(&fixture->owner, fixture->managed,
                          &info) != TU_UAPI_OK)
        return fail("managed-alloc", fixture->card, -1);
    phase = 2;
    for (u32 lane = 0; lane < U42_WORDS; ++lane)
        ((u32 *)info.ram_physical)[lane] = 0x4000U + lane + fixture->card;
    memset(fixture->bounce.cpu_addr, 0, U42_WORDS * sizeof(u32));
    if (transfer(fixture, 2U, false))
        goto done;
    phase = 3;
    args[0] = (u32)fixture->managed_va;
    args[1] = (u32)fixture->va[1];
    args[2] = (u32)fixture->va[2];
    phase = 4;
    if (tu_graph_begin(&fixture->owner, fixture->context,
                       fixture->stream) != TU_UAPI_OK)
        goto done;
    phase = 5;
    if (tu_graph_capture_kernel(&fixture->owner, fixture->context,
                    fixture->stream, fixture->function,
                    args, sizeof(args), 1U, 32U, 0U) != TU_UAPI_OK)
        goto done;
    phase = 6;
    if (tu_graph_end(&fixture->owner, fixture->stream,
                      &graph) != TU_UAPI_OK || !graph)
        goto done;
    phase = 7;
    if (tu_graph_instantiate(&fixture->owner, graph,
                              &exec) != TU_UAPI_OK || !exec)
        goto done;
    phase = 8;
    if (tu_graph_launch(&fixture->owner, exec,
                         fixture->stream) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK)
        goto done;
    phase = 9;
    for (u32 attempt = 0; attempt < U42_PROGRESS_LIMIT; ++attempt) {
        status = tu_gpu_vm_wait_query(&fixture->owner,
                    fixture->context, &wait);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK || wait.seqno != ring->next_seq - 1U ||
        wait.page != fixture->managed_va ||
        wait.access != TU_VM_ACCESS_R) {
        tu_puts("TU U42 WAIT status/seq/expected/page/access=");
        tu_print_hex((u64)(long)status);
        tu_puts("/");
        tu_print_hex(wait.seqno);
        tu_puts("/");
        tu_print_hex(ring->next_seq - 1U);
        tu_puts("/");
        tu_print_hex(wait.page);
        tu_puts("/");
        tu_print_hex(wait.access);
        tu_puts("\n");
        goto done;
    }
    phase = 10;
    if (tu_managed_free(&fixture->owner,
                         fixture->managed) != TU_UAPI_BUSY)
        goto done;
    phase = 11;
    if (tu_managed_gpu_fault_service(&fixture->owner,
                                      fixture->managed,
                                      &wait) != TU_UAPI_OK)
        goto done;
    phase = 12;
    if (drain(fixture))
        goto done;
    phase = 13;
    memset(fixture->bounce.cpu_addr, 0, U42_WORDS * sizeof(u32));
    if (transfer(fixture, 2U, true))
        goto done;
    phase = 14;
    for (u32 lane = 0; lane < U42_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
            0x4000U + lane + fixture->card + 900U + 3U * lane)
            goto done;
    result = 0;
done:
    if (exec && tu_graph_exec_destroy(&fixture->owner, exec) != TU_UAPI_OK)
        result = -1;
    if (graph && tu_graph_destroy(&fixture->owner, graph) != TU_UAPI_OK)
        result = -1;
    if (!result &&
        (tu_managed_cpu_fault(&fixture->owner,
                               fixture->managed_va, false) != TU_UAPI_OK ||
         tu_managed_free(&fixture->owner,
                          fixture->managed) != TU_UAPI_OK))
        result = -1;
    if (!result)
        fixture->managed = 0;
    return result ? fail("managed-replay", fixture->card, (int)phase) : 0;
}

static int queued_exit(TuU40Fixture *fixture)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card].bar[0].addr;
    u64 retired;
    u32 tail;
    int status;

    if (tu_graph_instantiate(&fixture->owner, fixture->graph[0],
                              &fixture->exec) != TU_UAPI_OK ||
        !fixture->exec)
        return fail("exit-instantiate", fixture->card, -1);
    /* Instantiate zeroes private parameter BOs through DMA.  Enqueue must
     * not submit either the active prefix or the queued suffix itself. */
    tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    retired = fixture->exec;
    status = tu_graph_launch(&fixture->owner, fixture->exec,
                              fixture->stream);
    if (status != TU_UAPI_OK)
        return fail("exit-active-launch", fixture->card, status);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("exit-active-enqueue-tail", fixture->card, -1);
    if (tu_stream_progress() != TU_UAPI_OK)
        return fail("exit-active-start", fixture->card, -1);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] == tail)
        return fail("exit-active-submit", fixture->card, -1);
    tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_graph_launch(&fixture->owner, fixture->exec,
                              fixture->stream);
    if (status != TU_UAPI_OK)
        return fail("exit-queued-launch", fixture->card, status);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("exit-queued-enqueue-tail", fixture->card, -1);
    status = tu_stream_cancel_owner(&fixture->owner);
    if (status != TU_UAPI_OK)
        return fail("exit-stream-cancel", fixture->card, status);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("exit-stream-cancel-tail", fixture->card, -1);
    status = tu_graph_drop_owner(&fixture->owner);
    if (status != TU_UAPI_BUSY || tu_stream_owner_quiet(&fixture->owner))
        return fail("exit-active-hold", fixture->card, status);
    for (u32 attempt = 0; attempt < U42_PROGRESS_LIMIT; ++attempt) {
        if (tu_stream_owner_quiet(&fixture->owner))
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("exit-active-progress", fixture->card, -1);
    }
    if (!tu_stream_owner_quiet(&fixture->owner))
        return fail("exit-active-timeout", fixture->card, -1);
    status = tu_graph_drop_owner(&fixture->owner);
    if (status != TU_UAPI_OK)
        return fail("exit-graph-drop", fixture->card, status);
    status = tu_graph_exec_destroy(&fixture->owner, retired);
    if (status != TU_UAPI_STALE)
        return fail("exit-stale", fixture->card, status);
    fixture->exec = 0;
    fixture->graph[0] = fixture->graph[1] = 0;
    return 0;
}

static int cleanup(TuU40Fixture *fixture)
{
    int result = 0;

    if (fixture->exec && tu_graph_exec_destroy(&fixture->owner,
                                                fixture->exec) != TU_UAPI_OK)
        result = -1;
    for (u32 i = 0; i < 2U; ++i)
        if (fixture->graph[i] &&
            tu_graph_destroy(&fixture->owner,
                              fixture->graph[i]) != TU_UAPI_OK)
            result = -1;
    if (fixture->managed) {
        if (tu_managed_cpu_fault(&fixture->owner,
                                  fixture->managed_va, false) != TU_UAPI_OK ||
            tu_managed_free(&fixture->owner,
                             fixture->managed) != TU_UAPI_OK)
            result = -1;
    }
    if (fixture->stream && tu_stream_destroy(&fixture->owner,
                                             fixture->stream) != TU_UAPI_OK)
        result = -1;
    if (fixture->module && tu_module_unload(&fixture->owner,
                                            fixture->module) != TU_UAPI_OK)
        result = -1;
    for (u32 i = 0; i < 4U; ++i) {
        if (fixture->va[i] &&
            tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                             fixture->va[i], U42_PAGE) != TU_UAPI_OK)
            result = -1;
        if (fixture->va[i] &&
            tu_gpuva_release(&fixture->owner, fixture->context,
                              fixture->va[i], U42_PAGE) != TU_UAPI_OK)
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

int tu_test_unit42(void)
{
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuU40Fixture *fixture = &tu_u40_fixture;
        int status;

        memset(fixture, 0, sizeof(*fixture));
        status = setup(fixture, card);
        if (!status)
            status = update_and_replay(fixture);
        if (!status)
            status = managed_replay(fixture);
        if (!status)
            status = queued_exit(fixture);
        if (cleanup(fixture) || status)
            return -1;
    }
    tu_puts("TU U42 CHECK immutable-v1=1 v2=1 busy-banks=1 destroy=1 owner=1 topology=1 managed=1 exit=1\n");
    return 0;
}
