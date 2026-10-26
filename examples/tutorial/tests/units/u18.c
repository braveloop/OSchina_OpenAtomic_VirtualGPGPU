#include "bo.h"
#include "context.h"
#include "event.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "module.h"
#include "pin.h"
#include "pool.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include "uapi.h"
#include <rvos/mmio.h>

#define U18_PAGE 65536ULL
#define U18_WORDS 32U
#define U18_PROGRESS_LIMIT 20000000U
#define U18_REQUEST_RO 0x920000ULL
#define U18_REQUEST_RW 0x921000ULL

typedef struct TuU30Block {
    u64 handle;
    u64 bo;
    u64 offset;
    u64 va;
} TuU30Block;

typedef struct TuU30Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 request_ro_page;
    u64 request_rw_page;
    u64 context;
    u64 pool;
    TuU30Block input[2];
    u64 output_bo;
    u64 output_va;
    u64 module;
    u64 function;
    u32 generation;
} TuU30Fixture;

static TuU30Fixture tu_u30_fixture;
typedef struct TuU30Peer {
    TuTask owner;
    u64 context;
    u64 bo;
    u32 generation;
} TuU30Peer;

static TuU30Peer tu_u30_peers[6];
extern const u8 tu_gpu_stream_add_start[], tu_gpu_stream_add_end[];

static int fail(const char *phase, int status)
{
    tu_puts("TU U18 FAIL phase=");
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

static u32 generation(u32 card)
{
    return regs(card)[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
}

static void header(TuUapiHeader *value, u32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

static int transfer(TuU30Fixture *fixture, u64 bo, u64 offset,
                    bool from_vram)
{
    TuBoTransfer token = {0};
    int status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                                      bo, offset, fixture->bounce.phys_addr,
                                      U18_WORDS * sizeof(u32), from_vram,
                                      &token);

    if (status != TU_UAPI_OK)
        return fail("transfer-begin", status);
    status = tu_bo_transfer_wait(&token);
    if (!token.quiet)
        return fail("transfer-quiet", status);
    tu_bo_transfer_end(&token);
    return status == TU_UAPI_OK ? 0 : fail("transfer-wait", status);
}

static int transfer_peer(TuU30Fixture *fixture, TuU30Peer *peer,
                         bool from_vram)
{
    TuBoTransfer token = {0};
    int status = tu_bo_transfer_begin(&peer->owner, peer->context,
                                      peer->bo, 0U,
                                      fixture->bounce.phys_addr,
                                      U18_WORDS * sizeof(u32), from_vram,
                                      &token);

    if (status != TU_UAPI_OK)
        return fail("peer-transfer-begin", status);
    status = tu_bo_transfer_wait(&token);
    if (!token.quiet)
        return fail("peer-transfer-quiet", status);
    tu_bo_transfer_end(&token);
    return status == TU_UAPI_OK ? 0 : fail("peer-transfer-wait", status);
}

static int setup_peers(TuU30Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU30Peer *peer = &tu_u30_peers[card];

        memset(peer, 0, sizeof(*peer));
        peer->owner.slot = 1U;
        peer->owner.generation = 0x2840U + card;
        if (tu_context_create(&peer->owner, card,
                               &peer->context) != TU_UAPI_OK ||
            tu_bo_create(&peer->owner, peer->context,
                          U18_PAGE, &peer->bo) != TU_UAPI_OK)
            return fail("peer-setup", (int)card);
        for (u32 lane = 0; lane < U18_WORDS; ++lane)
            ((u32 *)fixture->bounce.cpu_addr)[lane] =
                0x28000000U + 0x100U * card + lane;
        if (transfer_peer(fixture, peer, false))
            return -1;
        peer->generation = generation(card);
    }
    return 0;
}

static int check_peers(TuU30Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU30Peer *peer = &tu_u30_peers[card];

        if (generation(card) != peer->generation ||
            transfer_peer(fixture, peer, true))
            return fail("peer-generation", (int)card);
        for (u32 lane = 0; lane < U18_WORDS; ++lane)
            if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
                0x28000000U + 0x100U * card + lane)
                return fail("peer-value", (int)card);
    }
    return 0;
}

static int release_peers(void)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU30Peer *peer = &tu_u30_peers[card];

        if (tu_bo_destroy(&peer->owner, peer->context,
                           peer->bo) != TU_UAPI_OK ||
            tu_context_destroy(&peer->owner,
                                peer->context) != TU_UAPI_OK)
            return fail("peer-release", (int)card);
    }
    return 0;
}

static u32 input_word(u32 which, u32 lane)
{
    return 2800U + which * 307U + lane * (which ? 5U : 3U);
}

static int seed_inputs(TuU30Fixture *fixture)
{
    for (u32 which = 0; which < 2U; ++which) {
        for (u32 lane = 0; lane < U18_WORDS; ++lane)
            ((u32 *)fixture->bounce.cpu_addr)[lane] =
                input_word(which, lane);
        if (transfer(fixture, fixture->input[which].bo,
                     fixture->input[which].offset, false))
            return -1;
    }
    for (u32 lane = 0; lane < U18_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = 0xdeadc000U + lane;
    return transfer(fixture, fixture->output_bo, 0U, false);
}

static int check_output(TuU30Fixture *fixture, bool completed)
{
    if (transfer(fixture, fixture->output_bo, 0U, true))
        return -1;
    for (u32 lane = 0; lane < U18_WORDS; ++lane) {
        u32 expected = completed ?
            input_word(0U, lane) + input_word(1U, lane) :
            0xdeadc000U + lane;

        if (((u32 *)fixture->bounce.cpu_addr)[lane] != expected)
            return fail("kernel-number", (int)lane);
    }
    return 0;
}

static int check_output_unsubmitted(TuU30Fixture *fixture)
{
    TuBo *token = NULL;
    u64 offset = 0;
    int status = tu_bo_map_acquire(&fixture->owner, fixture->context,
                                   fixture->output_bo, 0U,
                                   U18_PAGE,
                                   &token, &offset);

    if (status != TU_UAPI_OK)
        return fail("bar2-acquire", status);
    volatile u32 *words = (volatile u32 *)
        ((volatile u8 *)tu_devices[0].bar[2].addr + offset);
    for (u32 lane = 0; lane < U18_WORDS; ++lane)
        if (words[lane] != 0xdeadc000U + lane) {
            tu_bo_map_release(token);
            return fail("unsubmitted-output", (int)lane);
        }
    tu_bo_map_release(token);
    return 0;
}

static int check_input(TuU30Fixture *fixture, u32 which)
{
    if (transfer(fixture, fixture->input[which].bo,
                 fixture->input[which].offset, true))
        return -1;
    for (u32 lane = 0; lane < U18_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
            input_word(which, lane))
            return fail("input-preserved", (int)lane);
    return 0;
}

static int alloc_block(TuU30Fixture *fixture, TuU30Block *block)
{
    int status = tu_pool_alloc(&fixture->owner, fixture->pool, U18_PAGE,
                               &block->handle, &block->bo,
                               &block->offset, &block->va);

    return status == TU_UAPI_OK ? 0 : fail("block-alloc", status);
}

static int setup(TuU30Fixture *fixture)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 image_bytes = (u32)(tu_gpu_stream_add_end -
                             tu_gpu_stream_add_start);
    u64 root = 0;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x2800U;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = 0x2801U;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE,
                               &root) != 0)
        return fail("root", -1);
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                               &fixture->request_ro_page) != 0 ||
        tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                               &fixture->request_rw_page) != 0 ||
        tu_task_map_page(&fixture->owner, U18_REQUEST_RO,
                          fixture->request_ro_page, PTE_U | PTE_R) != 0 ||
        tu_task_map_page(&fixture->owner, U18_REQUEST_RW,
                          fixture->request_rw_page,
                          PTE_U | PTE_R | PTE_W) != 0 ||
        dma_alloc_pages(0, &fixture->bounce) != 0 ||
        tu_context_create(&fixture->owner, 0U,
                           &fixture->context) != TU_UAPI_OK ||
        tu_pool_create(&fixture->owner, fixture->context,
                        4U * U18_PAGE, &fixture->pool) != TU_UAPI_OK ||
        alloc_block(fixture, &fixture->input[0]) ||
        alloc_block(fixture, &fixture->input[1]) ||
        tu_bo_create(&fixture->owner, fixture->context, U18_PAGE,
                      &fixture->output_bo) != TU_UAPI_OK)
        return fail("fixture", -1);
    fixture->output_va = 0x80000ULL;
    if (tu_gpuva_reserve(&fixture->owner, fixture->context,
                          fixture->output_va, U18_PAGE,
                          &fixture->output_va) != TU_UAPI_OK ||
        tu_gpu_vm_map(&fixture->owner, fixture->context,
                       fixture->output_va, fixture->output_bo, 0U,
                       U18_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W) !=
            TU_UAPI_OK ||
        !image_bytes || image_bytes > TU_MODULE_IMAGE_MAX ||
        (image_bytes & 3U) ||
        tu_module_load(&fixture->owner, fixture->context,
                        tu_gpu_stream_add_start, image_bytes,
                        3U * sizeof(u32), 0U,
                        &fixture->module) != TU_UAPI_OK ||
        tu_module_function_get(&fixture->owner, fixture->module,
                                main_name, &fixture->function) !=
            TU_UAPI_OK ||
        seed_inputs(fixture))
        return fail("kernel-setup", -1);
    fixture->generation = generation(0U);
    return 0;
}

static int stream_tail(TuU30Fixture *fixture, u64 stream, u64 *tail)
{
    TuContext *context = NULL;
    TuStreamPrefix prefix = {0};

    if (tu_context_acquire(&fixture->owner, fixture->context,
                            &context) != TU_UAPI_OK)
        return fail("stream-context", -1);
    if (tu_stream_prefix_capture(&fixture->owner, stream, context,
                                  &prefix) != TU_UAPI_OK) {
        tu_context_put(context);
        return fail("stream-prefix", -1);
    }
    *tail = prefix.tail;
    tu_stream_prefix_put(&prefix);
    tu_context_put(context);
    return 0;
}

static int enqueue_kernel(TuU30Fixture *fixture, u64 stream)
{
    u32 args[3] = {(u32)fixture->input[0].va,
                   (u32)fixture->input[1].va,
                   (u32)fixture->output_va};

    return tu_stream_launch_async(&fixture->owner, fixture->context,
                                   stream, fixture->function, args,
                                   sizeof(args), 1U, U18_WORDS, 0U);
}

static void free_request(TuU30Fixture *fixture, u64 stream,
                         TuU30Block *block, TuPoolFreeAsync *request)
{
    memset(request, 0, sizeof(*request));
    header(&request->header, sizeof(*request));
    request->context = fixture->context;
    request->stream = stream;
    request->pool = fixture->pool;
    request->block = block->handle;
}

static int progress_until(TuU30Fixture *fixture, u64 stream, int expected)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U18_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("stream-progress", TU_UAPI_EXECUTION);
    }
    return status == expected ? 0 : fail("stream-result", status);
}

static int ordered_free(TuU30Fixture *fixture)
{
    TuPoolFreeAsync free_op = {0};
    TuCopyAsync linear = {0};
    TuCopy2DAsync rectangle = {0};
    TuCopyD2DAsync d2d = {0};
    TuU30Block old, replacement = {0};
    u64 producer = 0, consumer = 0, idle = 0, event = 0, pin = 0;
    u64 producer_before, producer_after, consumer_before, consumer_after;
    u32 physical_tail;

    if (tu_stream_create(&fixture->owner, fixture->context,
                          &producer) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &consumer) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &idle) != TU_UAPI_OK ||
        tu_event_create(&fixture->owner, fixture->context,
                         &event) != TU_UAPI_OK ||
        tu_pin_register(&fixture->owner, U18_REQUEST_RW, 4096U,
                         TU_HOST_ACCESS_READ, &pin) != TU_UAPI_OK ||
        stream_tail(fixture, producer, &producer_before) ||
        stream_tail(fixture, consumer, &consumer_before))
        return fail("ordered-setup", -1);
    physical_tail = regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (enqueue_kernel(fixture, producer) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, event, producer) != TU_UAPI_OK ||
        tu_event_stream_wait(&fixture->owner, event, consumer) !=
            TU_UAPI_OK)
        return fail("kernel-event-wait", -1);
    free_request(fixture, consumer, &fixture->input[0], &free_op);
    if (tu_stream_pool_free_async(&fixture->owner, &free_op) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, event, idle) != TU_UAPI_OK ||
        tu_event_query(&fixture->owner, event) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner,
                         consumer) != TU_UAPI_NOT_READY ||
        stream_tail(fixture, producer, &producer_after) ||
        stream_tail(fixture, consumer, &consumer_after) ||
        producer_after != producer_before + 1U ||
        consumer_after != consumer_before + 2U ||
        regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)] != physical_tail ||
        check_output_unsubmitted(fixture))
        return fail("no-progress", -1);
    if (tu_stream_pool_free_async(&fixture->owner,
                                   &free_op) != TU_UAPI_BUSY ||
        stream_tail(fixture, consumer, &consumer_after) ||
        consumer_after != consumer_before + 2U ||
        regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)] != physical_tail)
        return fail("duplicate-pending", -1);
    header(&linear.header, sizeof(linear));
    linear.context = fixture->context;
    linear.stream = producer;
    linear.pin = pin;
    linear.bo = fixture->input[0].bo;
    linear.bo_offset = fixture->input[0].offset;
    linear.bytes = U18_WORDS * sizeof(u32);
    linear.direction = TU_BO_COPY_H2D;
    header(&rectangle.header, sizeof(rectangle));
    rectangle.context = fixture->context;
    rectangle.stream = producer;
    rectangle.pin = pin;
    rectangle.bo = fixture->input[0].bo;
    rectangle.bo_offset = fixture->input[0].offset;
    rectangle.width_bytes = 32U;
    rectangle.height = 4U;
    rectangle.host_pitch = 32U;
    rectangle.bo_pitch = 32U;
    rectangle.direction = TU_BO_COPY_H2D;
    header(&d2d.header, sizeof(d2d));
    d2d.context = fixture->context;
    d2d.stream = producer;
    d2d.src_va = fixture->input[1].va;
    d2d.dst_va = fixture->input[0].va;
    d2d.bytes = U18_WORDS * sizeof(u32);
    if (enqueue_kernel(fixture, producer) != TU_UAPI_BUSY ||
        tu_stream_copy_async(&fixture->owner, &linear) != TU_UAPI_BUSY ||
        tu_stream_copy_2d_async(&fixture->owner,
                                 &rectangle) != TU_UAPI_BUSY ||
        tu_stream_copy_d2d_async(&fixture->owner,
                                  &d2d) != TU_UAPI_BUSY ||
        tu_bo_copy_user(&fixture->owner, fixture->context,
                         fixture->output_bo, 0U,
                         U18_REQUEST_RW, 128U,
                         TU_BO_COPY_H2D) != TU_UAPI_BUSY ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      fixture->input[0].handle) != TU_UAPI_BUSY ||
        stream_tail(fixture, producer, &producer_after) ||
        stream_tail(fixture, consumer, &consumer_after) ||
        producer_after != producer_before + 1U ||
        consumer_after != consumer_before + 2U ||
        regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)] != physical_tail)
        return fail("closing-reject", -1);
    if (progress_until(fixture, consumer, TU_UAPI_OK) ||
        tu_event_query(&fixture->owner, event) != TU_UAPI_OK ||
        check_output(fixture, true) ||
        check_input(fixture, 1U))
        return fail("ordered-result", -1);
    old = fixture->input[0];
    if (alloc_block(fixture, &replacement) ||
        replacement.bo != old.bo ||
        replacement.offset != old.offset ||
        replacement.va != old.va ||
        replacement.handle == old.handle ||
        tu_stream_pool_free_async(&fixture->owner,
                                   &free_op) != TU_UAPI_STALE ||
        stream_tail(fixture, consumer, &consumer_after) ||
        consumer_after != consumer_before + 2U ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      old.handle) != TU_UAPI_STALE ||
        tu_pin_unregister(&fixture->owner, pin) != TU_UAPI_OK ||
        tu_event_destroy(&fixture->owner, event) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, idle) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, consumer) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, producer) != TU_UAPI_OK)
        return fail("ordered-reuse", -1);
    fixture->input[0] = replacement;
    return 0;
}

static int syntax_fifo_cancel(TuU30Fixture *fixture)
{
    TuPoolFreeAsync request = {0};
    TuU30Block spare = {0}, foreign_block = {0};
    u64 stream = 0, event = 0, other_pool = 0;
    u64 before, after, old_handle;
    u32 physical_tail;

    if (alloc_block(fixture, &spare) ||
        tu_pool_create(&fixture->owner, fixture->context,
                        U18_PAGE, &other_pool) != TU_UAPI_OK ||
        tu_pool_alloc(&fixture->owner, other_pool, U18_PAGE,
                       &foreign_block.handle, &foreign_block.bo,
                       &foreign_block.offset, &foreign_block.va) !=
            TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &stream) != TU_UAPI_OK ||
        tu_event_create(&fixture->owner, fixture->context,
                         &event) != TU_UAPI_OK ||
        stream_tail(fixture, stream, &before))
        return fail("negative-setup", -1);
    physical_tail = regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)];
    free_request(fixture, stream, &spare, &request);
    *((TuPoolFreeAsync *)fixture->request_ro_page) = request;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_FREE_ASYNC,
                          U18_REQUEST_RO,
                          sizeof(request)) != TU_UAPI_OK ||
        stream_tail(fixture, stream, &after) || after != before + 1U ||
        regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)] != physical_tail ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      spare.handle) != TU_UAPI_BUSY ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_OK ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner,
                         stream) != TU_UAPI_CANCELLED ||
        regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)] != physical_tail)
        return fail("ro-queued-cancel", -1);
    if (tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &stream) != TU_UAPI_OK ||
        stream_tail(fixture, stream, &before))
        return fail("cancel-reopen", -1);
    free_request(fixture, stream, &spare, &request);
    physical_tail = regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_stream_pool_free_async(&fixture->foreign,
                                   &request) != TU_UAPI_STALE)
        return fail("foreign-owner", -1);
    request.pool = other_pool;
    if (tu_stream_pool_free_async(&fixture->owner,
                                   &request) != TU_UAPI_STALE)
        return fail("cross-pool", -1);
    request.pool = fixture->pool;
    request.context = 0U;
    if (tu_stream_pool_free_async(&fixture->owner,
                                   &request) != TU_UAPI_STALE)
        return fail("wrong-context", -1);
    request.context = fixture->context;
    request.block = ~0ULL;
    if (tu_stream_pool_free_async(&fixture->owner,
                                   &request) != TU_UAPI_STALE ||
        stream_tail(fixture, stream, &after) || after != before ||
        regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)] != physical_tail)
        return fail("negative-static", -1);
    request.block = spare.handle;
    request.header.size = sizeof(request) - 8U;
    *((TuPoolFreeAsync *)fixture->request_ro_page) = request;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_FREE_ASYNC,
                          U18_REQUEST_RO,
                          sizeof(request)) != TU_UAPI_INVALID ||
        stream_tail(fixture, stream, &after) || after != before)
        return fail("short-request", -1);
    request.header.size = sizeof(request);
    request.header.reserved[0] = 1U;
    *((TuPoolFreeAsync *)fixture->request_ro_page) = request;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_FREE_ASYNC,
                          U18_REQUEST_RO,
                          sizeof(request)) != TU_UAPI_INVALID ||
        stream_tail(fixture, stream, &after) || after != before)
        return fail("reserved-request", -1);
    for (u32 i = 0; i < TU_STREAM_FIFO_CAPACITY; ++i)
        if (tu_event_stream_wait(&fixture->owner,
                                  event, stream) != TU_UAPI_OK)
            return fail("fifo-fill", (int)i);
    free_request(fixture, stream, &spare, &request);
    if (stream_tail(fixture, stream, &before))
        return -1;
    physical_tail = regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_stream_pool_free_async(&fixture->owner,
                                   &request) != TU_UAPI_BUSY ||
        stream_tail(fixture, stream, &after) || after != before ||
        regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)] != physical_tail ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      spare.handle) != TU_UAPI_OK ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_event_destroy(&fixture->owner, event) != TU_UAPI_OK)
        return fail("fifo-rollback", -1);
    old_handle = spare.handle;
    if (alloc_block(fixture, &spare) ||
        spare.handle == old_handle ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      old_handle) != TU_UAPI_STALE ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      spare.handle) != TU_UAPI_OK ||
        tu_pool_free(&fixture->owner, other_pool,
                      foreign_block.handle) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, other_pool) != TU_UAPI_OK)
        return fail("negative-cleanup", -1);
    return 0;
}

static int started_kernel_cancel(TuU30Fixture *fixture)
{
    TuPoolFreeAsync request = {0};
    TuU30Block old = fixture->input[0], replacement = {0};
    u64 producer = 0, consumer = 0, event = 0;
    u64 canceled_before, retired_before;
    u32 before_tail, started_tail;

    if (seed_inputs(fixture) ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &producer) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &consumer) != TU_UAPI_OK ||
        tu_event_create(&fixture->owner, fixture->context,
                         &event) != TU_UAPI_OK ||
        enqueue_kernel(fixture, producer) != TU_UAPI_OK)
        return fail("started-setup", -1);
    before_tail = regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_stream_progress() != TU_UAPI_OK ||
        regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)] == before_tail ||
        tu_event_record(&fixture->owner,
                         event, producer) != TU_UAPI_OK ||
        tu_event_stream_wait(&fixture->owner,
                              event, consumer) != TU_UAPI_OK)
        return fail("started-param", -1);
    started_tail = regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)];
    canceled_before = tu_stream_exit_cancel_free_count();
    retired_before = tu_stream_free_retire_count();
    free_request(fixture, consumer, &fixture->input[0], &request);
    if (tu_stream_pool_free_async(&fixture->owner,
                                   &request) != TU_UAPI_OK ||
        tu_stream_cancel_owner(&fixture->owner) != TU_UAPI_OK ||
        tu_stream_cancel_owner(&fixture->owner) != TU_UAPI_OK ||
        tu_stream_exit_cancel_free_count() != canceled_before + 1U ||
        tu_stream_free_retire_count() != retired_before ||
        regs(0U)[GPGPU_REG_RING_TAIL / sizeof(u32)] != started_tail ||
        tu_stream_query(&fixture->owner,
                         consumer) != TU_UAPI_CANCELLED ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      old.handle) != TU_UAPI_BUSY ||
        progress_until(fixture, producer, TU_UAPI_OK) ||
        check_output(fixture, true) ||
        check_input(fixture, 0U) ||
        tu_event_query(&fixture->owner, event) != TU_UAPI_OK ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      old.handle) != TU_UAPI_OK ||
        alloc_block(fixture, &replacement) ||
        replacement.bo != old.bo ||
        replacement.offset != old.offset ||
        replacement.va != old.va ||
        replacement.handle == old.handle ||
        tu_event_destroy(&fixture->owner, event) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, consumer) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, producer) != TU_UAPI_OK)
        return fail("started-cancel", -1);
    fixture->input[0] = replacement;
    return 0;
}

static int release_fixture(TuU30Fixture *fixture)
{
    if (tu_module_unload(&fixture->owner,
                          fixture->module) != TU_UAPI_OK ||
        tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                         fixture->output_va, U18_PAGE) != TU_UAPI_OK ||
        tu_gpuva_release(&fixture->owner, fixture->context,
                          fixture->output_va, U18_PAGE) != TU_UAPI_OK ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->output_bo) != TU_UAPI_OK ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      fixture->input[0].handle) != TU_UAPI_OK ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      fixture->input[1].handle) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner,
                         fixture->pool) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("fixture-release", -1);
    return 0;
}

static int pending_reset(TuU30Fixture *fixture)
{
    static TuTask reset_owner = {.slot = 1U, .generation = 0x2871U};
    TuRing *ring = tu_bo_device_ring(0U);
    TuU30Block old = {0}, new_block = {0};
    TuPoolFreeAsync request = {0};
    u64 context = 0, pool = 0, stream = 0;
    u32 before = generation(0U);
    int status;

    if (!ring ||
        tu_context_create(&reset_owner, 0U,
                           &context) != TU_UAPI_OK ||
        tu_pool_create(&reset_owner, context,
                        U18_PAGE, &pool) != TU_UAPI_OK ||
        tu_pool_alloc(&reset_owner, pool, U18_PAGE,
                       &old.handle, &old.bo, &old.offset,
                       &old.va) != TU_UAPI_OK ||
        tu_stream_create(&reset_owner, context,
                          &stream) != TU_UAPI_OK)
        return fail("reset-setup", -1);
    header(&request.header, sizeof(request));
    request.context = context;
    request.stream = stream;
    request.pool = pool;
    request.block = old.handle;
    if (tu_stream_pool_free_async(&reset_owner,
                                   &request) != TU_UAPI_OK ||
        generation(0U) != before ||
        tu_pool_free(&reset_owner, pool,
                      old.handle) != TU_UAPI_BUSY ||
        tu_ring_init(ring, ring->card,
                      ring->offset, ring->entries) != 0 ||
        generation(0U) != before + 1U)
        return fail("explicit-ack", -1);
    status = tu_stream_progress();
    if (status != TU_UAPI_OK ||
        tu_stream_query(&reset_owner, stream) != TU_UAPI_STALE ||
        tu_stream_pool_free_async(&reset_owner,
                                   &request) != TU_UAPI_STALE ||
        tu_pool_free(&reset_owner, pool,
                      old.handle) != TU_UAPI_STALE ||
        tu_pool_alloc(&reset_owner, pool, U18_PAGE,
                       &new_block.handle, &new_block.bo,
                       &new_block.offset,
                       &new_block.va) != TU_UAPI_STALE ||
        tu_stream_drop_owner(&reset_owner) != TU_UAPI_OK ||
        tu_pool_drop_owner(&reset_owner) != TU_UAPI_OK ||
        tu_context_destroy(&reset_owner,
                            context) != TU_UAPI_OK ||
        generation(0U) != before + 1U ||
        check_peers(fixture))
        return fail("reset-stale-quiet", status);
    if (tu_context_create(&reset_owner, 0U,
                           &context) != TU_UAPI_OK ||
        tu_pool_create(&reset_owner, context,
                        U18_PAGE, &pool) != TU_UAPI_OK ||
        tu_pool_alloc(&reset_owner, pool, U18_PAGE,
                       &new_block.handle, &new_block.bo,
                       &new_block.offset,
                       &new_block.va) != TU_UAPI_OK ||
        tu_pool_free(&reset_owner, pool,
                      old.handle) != TU_UAPI_STALE ||
        tu_pool_free(&reset_owner, pool,
                      new_block.handle) != TU_UAPI_OK ||
        tu_pool_destroy(&reset_owner,
                         pool) != TU_UAPI_OK ||
        tu_context_destroy(&reset_owner,
                            context) != TU_UAPI_OK ||
        generation(0U) != before + 1U ||
        check_peers(fixture))
        return fail("new-generation", -1);
    return 0;
}

int tu_test_unit18(void)
{
    TuU30Fixture *fixture = &tu_u30_fixture;
    u64 before_bytes[6] = {0};
    u64 retired_frees_before, retired_frees, canceled_frees;
    u64 canceled_frees_before;
    u32 before_generation[6] = {0};

    if (!tu_device_count || tu_device_count > 6U)
        return fail("device-count", (int)tu_device_count);
    for (u32 card = 0; card < tu_device_count; ++card) {
        before_bytes[card] = tu_bo_free_bytes(card);
        before_generation[card] = generation(card);
    }
    retired_frees_before = tu_stream_free_retire_count();
    canceled_frees_before = tu_stream_exit_cancel_free_count();
    if (tu_run_user_unit(18U) != 0)
        return fail("user", -1);
    retired_frees = tu_stream_free_retire_count() - retired_frees_before;
    canceled_frees = tu_stream_exit_cancel_free_count() -
                     canceled_frees_before;
    if (retired_frees + canceled_frees !=
            2U * (tu_device_count + 1U) ||
        retired_frees < 2U * tu_device_count || canceled_frees > 2U) {
        tu_puts("TU U18 FREE COUNT retired=");
        tu_print_hex(retired_frees);
        tu_puts(" canceled=");
        tu_print_hex(canceled_frees);
        tu_puts(" expected=");
        tu_print_hex(2U * (tu_device_count + 1U));
        tu_puts("\n");
        return fail("user-free-accounting", -1);
    }
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_free_bytes(card) != before_bytes[card] ||
            generation(card) != before_generation[card])
            return fail("task-exit-capacity", (int)card);
    if (setup(fixture) || setup_peers(fixture) ||
        ordered_free(fixture) || syntax_fifo_cancel(fixture) ||
        started_kernel_cancel(fixture) ||
        check_peers(fixture) || release_fixture(fixture) ||
        pending_reset(fixture) || release_peers())
        return -1;
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    tu_puts("TU U18 CHECK ordered-free numeric=32 FIFO=4");
    tu_puts(" cancel-live reset-stale task-exit peers=");
    tu_print_dec(tu_device_count - 1U);
    tu_puts("\n");
    return 0;
}
