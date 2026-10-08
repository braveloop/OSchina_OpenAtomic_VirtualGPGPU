#include "graph.h"
#include "module.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include <rvos/mmio.h>

#define U39_PROGRESS_LIMIT 20000000U

static TuTask tu_u39_owner;
static const u32 tu_u39_ebreak = 0x00100073U;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U39 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int drain(TuTask *owner, u64 stream, u32 card)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U39_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(owner, stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", card, -1);
    }
    return status == TU_UAPI_OK ? 0 : fail("terminal", card, status);
}

static int boundary(TuTask *owner, u32 card, u64 context, u64 stream,
                    u64 function, u32 nodes, u32 segments)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    u64 graph = 0, exec = 0;
    u32 before, after;
    int status = TU_UAPI_OK;

    if (tu_graph_begin(owner, context, stream) != TU_UAPI_OK)
        return fail("begin", card, (int)nodes);
    for (u32 i = 0; i < nodes; ++i)
        if (tu_graph_capture_kernel(owner, context, stream,
                    function, NULL, 0, 1U, 32U, 0U) != TU_UAPI_OK) {
            status = fail("capture", card, (int)i);
            goto done;
        }
    if (tu_graph_end(owner, stream, &graph) != TU_UAPI_OK || !graph ||
        tu_graph_instantiate(owner, graph, &exec) != TU_UAPI_OK || !exec) {
        status = fail("instantiate", card, (int)nodes);
        goto done;
    }
    before = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_graph_launch(owner, exec, stream) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK) {
        status = fail("submit", card, (int)nodes);
        goto done;
    }
    after = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if ((after + TU_RING_ENTRIES - before) % TU_RING_ENTRIES != segments ||
        drain(owner, stream, card)) {
        status = fail("segment-count", card, (int)nodes);
        goto done;
    }
done:
    if (exec && tu_graph_exec_destroy(owner, exec) != TU_UAPI_OK)
        status = -1;
    if (graph && tu_graph_destroy(owner, graph) != TU_UAPI_OK)
        status = -1;
    return status;
}

static int reset_inflight(TuTask *owner, u32 card, u64 context,
                          u64 stream, u64 function)
{
    TuRing *ring = tu_bo_device_ring(card);
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    u64 graph = 0, exec = 0;
    u32 generation;
    int status = TU_UAPI_NOT_READY;
    int result = -1;

    if (!ring || tu_graph_begin(owner, context, stream) != TU_UAPI_OK)
        return fail("reset-begin", card, -1);
    for (u32 i = 0; i < 65U; ++i)
        if (tu_graph_capture_kernel(owner, context, stream, function,
                                     NULL, 0U, 1U, 32U, 0U) != TU_UAPI_OK)
            goto done;
    if (tu_graph_end(owner, stream, &graph) != TU_UAPI_OK || !graph ||
        tu_graph_instantiate(owner, graph, &exec) != TU_UAPI_OK || !exec ||
        tu_graph_launch(owner, exec, stream) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK)
        goto done;
    generation = regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                     TU_RING_ENTRIES) != 0 ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation + 1U)
        goto done;
    for (u32 attempt = 0; attempt < U39_PROGRESS_LIMIT; ++attempt) {
        if (tu_stream_progress() != TU_UAPI_OK)
            goto done;
        status = tu_stream_query(owner, stream);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_STALE)
        goto done;
    result = 0;
done:
    if (exec && tu_graph_exec_destroy(owner, exec) != TU_UAPI_OK)
        result = -1;
    if (graph && tu_graph_destroy(owner, graph) != TU_UAPI_OK)
        result = -1;
    return result ? fail("reset-inflight", card, status) : 0;
}

/* Malformed outer descriptors must fail before publication. Malformed inner
 * descriptors reach the device and must fault with an exact outer identity. */
static int reject_indirect(u32 card)
{
    TuRing *ring = tu_bo_device_ring(card);
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    DmaBuffer page = {0};
    GPGPUCommand outer = {0};
    GPGPUCommand *inner;
    u64 seq = 0, next_seq;
    u32 tail, generation;
    int result = -1;

    if (!ring || dma_alloc_pages(0, &page) != 0)
        return fail("negative-page", card, -1);
    inner = (GPGPUCommand *)page.cpu_addr;
    outer.version = GPGPU_CMD_VERSION;
    outer.opcode = GPGPU_CMD_INDIRECT;
    outer.kernel_addr = page.phys_addr;
    outer.grid_dim[0] = 1U;
    outer.flags = GPGPU_CMD_FLAG_VM;
    tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    next_seq = ring->next_seq;
    outer.flags |= 1U << 20;
    if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
        TU_UAPI_INVALID)
        goto done;
    outer.flags = GPGPU_CMD_FLAG_VM;
    outer.kernel_addr = page.phys_addr + 1U;
    if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
        TU_UAPI_INVALID)
        goto done;
    outer.kernel_addr = page.phys_addr + TU_DMA_PAGE_BYTES -
                        GPGPU_CMD_SIZE;
    outer.grid_dim[0] = 2U;
    if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
        TU_UAPI_INVALID)
        goto done;
    outer.kernel_addr = page.phys_addr;
    outer.grid_dim[0] = GPGPU_IB_MAX_COMMANDS + 1U;
    if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
        TU_UAPI_INVALID ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
        ring->next_seq != next_seq)
        goto done;
    outer.grid_dim[0] = 1U;
    for (u32 kind = 0; kind < 5U; ++kind) {
        memset(inner, 0, sizeof(*inner));
        inner->version = GPGPU_CMD_VERSION;
        inner->opcode = GPGPU_CMD_DISPATCH;
        inner->flags = GPGPU_CMD_FLAG_VM;
        inner->grid_dim[0] = 1U;
        inner->grid_dim[1] = 1U;
        inner->grid_dim[2] = 1U;
        inner->block_dim[0] = 32U;
        inner->block_dim[1] = 1U;
        inner->block_dim[2] = 1U;
        outer.flags = GPGPU_CMD_FLAG_VM;
        if (kind == 0U)
            inner->opcode = GPGPU_CMD_INDIRECT; /* nested */
        if (kind == 1U)
            inner->seqno = 1U; /* inner must not own a ticket */
        if (kind == 2U)
            inner->flags |= 1U; /* different VM Context */
        if (kind == 3U)
            inner->opcode = GPGPU_CMD_DMA; /* wrong engine */
        if (kind == 4U) {
            outer.flags |= TU_CMD_FLAG_GRAPH_COPY;
            inner->opcode = GPGPU_CMD_DMA;
            inner->flags = 0;
            inner->kernel_addr = page.phys_addr;
            inner->grid_dim[0] = TU_DMA_PAGE_BYTES + 1U;
            inner->grid_dim[1] = 0;
            inner->grid_dim[2] = 0;
            inner->block_dim[0] = 0;
            inner->block_dim[1] = 0;
            inner->block_dim[2] = 0;
        }
        mmio_release();
        if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
            TU_UAPI_OK)
            goto done;
        int status = TU_UAPI_NOT_READY;

        for (u32 attempt = 0; attempt < U39_PROGRESS_LIMIT; ++attempt) {
            status = tu_ring_poll(ring, seq);
            if (status != TU_UAPI_NOT_READY)
                break;
        }
        if (status != TU_UAPI_EXECUTION ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
                GPGPU_ERR_INVALID_CMD)
            goto done;
        generation = regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0 ||
            regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
                generation + 1U ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] != 0)
            goto done;
    }
    result = 0;
done:
    dma_free_pages(&page);
    return result ? fail("negative-indirect", card, result) : 0;
}

static int one_card(u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    static const u32 sizes[5] = {63U, 64U, 65U, 128U, 256U};
    static const u32 segments[5] = {1U, 1U, 2U, 2U, 4U};
    TuTask *owner = &tu_u39_owner;
    u64 context = 0, module = 0, function = 0, stream = 0;
    int result = -1;

    memset(owner, 0, sizeof(*owner));
    owner->slot = 0;
    owner->generation = 0x3900U + card;
    if (tu_context_create(owner, card, &context) != TU_UAPI_OK ||
        tu_module_load(owner, context, &tu_u39_ebreak,
                       sizeof(tu_u39_ebreak), 0U, 0U,
                       &module) != TU_UAPI_OK ||
        tu_module_function_get(owner, module, main_name,
                                &function) != TU_UAPI_OK ||
        tu_stream_create(owner, context, &stream) != TU_UAPI_OK)
        goto done;
    for (u32 i = 0; i < 5U; ++i)
        if (boundary(owner, card, context, stream, function,
                      sizes[i], segments[i]))
            goto done;
    if (reset_inflight(owner, card, context, stream, function))
        goto done;
    result = 0;
done:
    if (tu_graph_drop_owner(owner) != TU_UAPI_OK)
        result = -1;
    if (stream && tu_stream_destroy(owner, stream) != TU_UAPI_OK)
        result = -1;
    if (module && tu_module_unload(owner, module) != TU_UAPI_OK)
        result = -1;
    if (context && tu_context_destroy(owner, context) != TU_UAPI_OK)
        result = -1;
    tu_task_release(owner);
    if (!result && reject_indirect(card))
        result = -1;
    return result ? fail("cleanup", card, result) : 0;
}

int tu_test_unit39(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card))
            return -1;
    tu_puts("TU U39 CHECK ib=1 boundaries=63,64,65,128,256 segments=1,1,2,2,4 malformed=1 reset=1\n");
    return 0;
}
