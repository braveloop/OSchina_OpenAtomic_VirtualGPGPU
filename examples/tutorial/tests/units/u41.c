#include "graph.h"
#include "iommu.h"
#include "module.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include <rvos/mmio.h>

#define U41_PROGRESS_LIMIT 20000000U
#define U41_IOMMU_MAP_SLOTS 128U

static TuTask tu_u39_owner;
static const u32 tu_u39_ebreak = 0x00100073U;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U41 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static u64 read64(volatile u32 *regs, u32 low, u32 high)
{
    u32 first, last, value;

    do {
        first = regs[high / sizeof(u32)];
        value = regs[low / sizeof(u32)];
        last = regs[high / sizeof(u32)];
    } while (first != last);
    return ((u64)last << 32) | value;
}

static int drain(TuTask *owner, u64 stream, u32 card)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U41_PROGRESS_LIMIT; ++attempt) {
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

/* Leave one IOMMU record free: the first IB clone maps, the second cannot.
 * The allocator's LIFO reuse proves both private clone pages were returned. */
static int map_capacity_rollback(TuTask *owner, u32 card, u64 context,
                                  u64 stream, u64 function)
{
    static TuIommuMap *held[U41_IOMMU_MAP_SLOTS - 1U];
    TuRing *ring = tu_bo_device_ring(card);
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    DmaBuffer source = {0}, ib[2] = {{0}}, probe[2] = {{0}};
    DmaBuffer returned[2] = {{0}};
    GPGPUCommand outers[2] = {{0}};
    GPGPUCommand inner = {0};
    TuContext *owned = NULL;
    u64 code_va, iova, probe_pa[2], last_seq = 0x41cafeULL;
    u64 next_seq, published[2], retired[2];
    u32 held_count = 0, tail, context_slot;
    bool might_have_published = false;
    int status = TU_UAPI_EXECUTION, result = -1;

    if (!ring || tu_iommu_live(card) ||
        tu_module_graph_describe(owner, context, function, 0U,
                                  1U, 32U, 0U, &code_va) != TU_UAPI_OK ||
        tu_context_acquire(owner, context, &owned) != TU_UAPI_OK)
        return fail("capacity-preflight", card, -1);
    context_slot = tu_context_slot(owned);
    tu_context_put(owned);
    if (dma_alloc_pages(0, &source) ||
        dma_alloc_pages(0, &ib[0]) ||
        dma_alloc_pages(0, &ib[1]))
        goto done;
    inner.version = GPGPU_CMD_VERSION;
    inner.opcode = GPGPU_CMD_DISPATCH;
    inner.flags = GPGPU_CMD_FLAG_VM | context_slot;
    inner.kernel_addr = code_va;
    inner.kernel_args = code_va;
    inner.grid_dim[0] = inner.grid_dim[1] = inner.grid_dim[2] = 1U;
    inner.block_dim[0] = 32U;
    inner.block_dim[1] = inner.block_dim[2] = 1U;
    for (u32 i = 0; i < 2U; i++) {
        *(GPGPUCommand *)ib[i].cpu_addr = inner;
        outers[i].version = GPGPU_CMD_VERSION;
        outers[i].opcode = GPGPU_CMD_INDIRECT;
        outers[i].kernel_addr = ib[i].phys_addr;
        outers[i].grid_dim[0] = 1U;
        outers[i].flags = GPGPU_CMD_FLAG_VM | context_slot;
    }
    for (u32 i = 0; i < U41_IOMMU_MAP_SLOTS - 1U; i++) {
        if (tu_iommu_map(card, source.phys_addr, GPGPU_CMD_SIZE,
                         false, &held[i], &iova))
            goto done;
        held_count++;
    }
    if (tu_iommu_live(card) != U41_IOMMU_MAP_SLOTS - 1U ||
        dma_alloc_pages(0, &probe[0]) ||
        dma_alloc_pages(0, &probe[1]))
        goto done;
    probe_pa[0] = probe[0].phys_addr;
    probe_pa[1] = probe[1].phys_addr;
    dma_free_pages(&probe[0]);
    dma_free_pages(&probe[1]);
    tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    next_seq = ring->next_seq;
    for (u32 engine = 0; engine < 2U; engine++) {
        published[engine] = ring->published_engine[engine];
        retired[engine] = ring->retired_engine[engine];
    }
    mmio_release();
    status = tu_ring_submit_graph_batch(ring, outers, 2U, &last_seq);
    might_have_published = ring->tail != tail ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
        ring->next_seq != next_seq;
    if (status != TU_UAPI_BUSY || might_have_published ||
        last_seq != 0x41cafeULL ||
        tu_iommu_live(card) != U41_IOMMU_MAP_SLOTS - 1U ||
        ring->published_engine[0] != published[0] ||
        ring->published_engine[1] != published[1] ||
        ring->retired_engine[0] != retired[0] ||
        ring->retired_engine[1] != retired[1] ||
        dma_alloc_pages(0, &returned[0]) ||
        dma_alloc_pages(0, &returned[1]) ||
        returned[0].phys_addr != probe_pa[1] ||
        returned[1].phys_addr != probe_pa[0])
        goto done;
    dma_free_pages(&returned[1]);
    dma_free_pages(&returned[0]);
    for (u32 i = held_count; i; i--) {
        if (tu_iommu_unmap(held[i - 1U]))
            tu_iommu_failstop("U41 capacity unmap");
        held[i - 1U] = NULL;
    }
    held_count = 0;
    if (tu_iommu_live(card) ||
        boundary(owner, card, context, stream, function, 2U, 1U))
        goto done;
    result = 0;
done:
    if (might_have_published &&
        tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                     TU_RING_ENTRIES))
        tu_iommu_failstop("U41 capacity reset acknowledgment");
    for (u32 i = held_count; i; i--)
        if (tu_iommu_unmap(held[i - 1U]))
            tu_iommu_failstop("U41 capacity cleanup unmap");
    for (u32 i = 0; i < 2U; i++) {
        dma_free_pages(&returned[i]);
        dma_free_pages(&probe[i]);
        dma_free_pages(&ib[i]);
    }
    dma_free_pages(&source);
    return result ? fail("capacity-rollback", card, status) : 0;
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
    for (u32 attempt = 0; attempt < U41_PROGRESS_LIMIT; ++attempt) {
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

/* Trusted batches reject malformed inner commands before publication. The
 * raw wire probe separately exercises device rejection through an IB IOVA. */
static int reject_indirect(u32 card)
{
    TuRing *ring = tu_bo_device_ring(card);
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    DmaBuffer page = {0};
    TuIommuMap *raw_map = NULL;
    GPGPUCommand outer = {0};
    GPGPUCommand *inner;
    u64 seq = 0, next_seq, iova;
    u32 tail, generation, maps_before;
    bool raw_published = false;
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
    maps_before = tu_iommu_live(card);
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
        ring->next_seq != next_seq ||
        tu_iommu_live(card) != maps_before)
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
        outer.kernel_addr = page.phys_addr;
        outer.seqno = 0;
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
        tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
        next_seq = ring->next_seq;
        maps_before = tu_iommu_live(card);
        if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
                TU_UAPI_INVALID ||
            regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
            ring->next_seq != next_seq ||
            tu_iommu_live(card) != maps_before)
            goto done;
        if (tu_iommu_map(card, page.phys_addr, GPGPU_CMD_SIZE,
                         false, &raw_map, &iova) ||
            tu_iommu_live(card) != maps_before + 1U)
            goto done;
        u32 engine = outer.flags & TU_CMD_FLAG_GRAPH_COPY ?
                     TU_ENGINE_COPY : TU_ENGINE_COMPUTE;

        if (ring->published_engine[engine] == ~(u64)0)
            goto done;
        outer.kernel_addr = iova;
        outer.flags |= TU_CMD_FLAG_ORDERED;
        outer.seqno = ring->next_seq++;
        seq = outer.seqno;
        ++ring->published_engine[engine];
        *((volatile GPGPUCommand *)(ring->card->bar[2].addr +
            ring->offset +
            (ring->tail & (ring->entries - 1U)) * GPGPU_CMD_SIZE)) = outer;
        mmio_release();
        raw_published = true;
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] = ++ring->tail;
        regs[GPGPU_REG_RING_CTRL / sizeof(u32)] = GPGPU_RING_ENABLE;
        mmio_mb();
        *(volatile u32 *)ring->card->bar[4].addr = 1U;
        int status = TU_UAPI_NOT_READY;

        for (u32 attempt = 0; attempt < U41_PROGRESS_LIMIT; ++attempt) {
            status = tu_ring_poll(ring, seq);
            if (status != TU_UAPI_NOT_READY)
                break;
        }
        if (status != TU_UAPI_EXECUTION ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
                GPGPU_ERR_INVALID_CMD ||
            read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                   GPGPU_REG_FAULT_SEQ_HI) != seq ||
            read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                   GPGPU_REG_COMPLETED_SEQ_HI) >= seq ||
            tu_iommu_live(card) != maps_before + 1U)
            goto done;
        generation = regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0)
            goto done;
        raw_published = false; /* Reset ACK joins workers before raw unmap. */
        if (regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
                generation + 1U ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] != 0)
            goto done;
        if (tu_iommu_unmap(raw_map))
            tu_iommu_failstop("U41 raw IB unmap");
        raw_map = NULL;
        if (tu_iommu_live(card) != maps_before)
            goto done;
    }
    result = 0;
done:
    if (raw_map) {
        if (raw_published &&
            tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0)
            tu_iommu_failstop("U41 raw IB reset acknowledgment");
        if (tu_iommu_unmap(raw_map))
            tu_iommu_failstop("U41 raw IB unmap");
    }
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
    if (map_capacity_rollback(owner, card, context, stream, function))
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

int tu_test_unit41(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card))
            return -1;
    tu_puts("TU U41 CHECK ib=1 boundaries=63,64,65,128,256 segments=1,1,2,2,4 malformed=1 reset=1\n");
    return 0;
}
