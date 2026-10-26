#include "bo.h"
#include "event.h"
#include "fence.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "module.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include "uapi.h"

#define U32_PAGE 65536ULL
#define U32_WORDS 32U
#define U32_BUFFERS 6U
#define U32_JOBS 4U
#define U32_PROGRESS_LIMIT 20000000U

extern const u8 tu_gpu_stream_add_start[];
extern const u8 tu_gpu_stream_add_end[];

typedef struct TuU23Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 context;
    u64 bo[U32_BUFFERS];
    u64 va[U32_BUFFERS];
    u64 module;
    u64 function;
    u32 input_a[U32_WORDS];
    u32 input_b[U32_WORDS];
} TuU23Fixture;

typedef struct TuU23Peer {
    TuTask owner;
    u64 context;
    u64 bo;
    u32 reset_generation;
} TuU23Peer;

static TuU23Fixture tu_u23_fixture;
static TuU23Peer tu_u23_peers[6];

static int fail(const char *phase, int status)
{
    tu_puts("TU U32 FAIL phase=");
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

static int transfer(TuTask *owner, u64 context, u64 bo,
                    DmaBuffer *bounce, bool from_vram)
{
    TuBoTransfer token = {0};
    int status = tu_bo_transfer_begin(owner, context, bo, 0,
                                      bounce->phys_addr,
                                      U32_WORDS * sizeof(u32),
                                      from_vram, &token);

    if (status != TU_UAPI_OK)
        return fail("transfer-begin", status);
    status = tu_bo_transfer_wait(&token);
    if (!token.quiet)
        return fail("transfer-not-quiet", status);
    tu_bo_transfer_end(&token);
    return status == TU_UAPI_OK ? 0 : fail("transfer-wait", status);
}

static int write_bo(TuU23Fixture *fixture, u32 index, const u32 *words)
{
    memcpy(fixture->bounce.cpu_addr, words, U32_WORDS * sizeof(u32));
    return transfer(&fixture->owner, fixture->context,
                    fixture->bo[index], &fixture->bounce, false);
}

static u32 sentinel(u32 index, u32 lane)
{
    return 0x23000000U + 0x100U * index + lane;
}

static int fill_sentinels(TuU23Fixture *fixture)
{
    for (u32 index = 2U; index < U32_BUFFERS; ++index) {
        for (u32 lane = 0; lane < U32_WORDS; ++lane)
            ((u32 *)fixture->bounce.cpu_addr)[lane] = sentinel(index, lane);
        if (transfer(&fixture->owner, fixture->context,
                     fixture->bo[index], &fixture->bounce, false))
            return -1;
    }
    return 0;
}

static int check_output(TuU23Fixture *fixture, u32 index, bool completed)
{
    memset(fixture->bounce.cpu_addr, 0, U32_WORDS * sizeof(u32));
    if (transfer(&fixture->owner, fixture->context,
                 fixture->bo[index], &fixture->bounce, true))
        return -1;
    for (u32 lane = 0; lane < U32_WORDS; ++lane) {
        u32 expected = completed ? fixture->input_a[lane] +
                                   fixture->input_b[lane] :
                                   sentinel(index, lane);

        if (((u32 *)fixture->bounce.cpu_addr)[lane] != expected)
            return fail("output-value", (int)index);
    }
    return 0;
}

static int setup(TuU23Fixture *fixture)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 image_bytes = (u32)(tu_gpu_stream_add_end -
                             tu_gpu_stream_add_start);
    int status;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x2300U;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = 0x2301U;
    if (dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("bounce", -1);
    status = tu_context_create(&fixture->owner, 0U, &fixture->context);
    if (status != TU_UAPI_OK)
        return fail("context", status);
    for (u32 index = 0; index < U32_BUFFERS; ++index) {
        fixture->va[index] = 0x40000ULL + (u64)index * U32_PAGE;
        status = tu_bo_create(&fixture->owner, fixture->context,
                              U32_PAGE, &fixture->bo[index]);
        if (status != TU_UAPI_OK)
            return fail("bo", status);
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  fixture->va[index], U32_PAGE,
                                  &fixture->va[index]);
        if (status != TU_UAPI_OK)
            return fail("va", status);
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[index], fixture->bo[index], 0,
                               U32_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W);
        if (status != TU_UAPI_OK)
            return fail("map", status);
    }
    if (!image_bytes || image_bytes > TU_MODULE_IMAGE_MAX ||
        (image_bytes & 3U))
        return fail("image-size", -1);
    status = tu_module_load(&fixture->owner, fixture->context,
                            tu_gpu_stream_add_start, image_bytes,
                            12U, 0U, &fixture->module);
    if (status != TU_UAPI_OK)
        return fail("module", status);
    status = tu_module_function_get(&fixture->owner, fixture->module,
                                     main_name, &fixture->function);
    if (status != TU_UAPI_OK)
        return fail("function", status);
    for (u32 lane = 0; lane < U32_WORDS; ++lane) {
        fixture->input_a[lane] = 2300U + 3U * lane;
        fixture->input_b[lane] = 230U + 5U * lane;
    }
    if (write_bo(fixture, 0U, fixture->input_a) ||
        write_bo(fixture, 1U, fixture->input_b) ||
        fill_sentinels(fixture))
        return -1;
    return 0;
}

static int enqueue(TuU23Fixture *fixture, u64 stream, u32 output)
{
    u32 args[3] = {(u32)fixture->va[0], (u32)fixture->va[1],
                   (u32)fixture->va[output]};

    return tu_stream_launch_async(&fixture->owner, fixture->context,
                                   stream, fixture->function, args,
                                   sizeof(args), 1U, U32_WORDS, 0U);
}

static int progress_until(TuU23Fixture *fixture, u64 stream, int expected)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U32_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", TU_UAPI_EXECUTION);
    }
    return status == expected ? 0 : fail("stream-result", status);
}

static int setup_peer_cards(TuU23Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU23Peer *peer = &tu_u23_peers[card];
        volatile u32 *mmio = regs(card);
        int status;

        if (!mmio)
            return fail("peer-mmio", (int)card);
        memset(peer, 0, sizeof(*peer));
        peer->owner.slot = 0U;
        peer->owner.generation = 0x2300U + card;
        status = tu_context_create(&peer->owner, card, &peer->context);
        if (status != TU_UAPI_OK)
            return fail("peer-context", status);
        status = tu_bo_create(&peer->owner, peer->context,
                              U32_PAGE, &peer->bo);
        if (status != TU_UAPI_OK)
            return fail("peer-bo", status);
        for (u32 lane = 0; lane < U32_WORDS; ++lane)
            ((u32 *)fixture->bounce.cpu_addr)[lane] =
                0x23003000U + 0x100U * card + lane;
        if (transfer(&peer->owner, peer->context, peer->bo,
                     &fixture->bounce, false))
            return -1;
        peer->reset_generation =
            mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    }
    return 0;
}

static int check_peer_cards(TuU23Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU23Peer *peer = &tu_u23_peers[card];
        volatile u32 *mmio = regs(card);

        if (!mmio || mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
                     peer->reset_generation)
            return fail("peer-generation", (int)card);
        memset(fixture->bounce.cpu_addr, 0, U32_WORDS * sizeof(u32));
        if (transfer(&peer->owner, peer->context, peer->bo,
                     &fixture->bounce, true))
            return -1;
        for (u32 lane = 0; lane < U32_WORDS; ++lane)
            if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
                0x23003000U + 0x100U * card + lane)
                return fail("peer-value", (int)card);
        if (tu_bo_destroy(&peer->owner, peer->context,
                           peer->bo) != TU_UAPI_OK ||
            tu_context_destroy(&peer->owner,
                                peer->context) != TU_UAPI_OK)
            return fail("peer-clean", (int)card);
        tu_task_release(&peer->owner);
    }
    return 0;
}

static int new_stream(TuU23Fixture *fixture, u64 *handle)
{
    int status = tu_stream_create(&fixture->owner, fixture->context, handle);

    return status == TU_UAPI_OK && *handle ? 0 :
           fail("stream-create", status);
}

static int accept_four(TuU23Fixture *fixture, u64 stream)
{
    for (u32 image = 0; image < U32_JOBS; ++image)
        if (enqueue(fixture, stream, 2U + image) != TU_UAPI_OK)
            return fail("accept-four", (int)image);
    return 0;
}

static int check_four(TuU23Fixture *fixture, u32 completed)
{
    for (u32 image = 0; image < U32_JOBS; ++image)
        if (check_output(fixture, 2U + image, image < completed))
            return -1;
    return 0;
}

static int cancel_before_progress(TuU23Fixture *fixture)
{
    volatile u32 *mmio = regs(0U);
    u64 stream = 0, early = 0;
    u32 tail_before;

    if (!mmio || fill_sentinels(fixture) || new_stream(fixture, &stream) ||
        tu_event_create(&fixture->owner, fixture->context,
                         &early) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, early, stream) != TU_UAPI_OK ||
        tu_event_query(&fixture->owner, early) != TU_UAPI_OK)
        return fail("zero-progress-setup", -1);
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (accept_four(fixture, stream) ||
        tu_stream_cancel_queued(&fixture->foreign,
                                 stream) != TU_UAPI_STALE ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_OK ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner, stream) != TU_UAPI_CANCELLED ||
        tu_event_stream_wait(&fixture->owner,
                              early, stream) != TU_UAPI_BUSY ||
        tu_event_query(&fixture->owner, early) != TU_UAPI_OK ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        check_four(fixture, 0U) ||
        tu_event_destroy(&fixture->owner, early) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_STALE)
        return fail("zero-progress-cancel", -1);
    return 0;
}

static int started_param_then_cancel(TuU23Fixture *fixture)
{
    volatile u32 *mmio = regs(0U);
    u64 stream = 0;
    u32 tail_before, generation;
    TuBoTransfer rejected = {0};
    int status;

    if (!mmio || fill_sentinels(fixture) || new_stream(fixture, &stream))
        return fail("started-setup", -1);
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    generation = mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    if (accept_four(fixture, stream) ||
        tu_stream_progress() != TU_UAPI_OK ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] - tail_before) != 1U ||
        tu_stream_query(&fixture->owner, stream) != TU_UAPI_NOT_READY ||
        tu_stream_cancel_queued(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner, stream) != TU_UAPI_NOT_READY ||
        tu_module_unload(&fixture->owner,
                          fixture->module) != TU_UAPI_BUSY)
        return fail("started-staging", -1);
    status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                                  fixture->bo[0], 0,
                                  fixture->bounce.phys_addr,
                                  U32_WORDS * sizeof(u32), false,
                                  &rejected);
    if (status != TU_UAPI_BUSY)
        return fail("started-bo-held", status);
    if (progress_until(fixture, stream, TU_UAPI_CANCELLED) ||
        check_four(fixture, 1U) ||
        mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation ||
        tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK)
        return fail("started-terminal", -1);
    return 0;
}

static int earlier_error_beats_cancel(TuU23Fixture *fixture)
{
    TuFence *reserved[TU_FENCE_CAPACITY] = {0};
    u64 handles[TU_FENCE_CAPACITY] = {0};
    volatile u32 *mmio = regs(0U);
    u64 stream = 0, early = 0, late = 0;
    u32 tail_before;
    int status;

    if (!mmio || fill_sentinels(fixture) || new_stream(fixture, &stream) ||
        tu_event_create(&fixture->owner, fixture->context,
                         &early) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, early, stream) != TU_UAPI_OK ||
        tu_event_query(&fixture->owner, early) != TU_UAPI_OK)
        return fail("error-early-setup", -1);
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (enqueue(fixture, stream, 2U) != TU_UAPI_OK ||
        tu_event_create(&fixture->owner, fixture->context,
                         &late) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, late, stream) != TU_UAPI_OK ||
        enqueue(fixture, stream, 3U) != TU_UAPI_OK ||
        enqueue(fixture, stream, 4U) != TU_UAPI_OK ||
        enqueue(fixture, stream, 5U) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] - tail_before) != 1U ||
        tu_stream_cancel_queued(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner, stream) != TU_UAPI_NOT_READY)
        return fail("error-param-submitted", -1);
    for (u32 index = 0; index < TU_FENCE_CAPACITY; ++index) {
        status = tu_fence_reserve(&fixture->owner, fixture->context,
                                  &reserved[index], &handles[index]);
        if (status != TU_UAPI_OK || !reserved[index] || !handles[index])
            return fail("error-real-fence-reserve", status);
    }
    if (progress_until(fixture, stream, TU_UAPI_NO_MEMORY) ||
        tu_event_query(&fixture->owner, early) != TU_UAPI_OK ||
        tu_event_query(&fixture->owner, late) != TU_UAPI_NO_MEMORY ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] - tail_before) != 1U)
        return fail("error-prefix-order", -1);
    for (u32 index = 0; index < TU_FENCE_CAPACITY; ++index)
        tu_fence_abort_reserved(reserved[index]);
    if (check_four(fixture, 0U) ||
        tu_event_destroy(&fixture->owner, late) != TU_UAPI_OK ||
        tu_event_destroy(&fixture->owner, early) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK)
        return fail("error-clean", -1);
    return 0;
}

static int destroyed_event_wait_cancel(TuU23Fixture *fixture)
{
    u64 producer = 0, consumer = 0, event = 0, replacement = 0;

    if (fill_sentinels(fixture) ||
        new_stream(fixture, &producer) ||
        new_stream(fixture, &consumer) ||
        tu_event_create(&fixture->owner, fixture->context,
                         &event) != TU_UAPI_OK ||
        enqueue(fixture, producer, 2U) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner,
                         event, producer) != TU_UAPI_OK ||
        tu_event_stream_wait(&fixture->owner,
                              event, consumer) != TU_UAPI_OK ||
        enqueue(fixture, consumer, 3U) != TU_UAPI_OK ||
        tu_event_destroy(&fixture->owner, event) != TU_UAPI_OK ||
        tu_event_query(&fixture->owner, event) != TU_UAPI_STALE ||
        tu_event_create(&fixture->owner, fixture->context,
                         &replacement) != TU_UAPI_OK ||
        !replacement || replacement == event)
        return fail("destroyed-event-setup", -1);
    if (tu_stream_cancel_queued(&fixture->owner,
                                 consumer) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner,
                         consumer) != TU_UAPI_CANCELLED ||
        progress_until(fixture, producer, TU_UAPI_OK) ||
        check_output(fixture, 2U, true) ||
        check_output(fixture, 3U, false) ||
        tu_event_destroy(&fixture->owner,
                          replacement) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner,
                           consumer) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner,
                           producer) != TU_UAPI_OK)
        return fail("destroyed-event-result", -1);
    return 0;
}

static int readonly_cancel(TuU23Fixture *fixture)
{
    static const u64 request_va = 0x400000ULL;
    volatile u32 *mmio = regs(0U);
    TuStreamHandle request = {0};
    u64 root, page, stream = 0;
    u32 tail_before;

    if (!mmio || fill_sentinels(fixture) || new_stream(fixture, &stream) ||
        tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE, &root) != 0 ||
        tu_task_allocate_page(&fixture->owner, TU_PAGE_USER, &page) != 0)
        return fail("readonly-page-setup", -1);
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    request.header.version = TU_UAPI_VERSION;
    request.header.size = sizeof(request);
    request.stream = stream;
    memcpy((void *)page, &request, sizeof(request));
    if (tu_task_map_page(&fixture->owner, request_va, page,
                          PTE_U | PTE_R) != 0)
        return fail("readonly-page-map", -1);
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (accept_four(fixture, stream) ||
        tu_uapi_dispatch(&fixture->owner, TU_UAPI_STREAM_CANCEL_QUEUED,
                          request_va, sizeof(request) - 8U) !=
            TU_UAPI_INVALID ||
        tu_stream_query(&fixture->owner, stream) != TU_UAPI_NOT_READY)
        return fail("readonly-size", -1);
    ((TuStreamHandle *)(void *)page)->header.version = TU_UAPI_VERSION + 1U;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_STREAM_CANCEL_QUEUED,
                         request_va, sizeof(request)) != TU_UAPI_INVALID ||
        tu_stream_query(&fixture->owner, stream) != TU_UAPI_NOT_READY)
        return fail("readonly-header", -1);
    ((TuStreamHandle *)(void *)page)->header.version = TU_UAPI_VERSION;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_STREAM_CANCEL_QUEUED,
                         request_va, sizeof(request)) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner,
                         stream) != TU_UAPI_CANCELLED ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        check_four(fixture, 0U) ||
        tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK)
        return fail("readonly-cancel", -1);
    for (u32 index = 0; index < sizeof(request); ++index)
        if (((const u8 *)(void *)page)[index] !=
            ((const u8 *)(const void *)&request)[index])
            return fail("readonly-request-changed", (int)index);
    return 0;
}

static int cleanup(TuU23Fixture *fixture)
{
    if (tu_module_unload(&fixture->owner,
                          fixture->module) != TU_UAPI_OK)
        return fail("module-clean", -1);
    for (u32 index = 0; index < U32_BUFFERS; ++index)
        if (tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                            fixture->va[index], U32_PAGE) != TU_UAPI_OK ||
            tu_gpuva_release(&fixture->owner, fixture->context,
                              fixture->va[index], U32_PAGE) != TU_UAPI_OK ||
            tu_bo_destroy(&fixture->owner, fixture->context,
                           fixture->bo[index]) != TU_UAPI_OK)
            return fail("buffer-clean", (int)index);
    if (tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("context-clean", -1);
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    tu_task_release(&fixture->foreign);
    return 0;
}

int tu_test_unit32(void)
{
    TuU23Fixture *fixture = &tu_u23_fixture;
    u64 job_before = tu_stream_exit_cancel_job_count();
    u64 wait_before = tu_stream_exit_cancel_wait_count();

    if (tu_run_user_unit(32U) != 0)
        return -1;
    if (tu_stream_exit_cancel_job_count() <= job_before ||
        tu_stream_exit_cancel_wait_count() <= wait_before)
        return fail("task-exit-real-cancel", -1);
    if (setup(fixture) || setup_peer_cards(fixture) ||
        cancel_before_progress(fixture) ||
        started_param_then_cancel(fixture) ||
        earlier_error_beats_cancel(fixture) ||
        destroyed_event_wait_cancel(fixture) ||
        readonly_cancel(fixture) ||
        check_peer_cards(fixture) || cleanup(fixture))
        return -1; /* Do not free possibly unquiet resources after failure. */
    tu_puts("TU U32 CHECK queued cancellation, prefix errors and Task exit\n");
    return 0;
}
