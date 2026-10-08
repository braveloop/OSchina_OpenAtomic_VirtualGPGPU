#include "bo.h"
#include "event.h"
#include "fence.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "module.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"

#define U22_PAGE 65536ULL
#define U22_WORDS 32U
#define U22_BUFFERS 5U
#define U22_PROGRESS_LIMIT 20000000U

extern const u8 tu_gpu_stream_add_start[];
extern const u8 tu_gpu_stream_add_end[];

typedef struct TuU22Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 context;
    u64 bo[U22_BUFFERS];
    u64 va[U22_BUFFERS];
    u64 module;
    u64 function;
    u64 producer;
    u64 empty;
    u64 consumer[4];
    u32 card;
    u32 input_a[U22_WORDS];
    u32 input_b[U22_WORDS];
} TuU22Fixture;

static TuU22Fixture tu_u22_fixture;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U22 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int transfer(TuU22Fixture *fixture, u32 index, bool from_vram)
{
    TuBoTransfer token = {0};
    int status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                                      fixture->bo[index], 0,
                                      fixture->bounce.phys_addr,
                                      U22_WORDS * sizeof(u32), from_vram,
                                      &token);

    if (status != TU_UAPI_OK)
        return fail("transfer-begin", fixture->card, status);
    status = tu_bo_transfer_wait(&token);
    if (!token.quiet)
        return fail("transfer-not-quiet", fixture->card, status);
    tu_bo_transfer_end(&token);
    return status == TU_UAPI_OK ? 0 :
           fail("transfer-wait", fixture->card, status);
}

static int write_bo(TuU22Fixture *fixture, u32 index, const u32 *words)
{
    memcpy(fixture->bounce.cpu_addr, words, U22_WORDS * sizeof(u32));
    return transfer(fixture, index, false);
}

static int check_bo(TuU22Fixture *fixture, u32 index, u32 multiple)
{
    memset(fixture->bounce.cpu_addr, 0, U22_WORDS * sizeof(u32));
    if (transfer(fixture, index, true))
        return -1;
    for (u32 lane = 0; lane < U22_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
            fixture->input_a[lane] + multiple * fixture->input_b[lane])
            return fail("numeric-value", fixture->card, (int)index);
    return 0;
}

static int setup(TuU22Fixture *fixture, u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 image_bytes = (u32)(tu_gpu_stream_add_end -
                             tu_gpu_stream_add_start);
    int status;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x2200U + card;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = 0x2300U + card;
    fixture->card = card;
    if (dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("bounce", card, -1);
    status = tu_context_create(&fixture->owner, card, &fixture->context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    for (u32 index = 0; index < U22_BUFFERS; ++index) {
        fixture->va[index] = 0x40000ULL + (u64)index * U22_PAGE;
        status = tu_bo_create(&fixture->owner, fixture->context,
                              U22_PAGE, &fixture->bo[index]);
        if (status != TU_UAPI_OK)
            return fail("bo", card, status);
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  fixture->va[index], U22_PAGE,
                                  &fixture->va[index]);
        if (status != TU_UAPI_OK)
            return fail("va", card, status);
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[index], fixture->bo[index], 0,
                               U22_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W);
        if (status != TU_UAPI_OK)
            return fail("map", card, status);
    }
    if (!image_bytes || image_bytes > TU_MODULE_IMAGE_MAX ||
        (image_bytes & 3U))
        return fail("image-size", card, -1);
    status = tu_module_load(&fixture->owner, fixture->context,
                            tu_gpu_stream_add_start, image_bytes,
                            12U, 0U, &fixture->module);
    if (status != TU_UAPI_OK)
        return fail("module", card, status);
    status = tu_module_function_get(&fixture->owner, fixture->module,
                                     main_name, &fixture->function);
    if (status != TU_UAPI_OK)
        return fail("function", card, status);
    status = tu_stream_create(&fixture->owner, fixture->context,
                              &fixture->producer);
    if (status != TU_UAPI_OK)
        return fail("producer", card, status);
    status = tu_stream_create(&fixture->owner, fixture->context,
                              &fixture->consumer[0]);
    if (status != TU_UAPI_OK)
        return fail("consumer", card, status);
    if (card == 0U) {
        status = tu_stream_create(&fixture->owner, fixture->context,
                                  &fixture->empty);
        if (status != TU_UAPI_OK)
            return fail("empty-stream", card, status);
        for (u32 i = 1U; i < 4U; ++i) {
            status = tu_stream_create(&fixture->owner, fixture->context,
                                      &fixture->consumer[i]);
            if (status != TU_UAPI_OK)
                return fail("capacity-stream", card, status);
        }
    }
    for (u32 lane = 0; lane < U22_WORDS; ++lane) {
        fixture->input_a[lane] = 2200U * card + 3U * lane + 17U;
        fixture->input_b[lane] = 23U * card + 5U * lane + 19U;
    }
    if (write_bo(fixture, 0U, fixture->input_a) ||
        write_bo(fixture, 1U, fixture->input_b))
        return -1;
    for (u32 index = 2U; index < U22_BUFFERS; ++index) {
        for (u32 lane = 0; lane < U22_WORDS; ++lane)
            ((u32 *)fixture->bounce.cpu_addr)[lane] = 0x22000000U +
                                                     37U * index + lane;
        if (transfer(fixture, index, false))
            return -1;
    }
    return 0;
}

static int enqueue(TuU22Fixture *fixture, u64 stream,
                   u32 input, u32 output)
{
    u32 args[3] = {(u32)fixture->va[input], (u32)fixture->va[1],
                   (u32)fixture->va[output]};

    return tu_stream_launch_async(&fixture->owner, fixture->context,
                                   stream, fixture->function, args,
                                   sizeof(args), 1U, U22_WORDS, 0U);
}

static int progress_until(TuU22Fixture *fixture, u64 stream, int expected)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U22_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", fixture->card, TU_UAPI_EXECUTION);
    }
    return status == expected ? 0 :
           fail("stream-result", fixture->card, status);
}

static int identity_negative(TuU22Fixture *fixture, u64 event)
{
    for (u32 variant = 0; variant < (tu_device_count > 1U ? 2U : 1U);
         ++variant) {
        u32 device = variant ? (fixture->card + 1U) % tu_device_count :
                               fixture->card;
        u64 other_context = 0, other_stream = 0;
        int status = tu_context_create(&fixture->owner, device,
                                        &other_context);

        if (status == TU_UAPI_OK)
            status = tu_stream_create(&fixture->owner, other_context,
                                      &other_stream);
        if (status != TU_UAPI_OK || !other_context || !other_stream ||
            tu_event_record(&fixture->owner, event,
                             other_stream) != TU_UAPI_STALE ||
            tu_event_stream_wait(&fixture->owner, event,
                                  other_stream) != TU_UAPI_STALE ||
            tu_event_destroy(&fixture->foreign, event) != TU_UAPI_STALE ||
            tu_stream_destroy(&fixture->owner,
                               other_stream) != TU_UAPI_OK ||
            tu_context_destroy(&fixture->owner,
                                other_context) != TU_UAPI_OK)
            return fail("event-identity", fixture->card, status);
    }
    return 0;
}

static int immutable_chain(TuU22Fixture *fixture)
{
    u64 old_event = 0, final_event = 0, replacement = 0;
    int status;

    status = tu_event_create(&fixture->owner, fixture->context, &old_event);
    if (status == TU_UAPI_OK)
        status = tu_event_create(&fixture->owner, fixture->context,
                                 &final_event);
    if (status != TU_UAPI_OK || !old_event || !final_event ||
        tu_event_query(&fixture->owner, final_event) != TU_UAPI_OK ||
        tu_event_query(&fixture->foreign, old_event) != TU_UAPI_STALE ||
        identity_negative(fixture, old_event))
        return fail("event-create", fixture->card, status);
    if (enqueue(fixture, fixture->producer, 0U, 2U) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, old_event,
                         fixture->producer) != TU_UAPI_OK ||
        tu_event_stream_wait(&fixture->owner, old_event,
                              fixture->consumer[0]) != TU_UAPI_OK ||
        enqueue(fixture, fixture->consumer[0], 2U, 3U) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, final_event,
                         fixture->consumer[0]) != TU_UAPI_OK ||
        tu_event_stream_wait(&fixture->owner, final_event,
                              fixture->producer) != TU_UAPI_OK ||
        enqueue(fixture, fixture->producer, 3U, 4U) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, old_event,
                         fixture->producer) != TU_UAPI_OK)
        return fail("immutable-accept", fixture->card, -1);
    if (tu_event_query(&fixture->owner, old_event) != TU_UAPI_NOT_READY ||
        tu_event_query(&fixture->owner, final_event) != TU_UAPI_NOT_READY ||
        tu_event_destroy(&fixture->owner, old_event) != TU_UAPI_OK ||
        tu_event_query(&fixture->owner, old_event) != TU_UAPI_STALE ||
        tu_event_create(&fixture->owner, fixture->context,
                         &replacement) != TU_UAPI_OK ||
        !replacement || replacement == old_event ||
        tu_event_destroy(&fixture->owner, replacement) != TU_UAPI_OK)
        return fail("immutable-handle", fixture->card, -1);
    if (progress_until(fixture, fixture->producer, TU_UAPI_OK) ||
        progress_until(fixture, fixture->consumer[0], TU_UAPI_OK) ||
        tu_event_query(&fixture->owner, final_event) != TU_UAPI_OK ||
        check_bo(fixture, 2U, 1U) || check_bo(fixture, 3U, 2U) ||
        check_bo(fixture, 4U, 3U))
        return fail("immutable-numeric", fixture->card, -1);
    return tu_event_destroy(&fixture->owner, final_event) == TU_UAPI_OK ?
           0 : fail("immutable-event-clean", fixture->card, -1);
}

static int snapshot_capacity(TuU22Fixture *fixture)
{
    u64 event[TU_EVENT_CAPACITY] = {0};
    u64 extra = 0;
    int status;

    for (u32 i = 0; i < TU_EVENT_CAPACITY; ++i) {
        status = tu_event_create(&fixture->owner, fixture->context,
                                  &event[i]);
        if (status != TU_UAPI_OK || !event[i] ||
            tu_event_record(&fixture->owner, event[i],
                             fixture->producer) != TU_UAPI_OK ||
            tu_event_stream_wait(&fixture->owner, event[i],
                                  fixture->consumer[i / 4U]) != TU_UAPI_OK)
            return fail("snapshot-old-16", fixture->card, status);
    }
    if (enqueue(fixture, fixture->producer, 0U, 2U) != TU_UAPI_OK)
        return fail("snapshot-real-job", fixture->card, -1);
    for (u32 i = 0; i < TU_EVENT_CAPACITY; ++i)
        if (tu_event_record(&fixture->owner, event[i],
                            fixture->producer) != TU_UAPI_OK)
            return fail("snapshot-new-16", fixture->card, (int)i);
    if (tu_event_query(&fixture->owner, event[0]) != TU_UAPI_NOT_READY ||
        tu_event_record(&fixture->owner, event[0],
                         fixture->empty) != TU_UAPI_NO_MEMORY ||
        tu_event_query(&fixture->owner, event[0]) != TU_UAPI_NOT_READY ||
        tu_event_create(&fixture->owner, fixture->context,
                         &extra) != TU_UAPI_NO_MEMORY || extra)
        return fail("snapshot-capacity", fixture->card, -1);
    if (progress_until(fixture, fixture->producer, TU_UAPI_OK))
        return -1;
    for (u32 i = 0; i < 4U; ++i)
        if (progress_until(fixture, fixture->consumer[i],
                           TU_UAPI_OK))
            return -1;
    if (tu_event_query(&fixture->owner, event[0]) != TU_UAPI_OK ||
        check_bo(fixture, 2U, 1U))
        return fail("snapshot-numeric", fixture->card, -1);
    for (u32 i = 0; i < TU_EVENT_CAPACITY; ++i)
        if (tu_event_destroy(&fixture->owner, event[i]) != TU_UAPI_OK)
            return fail("snapshot-clean", fixture->card, (int)i);
    return 0;
}

static int error_prefix(TuU22Fixture *fixture)
{
    TuFence *reserved[TU_FENCE_CAPACITY] = {0};
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card].bar[0].addr;
    u64 handles[TU_FENCE_CAPACITY] = {0};
    u64 early = 0, late = 0;
    u32 tail_before;
    int status;

    if (enqueue(fixture, fixture->producer, 0U, 2U) != TU_UAPI_OK ||
        progress_until(fixture, fixture->producer, TU_UAPI_OK) ||
        check_bo(fixture, 2U, 1U))
        return fail("early-real-job", fixture->card, -1);
    if (tu_event_create(&fixture->owner, fixture->context,
                         &early) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, early,
                         fixture->producer) != TU_UAPI_OK ||
        tu_event_query(&fixture->owner, early) != TU_UAPI_OK)
        return fail("early-cached-ok", fixture->card, -1);
    for (u32 lane = 0; lane < U22_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] =
            0x22000000U + 37U * 4U + lane;
    if (transfer(fixture, 4U, false))
        return -1;
    if (!regs)
        return fail("ring-regs", fixture->card, -1);
    tail_before = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    for (u32 i = 0; i < TU_FENCE_CAPACITY; ++i) {
        status = tu_fence_reserve(&fixture->owner, fixture->context,
                                  &reserved[i], &handles[i]);
        if (status != TU_UAPI_OK || !reserved[i] || !handles[i])
            return fail("reserve-real-fence", fixture->card, status);
    }
    if (enqueue(fixture, fixture->producer, 0U, 2U) != TU_UAPI_OK ||
        tu_event_create(&fixture->owner, fixture->context,
                         &late) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, late,
                         fixture->producer) != TU_UAPI_OK ||
        tu_event_stream_wait(&fixture->owner, late,
                              fixture->consumer[0]) != TU_UAPI_OK ||
        enqueue(fixture, fixture->consumer[0], 3U, 4U) != TU_UAPI_OK ||
        tu_event_query(&fixture->owner, late) != TU_UAPI_NOT_READY)
        return fail("late-accept", fixture->card, -1);
    if (progress_until(fixture, fixture->producer,
                        TU_UAPI_NO_MEMORY) ||
        progress_until(fixture, fixture->consumer[0],
                        TU_UAPI_NO_MEMORY) ||
        tu_event_query(&fixture->owner, late) != TU_UAPI_NO_MEMORY ||
        tu_event_query(&fixture->owner, early) != TU_UAPI_OK ||
        tu_stream_device_busy(fixture->card) ||
        (u32)(regs[GPGPU_REG_RING_TAIL / sizeof(u32)] - tail_before) != 1U)
        return fail("prefix-error-isolation", fixture->card, -1);
    for (u32 i = 0; i < TU_FENCE_CAPACITY; ++i)
        tu_fence_abort_reserved(reserved[i]);
    memset(fixture->bounce.cpu_addr, 0, U22_WORDS * sizeof(u32));
    if (transfer(fixture, 4U, true))
        return -1;
    for (u32 lane = 0; lane < U22_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
            0x22000000U + 37U * 4U + lane)
            return fail("dependent-sentinel", fixture->card, -1);
    if (tu_event_destroy(&fixture->owner, late) != TU_UAPI_OK ||
        tu_event_destroy(&fixture->owner, early) != TU_UAPI_OK)
        return fail("error-event-clean", fixture->card, -1);
    return 0;
}

static int cleanup(TuU22Fixture *fixture)
{
    for (u32 i = 0; i < 4U; ++i)
        if (fixture->consumer[i] &&
            tu_stream_destroy(&fixture->owner,
                               fixture->consumer[i]) != TU_UAPI_OK)
            return fail("consumer-clean", fixture->card, (int)i);
    if (fixture->empty &&
        tu_stream_destroy(&fixture->owner,
                           fixture->empty) != TU_UAPI_OK)
        return fail("empty-clean", fixture->card, -1);
    if (tu_stream_destroy(&fixture->owner,
                           fixture->producer) != TU_UAPI_OK ||
        tu_module_unload(&fixture->owner,
                          fixture->module) != TU_UAPI_OK)
        return fail("producer-clean", fixture->card, -1);
    for (u32 i = 0; i < U22_BUFFERS; ++i)
        if (tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                            fixture->va[i], U22_PAGE) != TU_UAPI_OK ||
            tu_gpuva_release(&fixture->owner, fixture->context,
                              fixture->va[i], U22_PAGE) != TU_UAPI_OK ||
            tu_bo_destroy(&fixture->owner, fixture->context,
                           fixture->bo[i]) != TU_UAPI_OK)
            return fail("buffer-clean", fixture->card, (int)i);
    return tu_context_destroy(&fixture->owner,
                               fixture->context) == TU_UAPI_OK ?
           0 : fail("context-clean", fixture->card, -1);
}

static int one_card(u32 card)
{
    TuU22Fixture *fixture = &tu_u22_fixture;

    if (setup(fixture, card) || immutable_chain(fixture) ||
        (card == 0U && snapshot_capacity(fixture)) ||
        (card == 0U && error_prefix(fixture)) || cleanup(fixture))
        return -1; /* Preserve unquiet refs on any failure. */
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    tu_task_release(&fixture->foreign);
    return 0;
}

int tu_test_unit22(void)
{
    if (tu_run_user_unit(22U) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card) != 0)
            return -1;
    tu_puts("TU U22 CHECK immutable Event snapshots, capacity and prefix errors\n");
    return 0;
}
