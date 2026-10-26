#include "bo.h"
#include "context.h"
#include "copy.h"
#include "iommu.h"
#include "pin.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include "uapi.h"
#include <rvos/mmio.h>
#include <rvos/os.h>

#define U36_INPUT 0x40000ULL
#define U36_INPUT_BYTES 0x100000ULL
#define U36_OUTPUT 0x150000ULL
#define U36_ARGS 0x160000ULL
#define U36_CODE 0x170000ULL
#define U36_COPY 0x180000ULL
#define U36_FAULT 0x190000ULL
#define U36_FAULT_USER_VA 0x930000ULL
#define U36_COPY_OFFSET 53U
#define U36_PAGE 4096U
#define U36_RESULTS 512U
#define U36_LIMIT 20000000U
#define U36_ROUNDS 4U

extern const u8 tu_gpu_u36_reduce_start[], tu_gpu_u36_reduce_end[];
extern const u8 tu_gpu_worker_fault_start[], tu_gpu_worker_fault_end[];

typedef struct TuU27Peer {
    TuTask owner;
    u64 context;
    u64 bo;
    u32 generation;
} TuU27Peer;

typedef struct TuU27Fixture {
    DmaBuffer page;
    TuRing *ring;
    TuU27Peer peers[TU_CARD_COUNT];
    u32 initial_generation[TU_CARD_COUNT];
    u64 initial_free[TU_CARD_COUNT];
} TuU27Fixture;

static TuU27Fixture tu_u27_fixture;
static u8 tu_u27_fault_output[U36_PAGE];
static TuTask tu_u27_fault_owner;

static int fail(const char *phase, int status)
{
    tu_puts("TU U36 FAIL phase=");
    tu_puts(phase);
    tu_puts(" status=");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static volatile u32 *regs(u32 card)
{
    return (volatile u32 *)tu_devices[card].bar[0].addr;
}

static u64 read64(volatile u32 *mmio, u32 low, u32 high)
{
    u32 first, last, part;

    do {
        first = mmio[high / sizeof(u32)];
        part = mmio[low / sizeof(u32)];
        last = mmio[high / sizeof(u32)];
    } while (first != last);
    return (u64)part | ((u64)last << 32);
}

static u32 reset_generation(u32 card)
{
    return regs(card)[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
}

static u32 input_word(u32 index)
{
    return 29U + index * 3U;
}

static u32 expected_sum(u32 lane)
{
    return 512U * (29U + lane * 512U * 3U) +
           3U * 511U * 512U / 2U;
}

static int transfer_bo(TuTask *owner, u64 context, u64 bo,
                       DmaBuffer *page, bool from_vram)
{
    TuBoTransfer transfer = {0};
    int status = tu_bo_transfer_begin(owner, context, bo, 0U,
                                      page->phys_addr, U36_PAGE,
                                      from_vram, &transfer);

    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_transfer_wait(&transfer);
    if (!transfer.quiet)
        return TU_UAPI_EXECUTION;
    tu_bo_transfer_end(&transfer);
    return status;
}

static int setup_peers(TuU27Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU27Peer *peer = &fixture->peers[card];
        u32 *words = fixture->page.cpu_addr;

        peer->owner.slot = 1U;
        peer->owner.generation = 0x2900U + card;
        if (tu_context_create(&peer->owner, card,
                               &peer->context) != TU_UAPI_OK ||
            tu_bo_create(&peer->owner, peer->context,
                          65536U, &peer->bo) != TU_UAPI_OK)
            return fail("peer-create", (int)card);
        for (u32 i = 0; i < U36_PAGE / sizeof(u32); ++i)
            words[i] = 0x29000000U + card * 4099U + i * 7U;
        if (transfer_bo(&peer->owner, peer->context, peer->bo,
                        &fixture->page, false) != TU_UAPI_OK)
            return fail("peer-seed", (int)card);
        peer->generation = reset_generation(card);
    }
    return 0;
}

static int check_peers(TuU27Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU27Peer *peer = &fixture->peers[card];
        u32 *words = fixture->page.cpu_addr;

        if (reset_generation(card) != peer->generation ||
            transfer_bo(&peer->owner, peer->context, peer->bo,
                        &fixture->page, true) != TU_UAPI_OK)
            return fail("peer-state", (int)card);
        for (u32 i = 0; i < U36_PAGE / sizeof(u32); ++i)
            if (words[i] != 0x29000000U + card * 4099U + i * 7U)
                return fail("peer-value", (int)card);
    }
    return 0;
}

static int release_peers(TuU27Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU27Peer *peer = &fixture->peers[card];

        if (tu_bo_destroy(&peer->owner, peer->context,
                           peer->bo) != TU_UAPI_OK ||
            tu_context_destroy(&peer->owner,
                                peer->context) != TU_UAPI_OK)
            return fail("peer-release", (int)card);
        tu_task_release(&peer->owner);
    }
    return 0;
}

static int check_cleanup(TuU27Fixture *fixture)
{
    if (reset_generation(0U) != fixture->initial_generation[0U] + 1U)
        return fail("target-reset-generation", -1);
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_free_bytes(card) != fixture->initial_free[card] ||
            (card && reset_generation(card) !=
                     fixture->initial_generation[card]))
            return fail("final-capacity-peer-generation", (int)card);
    return 0;
}

static int load_raw_fixture(TuU27Fixture *fixture)
{
    u64 code_bytes = (u64)(tu_gpu_u36_reduce_end -
                            tu_gpu_u36_reduce_start);
    u32 *words = fixture->page.cpu_addr;

    if (!code_bytes || code_bytes > U36_PAGE || (code_bytes & 3U) ||
        tu_dispatch_upload(fixture->ring, U36_CODE,
                            tu_gpu_u36_reduce_start,
                            (u32)code_bytes) != 0)
        return fail("code-upload", -1);
    words[0] = (u32)U36_INPUT;
    words[1] = (u32)U36_OUTPUT;
    if (tu_dma_transfer(fixture->ring, fixture->page.phys_addr,
                        U36_ARGS, 2U * sizeof(u32), false) != 0)
        return fail("args-upload", -1);
    for (u32 page = 0; page < U36_INPUT_BYTES / U36_PAGE; ++page) {
        for (u32 i = 0; i < U36_PAGE / sizeof(u32); ++i)
            words[i] = input_word(page * (U36_PAGE / sizeof(u32)) + i);
        if (tu_dma_transfer(fixture->ring, fixture->page.phys_addr,
                            U36_INPUT + (u64)page * U36_PAGE,
                            U36_PAGE, false) != 0)
            return fail("input-upload", (int)page);
    }
    for (u32 i = 0; i < U36_PAGE; ++i)
        ((u8 *)fixture->page.cpu_addr)[i] = 0xa7U;
    if (tu_dma_transfer(fixture->ring, fixture->page.phys_addr,
                        U36_OUTPUT, U36_PAGE, false) != 0)
        return fail("output-seed", -1);
    for (u32 i = 0; i < U36_PAGE; ++i)
        ((u8 *)fixture->page.cpu_addr)[i] = 0x5dU;
    for (u32 page = 0; page < 2U; ++page)
        if (tu_dma_transfer(fixture->ring, fixture->page.phys_addr,
                            U36_COPY + (u64)page * U36_PAGE,
                            U36_PAGE, false) != 0)
            return fail("copy-guard", (int)page);
    return 0;
}

static GPGPUCommand compute_command(void)
{
    GPGPUCommand command = {0};

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.kernel_addr = U36_CODE;
    command.kernel_args = U36_ARGS;
    command.grid_dim[0] = 16U;
    command.grid_dim[1] = 1U;
    command.grid_dim[2] = 1U;
    command.block_dim[0] = 32U;
    command.block_dim[1] = 1U;
    command.block_dim[2] = 1U;
    return command;
}

static GPGPUCommand copy_command(const TuU27Fixture *fixture)
{
    GPGPUCommand command = {0};

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = fixture->page.phys_addr;
    command.kernel_args = U36_COPY + U36_COPY_OFFSET;
    command.grid_dim[0] = U36_PAGE;
    return command;
}

static int read_trace(const TuU27Fixture *fixture, u32 engine,
                      const TuEngineTicket *ticket, TuEngineTrace *trace)
{
    volatile u32 *mmio = regs(0U);
    u32 at = engine == TU_ENGINE_COPY ?
             TU_REG_COPY_TRACE : TU_REG_COMPUTE_TRACE;
    u32 words[TU_ENGINE_TRACE_BYTES / sizeof(u32)];
    u64 first, last;

    if (!ticket || ticket->engine != engine)
        return TU_UAPI_INVALID;
    first = read64(mmio, at, at + 4U);
    if (!first || (first & 1U))
        return TU_UAPI_NOT_READY;
    mmio_acquire();
    for (u32 i = 0; i < TU_ENGINE_TRACE_BYTES / sizeof(u32); ++i)
        words[i] = mmio[at / sizeof(u32) + i];
    mmio_acquire();
    last = read64(mmio, at, at + 4U);
    if (first != last ||
        ((u64)words[0] | ((u64)words[1] << 32)) != first)
        return TU_UAPI_NOT_READY;
    trace->stamp = first;
    trace->reset_generation = words[2];
    trace->engine = words[3];
    trace->engine_seq = (u64)words[4] | ((u64)words[5] << 32);
    trace->global_seq = (u64)words[6] | ((u64)words[7] << 32);
    trace->begin_ns = (u64)words[8] | ((u64)words[9] << 32);
    trace->end_ns = (u64)words[10] | ((u64)words[11] << 32);
    trace->status = words[12];
    if (trace->reset_generation != ticket->reset_generation ||
        trace->engine != engine ||
        trace->engine_seq != ticket->engine_seq ||
        trace->global_seq != ticket->global_seq ||
        words[13] || words[14] || words[15])
        return TU_UAPI_STALE;
    return TU_UAPI_OK;
}

static int wait_window_quiet(void)
{
    volatile u32 *mmio = regs(0U);

    for (u32 attempt = 0; attempt < U36_LIMIT; ++attempt)
        if (mmio[TU_REG_ENGINE_WINDOW_USED / sizeof(u32)] == 0U)
            return 0;
    return -1;
}

static int check_raw_results(TuU27Fixture *fixture)
{
    u32 *words;

    if (tu_dma_transfer(fixture->ring, fixture->page.phys_addr,
                        U36_OUTPUT, U36_PAGE, true) != 0)
        return fail("result-read", -1);
    words = fixture->page.cpu_addr;
    for (u32 lane = 0; lane < U36_RESULTS; ++lane)
        if (words[lane] != expected_sum(lane))
            return fail("result-value", (int)lane);
    for (u32 i = U36_RESULTS * sizeof(u32); i < U36_PAGE; ++i)
        if (((u8 *)fixture->page.cpu_addr)[i] != 0xa7U)
            return fail("result-guard", (int)i);
    for (u32 page = 0; page < U36_INPUT_BYTES / U36_PAGE; ++page) {
        if (tu_dma_transfer(fixture->ring, fixture->page.phys_addr,
                            U36_INPUT + (u64)page * U36_PAGE,
                            U36_PAGE, true) != 0)
            return fail("input-read", (int)page);
        for (u32 i = 0; i < U36_PAGE / sizeof(u32); ++i)
            if (words[i] != input_word(page *
                (U36_PAGE / sizeof(u32)) + i))
                return fail("input-value", (int)page);
    }
    return 0;
}

static int check_raw_copy(TuU27Fixture *fixture)
{
    for (u32 page = 0; page < 2U; ++page) {
        if (tu_dma_transfer(fixture->ring, fixture->page.phys_addr,
                            U36_COPY + (u64)page * U36_PAGE,
                            U36_PAGE, true) != 0)
            return fail("copy-read", (int)page);
        for (u32 i = 0; i < U36_PAGE; ++i) {
            u32 byte = page * U36_PAGE + i;
            u8 expected = byte >= U36_COPY_OFFSET &&
                byte - U36_COPY_OFFSET < U36_PAGE ?
                (u8)(0x29U + (byte - U36_COPY_OFFSET) * 7U) : 0x5dU;

            if (((u8 *)fixture->page.cpu_addr)[i] != expected)
                return fail("copy-value", (int)byte);
        }
    }
    return 0;
}

static int overlap_round(TuU27Fixture *fixture, bool *observed)
{
    GPGPUCommand compute = compute_command();
    GPGPUCommand copy = copy_command(fixture);
    TuEngineTicket compute_ticket = {0}, copy_ticket = {0};
    TuEngineTrace compute_trace = {0}, copy_trace = {0};
    u32 overlap_before = regs(0U)[TU_REG_ENGINE_OVERLAP_COUNT /
                                   sizeof(u32)];
    int status;

    for (u32 i = 0; i < U36_PAGE; ++i)
        ((u8 *)fixture->page.cpu_addr)[i] =
            (u8)(0x29U + i * 7U);
    status = tu_ring_submit_engine(fixture->ring, &compute,
                                    &compute_ticket);
    if (status != TU_UAPI_OK ||
        compute_ticket.engine != TU_ENGINE_COMPUTE ||
        compute_ticket.reset_generation != reset_generation(0U))
        return fail("compute-submit", status);
    status = tu_ring_submit_engine(fixture->ring, &copy, &copy_ticket);
    if (status != TU_UAPI_OK ||
        copy_ticket.engine != TU_ENGINE_COPY ||
        copy_ticket.reset_generation != compute_ticket.reset_generation ||
        copy_ticket.global_seq <= compute_ticket.global_seq)
        return fail("copy-submit", status);
    for (u32 attempt = 0; attempt < U36_LIMIT; ++attempt) {
        status = tu_ring_poll_engine(fixture->ring, &copy_ticket);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK)
        return fail("copy-poll", status);
    for (u32 attempt = 0; attempt < U36_LIMIT; ++attempt) {
        status = tu_ring_poll_engine(fixture->ring, &compute_ticket);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK)
        return fail("compute-poll", status);
    if (read_trace(fixture, TU_ENGINE_COMPUTE,
                   &compute_ticket, &compute_trace) != TU_UAPI_OK ||
        read_trace(fixture, TU_ENGINE_COPY,
                   &copy_ticket, &copy_trace) != TU_UAPI_OK ||
        compute_trace.status != TU_ENGINE_TRACE_DONE ||
        copy_trace.status != TU_ENGINE_TRACE_DONE ||
        !compute_trace.begin_ns || !copy_trace.begin_ns ||
        compute_trace.end_ns <= compute_trace.begin_ns ||
        copy_trace.end_ns <= copy_trace.begin_ns)
        return fail("trace-terminal", -1);
    if (copy_trace.end_ns < compute_trace.end_ns &&
        compute_trace.begin_ns < copy_trace.end_ns &&
        copy_trace.begin_ns < compute_trace.end_ns &&
        regs(0U)[TU_REG_ENGINE_OVERLAP_COUNT / sizeof(u32)] >
            overlap_before)
        *observed = true;
    if (wait_window_quiet() || check_raw_results(fixture) ||
        check_raw_copy(fixture))
        return fail("overlap-values", -1);
    return 0;
}

static int window_pressure(TuU27Fixture *fixture)
{
    GPGPUCommand compute = compute_command();
    GPGPUCommand copy = copy_command(fixture);
    volatile u32 *mmio = regs(0U);
    TuEngineTicket tickets[TU_ENGINE_WINDOW_CAPACITY];
    bool witnessed = false;

    for (u32 round = 0; round < U36_ROUNDS && !witnessed; ++round) {
        TuEngineTicket extra = {.reset_generation = 0x29a5U,
                                .engine = 0x29a5U,
                                .engine_seq = 0x29a5U,
                                .global_seq = 0x29a5U};
        u32 accepted = 0;

        for (u32 i = 0; i < U36_PAGE; ++i)
            ((u8 *)fixture->page.cpu_addr)[i] =
                (u8)(0x29U + i * 7U);

        for (u32 i = 0; i < TU_ENGINE_WINDOW_CAPACITY; ++i) {
            bool submitted = false;

            for (u32 attempt = 0; attempt < U36_LIMIT; ++attempt) {
                u32 tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
                u64 published = fixture->ring->published_engine[
                    TU_ENGINE_COMPUTE];
                int status = tu_ring_submit_engine(fixture->ring, &compute,
                                                    &tickets[i]);

                if (status == TU_UAPI_OK) {
                    submitted = true;
                    ++accepted;
                    break;
                }
                if (status != TU_UAPI_BUSY ||
                    mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
                    fixture->ring->published_engine[
                        TU_ENGINE_COMPUTE] != published)
                    return fail("physical-backpressure", status);
            }
            if (!submitted)
                return fail("window-fill-timeout", (int)i);
        }
        if (mmio[TU_REG_ENGINE_WINDOW_HIGH_WATER / sizeof(u32)] ==
                TU_ENGINE_WINDOW_CAPACITY &&
            (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] -
                  mmio[GPGPU_REG_RING_HEAD / sizeof(u32)]) <
                fixture->ring->entries) {
            u32 tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
            u64 count = read64(mmio, TU_REG_COPY_ACCEPTED_LO,
                                TU_REG_COPY_ACCEPTED_HI);
            u64 stamp = read64(mmio, TU_REG_COPY_TRACE,
                                TU_REG_COPY_TRACE + sizeof(u32));
            int status = tu_ring_submit_engine(fixture->ring, &copy,
                                                &extra);

            if (status == TU_UAPI_BUSY) {
                if (mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
                    read64(mmio, TU_REG_COPY_ACCEPTED_LO,
                           TU_REG_COPY_ACCEPTED_HI) != count ||
                    read64(mmio, TU_REG_COPY_TRACE,
                           TU_REG_COPY_TRACE + sizeof(u32)) != stamp ||
                    extra.reset_generation != 0x29a5U ||
                    extra.engine != 0x29a5U ||
                    extra.engine_seq != 0x29a5U ||
                    extra.global_seq != 0x29a5U)
                    return fail("window-reject-mutated", -1);
                witnessed = true;
            } else if (status != TU_UAPI_OK)
                return fail("window-probe", status);
        }
        for (u32 i = 0; i < accepted; ++i) {
            int status = TU_UAPI_NOT_READY;

            for (u32 attempt = 0; attempt < U36_LIMIT; ++attempt) {
                status = tu_ring_poll_engine(fixture->ring, &tickets[i]);
                if (status != TU_UAPI_NOT_READY)
                    break;
            }
            if (status != TU_UAPI_OK)
                return fail("window-drain", status);
        }
        if (extra.engine == TU_ENGINE_COPY) {
            int status = TU_UAPI_NOT_READY;

            for (u32 attempt = 0; attempt < U36_LIMIT; ++attempt) {
                status = tu_ring_poll_engine(fixture->ring, &extra);
                if (status != TU_UAPI_NOT_READY)
                    break;
            }
            if (status != TU_UAPI_OK)
                return fail("window-probe-drain", status);
        }
        if (wait_window_quiet() || check_raw_results(fixture) ||
            (extra.engine == TU_ENGINE_COPY &&
             check_raw_copy(fixture)))
            return fail("window-results", -1);
    }
    if (!witnessed)
        return fail("window-eight-not-observed", -1);
    return 0;
}

static int ordered_barrier(TuU27Fixture *fixture)
{
    GPGPUCommand compute = compute_command();
    GPGPUCommand copy = copy_command(fixture);
    volatile u32 *mmio = regs(0U);

    for (u32 round = 0; round < 16U; ++round) {
        TuEngineTicket compute_ticket = {0}, copy_ticket = {0};
        TuEngineTrace compute_trace = {0}, copy_trace = {0};
        u64 copy_accepted, copy_seq = 0;
        bool began = false;
        int status;

        for (u32 i = 0; i < U36_PAGE; ++i)
            ((u8 *)fixture->page.cpu_addr)[i] =
                (u8)(0x29U + i * 7U);
        copy_accepted = read64(mmio, TU_REG_COPY_ACCEPTED_LO,
                                TU_REG_COPY_ACCEPTED_HI);
        status = tu_ring_submit_engine(fixture->ring, &compute,
                                        &compute_ticket);
        if (status != TU_UAPI_OK)
            return fail("ordered-compute-submit", status);
        for (u32 attempt = 0; attempt < U36_LIMIT; ++attempt) {
            status = read_trace(fixture, TU_ENGINE_COMPUTE,
                                &compute_ticket, &compute_trace);
            if (status == TU_UAPI_OK &&
                compute_trace.status == TU_ENGINE_TRACE_RUNNING &&
                compute_trace.begin_ns && !compute_trace.end_ns) {
                began = true;
                break;
            }
            status = tu_ring_poll_engine(fixture->ring, &compute_ticket);
            if (status != TU_UAPI_NOT_READY)
                break;
        }
        if (began) {
            if (tu_ring_submit(fixture->ring, &copy, &copy_seq) != 0)
                return fail("ordered-copy-submit", -1);
            copy_ticket = (TuEngineTicket){
                .reset_generation = compute_ticket.reset_generation,
                .engine = TU_ENGINE_COPY,
                .engine_seq = copy_accepted + 1U,
                .global_seq = copy_seq};
        }
        for (u32 attempt = 0; attempt < U36_LIMIT; ++attempt) {
            status = tu_ring_poll_engine(fixture->ring, &compute_ticket);
            if (status != TU_UAPI_NOT_READY)
                break;
        }
        if (status != TU_UAPI_OK)
            return fail("ordered-compute-timeout", status);
        if (copy_seq &&
            (tu_ring_wait(fixture->ring, copy_seq) != 0 ||
             read_trace(fixture, TU_ENGINE_COMPUTE,
                        &compute_ticket, &compute_trace) != TU_UAPI_OK ||
             read_trace(fixture, TU_ENGINE_COPY,
                        &copy_ticket, &copy_trace) != TU_UAPI_OK ||
             compute_trace.status != TU_ENGINE_TRACE_DONE ||
             copy_trace.status != TU_ENGINE_TRACE_DONE ||
             !compute_trace.begin_ns ||
             compute_trace.end_ns <= compute_trace.begin_ns ||
             copy_trace.begin_ns < compute_trace.end_ns ||
             copy_trace.end_ns < copy_trace.begin_ns ||
             check_raw_copy(fixture)))
            return fail("ordered-terminal", -1);
        if (check_raw_results(fixture))
            return fail("ordered-values", -1);
        if (copy_seq)
            return 0;
    }
    return fail("ordered-running-not-observed", -1);
}

static int active_worker_fault(TuU27Fixture *fixture)
{
    u64 code_bytes = (u64)(tu_gpu_worker_fault_end -
                            tu_gpu_worker_fault_start);
    volatile u32 *mmio = regs(0U);
    volatile u8 *vram = (volatile u8 *)tu_devices[0].bar[2].addr;
    TuTask *owner = &tu_u27_fault_owner;
    GPGPUCommand command = compute_command();
    TuEngineTicket copy_ticket = {0}, fault_ticket = {0};
    TuEngineTrace trace = {0};
    TuCopyAsync copy = {0};
    TuBo *mapped = NULL;
    u64 root = 0, physical = 0, context = 0, bo = 0, pin = 0;
    u64 job = 0, vram_offset = 0, copy_ordinal, copy_seq;
    u32 generation = reset_generation(0U), tail, device = ~0U;
    u32 maps_before;
    int status = TU_UAPI_NOT_READY, copy_result = TU_UAPI_NOT_READY;

    if (!code_bytes || code_bytes > U36_PAGE || (code_bytes & 3U))
        return fail("fault-code-shape", -1);
    owner->slot = 0U;
    owner->generation = 0x29f0U;
    if (tu_task_allocate_page(owner, TU_PAGE_TABLE, &root) != 0)
        return fail("fault-root", -1);
    owner->user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(owner, TU_PAGE_USER, &physical) != 0 ||
        tu_task_map_page(owner, U36_FAULT_USER_VA, physical,
                         PTE_U | PTE_R | PTE_W) != 0)
        return fail("fault-user-page", -1);
    for (u32 byte = 0; byte < U36_PAGE; ++byte)
        ((u8 *)physical)[byte] = (u8)(0x29U + byte * 7U);
    if (tu_context_create(owner, 0U, &context) != TU_UAPI_OK ||
        tu_bo_create(owner, context, 65536U, &bo) != TU_UAPI_OK ||
        tu_pin_register(owner, U36_FAULT_USER_VA, U36_PAGE,
                        TU_HOST_ACCESS_READ, &pin) != TU_UAPI_OK ||
        tu_dispatch_upload(fixture->ring, U36_FAULT,
                            tu_gpu_worker_fault_start,
                            (u32)code_bytes) != 0)
        return fail("fault-resource-setup", -1);
    u32 *args = fixture->page.cpu_addr;

    args[0] = (u32)U36_INPUT;
    args[1] = (u32)U36_OUTPUT;
    args[2] = 33U;
    args[3] = 32U;
    if (tu_dma_transfer(fixture->ring, fixture->page.phys_addr,
                        U36_ARGS, 4U * sizeof(u32), false) != 0)
        return fail("fault-args-upload", -1);
    copy.header.version = TU_UAPI_VERSION;
    copy.header.size = sizeof(copy);
    copy.context = context;
    copy.pin = pin;
    copy.bo = bo;
    copy.bytes = U36_PAGE;
    copy.direction = TU_BO_COPY_H2D;
    if (tu_copy_job_prepare(owner, &copy, &job,
                            &device) != TU_UAPI_OK ||
        device != 0U)
        return fail("fault-copy-prepare", (int)device);
    maps_before = tu_iommu_live(0U);
    copy_ordinal = fixture->ring->published_engine[TU_ENGINE_COPY];
    copy_seq = fixture->ring->next_seq;
    status = tu_copy_job_start(job);
    if (status != TU_UAPI_OK ||
        fixture->ring->published_engine[TU_ENGINE_COPY] !=
            copy_ordinal + 1U ||
        fixture->ring->next_seq != copy_seq + 1U ||
        tu_iommu_live(0U) <= maps_before)
        return fail("fault-copy-start", status);
    copy_ticket = (TuEngineTicket){.reset_generation = generation,
                                   .engine = TU_ENGINE_COPY,
                                   .engine_seq = copy_ordinal + 1U,
                                   .global_seq = copy_seq};
    if (tu_pin_unregister(owner, pin) != TU_UAPI_BUSY ||
        tu_bo_destroy(owner, context, bo) != TU_UAPI_BUSY ||
        tu_context_destroy(owner, context) != TU_UAPI_BUSY)
        return fail("fault-copy-live-holds", -1);
    command.kernel_addr = U36_FAULT;
    command.grid_dim[0] = 2U;
    command.block_dim[0] = 32U;
    command.shared_mem_size = 4096U;
    status = tu_ring_submit_engine(fixture->ring, &command,
                                    &fault_ticket);
    if (status != TU_UAPI_OK ||
        fault_ticket.engine != TU_ENGINE_COMPUTE ||
        fault_ticket.reset_generation != generation ||
        fault_ticket.global_seq <= copy_ticket.global_seq)
        return fail("fault-submit", status);
    for (u32 attempt = 0; attempt < U36_LIMIT; ++attempt) {
        status = tu_ring_poll_engine(fixture->ring, &fault_ticket);
        if (status == TU_UAPI_NOT_READY &&
            (mmio[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
             (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY)) ==
                (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY) &&
            tu_copy_job_poll(job) == TU_UAPI_NOT_READY &&
            (tu_pin_unregister(owner, pin) != TU_UAPI_BUSY ||
             tu_bo_destroy(owner, context, bo) != TU_UAPI_BUSY ||
             tu_context_destroy(owner, context) != TU_UAPI_BUSY ||
             reset_generation(0U) != generation))
            return fail("fault-unquiet-holds", -1);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_EXECUTION ||
        read_trace(fixture, TU_ENGINE_COMPUTE,
                   &fault_ticket, &trace) != TU_UAPI_OK ||
        trace.status != TU_ENGINE_TRACE_FAILED ||
        !trace.begin_ns || trace.end_ns < trace.begin_ns ||
        mmio[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
            GPGPU_ERR_KERNEL_FAULT ||
        read64(mmio, GPGPU_REG_FAULT_SEQ_LO,
               GPGPU_REG_FAULT_SEQ_HI) != fault_ticket.global_seq ||
        read64(mmio, GPGPU_REG_COMPLETED_SEQ_LO,
               GPGPU_REG_COMPLETED_SEQ_HI) >= fault_ticket.global_seq ||
        mmio[TU_REG_ENGINE_WINDOW_USED / sizeof(u32)] == 0U ||
        tu_iommu_live(0U) != maps_before)
        return fail("fault-worker-evidence", status);
    for (u32 attempt = 0; attempt < U36_LIMIT; ++attempt) {
        copy_result = tu_copy_job_poll(job);
        if (copy_result != TU_UAPI_NOT_READY)
            break;
    }
    if ((copy_result != TU_UAPI_OK &&
         copy_result != TU_UAPI_EXECUTION) ||
        (copy_result == TU_UAPI_OK &&
         read64(mmio, TU_REG_COPY_DONE_LO,
                TU_REG_COPY_DONE_HI) < copy_ticket.engine_seq) ||
        (copy_result == TU_UAPI_EXECUTION &&
         !mmio[GPGPU_REG_ERROR_STATUS / sizeof(u32)]) ||
        mmio[TU_REG_ENGINE_BUSY / sizeof(u32)] != 0U ||
        (mmio[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
         (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY)) !=
            GPGPU_STATUS_ERROR ||
        tu_pin_unregister(owner, pin) != TU_UAPI_BUSY ||
        tu_bo_destroy(owner, context, bo) != TU_UAPI_BUSY ||
        tu_context_destroy(owner, context) != TU_UAPI_BUSY)
        return fail("fault-copy-terminal-holds", copy_result);
    if (copy_result == TU_UAPI_OK) {
        if (tu_bo_map_acquire(owner, context, bo, 0U, 65536U,
                              &mapped, &vram_offset) != TU_UAPI_OK)
            return fail("fault-copy-map", -1);
        for (u32 byte = 0; byte < U36_PAGE; ++byte)
            if (vram[vram_offset + byte] !=
                (u8)(0x29U + byte * 7U)) {
                tu_bo_map_release(mapped);
                return fail("fault-copy-value", (int)byte);
            }
        tu_bo_map_release(mapped);
    }
    status = TU_UAPI_NOT_READY;
    if (tu_copy_job_reap(job, &status) != TU_UAPI_OK ||
        status != copy_result ||
        tu_iommu_live(0U) != maps_before ||
        tu_pin_unregister(owner, pin) != TU_UAPI_OK)
        return fail("fault-copy-reap", status);
    for (u32 page = 0; page < owner->page_count; ++page)
        if (owner->pin_refs[page])
            return fail("fault-pin-leak", (int)page);
    if (tu_bo_destroy(owner, context, bo) != TU_UAPI_OK ||
        tu_context_destroy(owner, context) != TU_UAPI_OK)
        return fail("fault-resource-release", -1);
    tu_task_release(owner);
    tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_ring_recover(fixture->ring) != -1 ||
        reset_generation(0U) != generation ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
        mmio[TU_REG_ENGINE_WINDOW_USED / sizeof(u32)] == 0U)
        return fail("fault-no-hidden-reset", -1);
    for (u32 byte = 0; byte < U36_PAGE; ++byte)
        tu_u27_fault_output[byte] = vram[U36_OUTPUT + byte];
    if (tu_ring_init(fixture->ring, fixture->ring->card,
                      fixture->ring->offset,
                      fixture->ring->entries) != 0 ||
        reset_generation(0U) != generation + 1U ||
        mmio[GPGPU_REG_ERROR_STATUS / sizeof(u32)] ||
        mmio[TU_REG_ENGINE_WINDOW_USED / sizeof(u32)] ||
        mmio[TU_REG_ENGINE_WINDOW_HIGH_WATER / sizeof(u32)] ||
        mmio[TU_REG_ENGINE_OVERLAP_COUNT / sizeof(u32)] ||
        tu_ring_poll_engine(fixture->ring, &fault_ticket) !=
            TU_UAPI_STALE ||
        tu_ring_poll_engine(fixture->ring, &copy_ticket) !=
            TU_UAPI_STALE ||
        check_peers(fixture))
        return fail("fault-explicit-reset", -1);
    for (u32 byte = 0; byte < U36_PAGE; ++byte)
        if (vram[U36_OUTPUT + byte] != tu_u27_fault_output[byte])
            return fail("fault-late-write", (int)byte);
    return 0;
}

int tu_test_unit36(void)
{
    TuU27Fixture *fixture = &tu_u27_fixture;
    bool overlap = false;

    if (!tu_device_count || tu_device_count > TU_CARD_COUNT)
        return fail("device-count", (int)tu_device_count);
    for (u32 card = 0; card < tu_device_count; ++card) {
        fixture->initial_generation[card] = reset_generation(card);
        fixture->initial_free[card] = tu_bo_free_bytes(card);
    }
    if (tu_run_user_unit(36U) != 0)
        return fail("user", -1);
    for (u32 card = 0; card < tu_device_count; ++card)
        if (reset_generation(card) != fixture->initial_generation[card] ||
            tu_bo_free_bytes(card) != fixture->initial_free[card])
            return fail("user-cleanup", (int)card);
    fixture->ring = tu_bo_device_ring(0U);
    if (!fixture->ring || dma_alloc_pages(0, &fixture->page) != 0 ||
        setup_peers(fixture) || load_raw_fixture(fixture))
        return fail("fixture-setup", -1);
    for (u32 round = 0; round < U36_ROUNDS && !overlap; ++round)
        if (overlap_round(fixture, &overlap))
            return -1;
    if (!overlap || ordered_barrier(fixture) ||
        window_pressure(fixture) || active_worker_fault(fixture) ||
        check_peers(fixture) || release_peers(fixture) ||
        check_cleanup(fixture))
        return fail("overlap-not-observed", -1);
    dma_free_pages(&fixture->page);
    tu_puts("TU U36 CHECK reduction=512 overlap=1 ordered=1 window8=1 fault-reset=1 peers=");
    tu_print_dec(tu_device_count - 1U);
    tu_puts("\n");
    return 0;
}
