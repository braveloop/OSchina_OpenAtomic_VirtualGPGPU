#include "bo.h"
#include "context.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "pin.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include "uapi.h"
#include <rvos/mmio.h>

#define U24_PAGE 4096U
#define U24_SPAN (3U * U24_PAGE)
#define U24_BASE 0x700000ULL
#define U24_OFFSET 37U
#define U24_PROGRESS_LIMIT 20000000U
#define U24_FAULT_BASE 0x780000ULL
#define U24_FAULT_BYTES (U24_PAGE + 128U)

typedef struct TuU24Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 physical[5];
    u64 context;
    u64 bo;
    u64 va;
    u64 pin;
} TuU24Fixture;

typedef struct TuU24Peer {
    TuTask owner;
    u64 context;
    u64 bo;
    u32 reset_generation;
} TuU24Peer;

typedef struct TuU24Fault {
    TuTask owner;
    DmaBuffer bounce;
    u64 physical[2];
    u64 context;
    u64 bo;
    u64 pin;
    u64 stream;
} TuU24Fault;

static TuU24Fixture tu_u24_fixture;
static TuU24Peer tu_u24_peers[6];
static TuU24Fault tu_u24_fault;

static int fail(const char *phase, int status)
{
    tu_puts("TU U24 FAIL phase=");
    tu_puts(phase);
    tu_puts(" status=");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static void header(TuUapiHeader *value, u32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

static u8 expected(u32 offset)
{
    return (u8)(0x24U + offset * 37U + (offset >> 8));
}

static int setup_user_pages(TuU24Fixture *fixture)
{
    u64 root = 0;

    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x2400U;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = 0x2401U;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE, &root) != 0)
        return fail("root", -1);
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    for (u32 index = 0; index < 5U; ++index) {
        u64 gap = 0;

        if (tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                                  &fixture->physical[index]) != 0 ||
            tu_task_map_page(&fixture->owner,
                             U24_BASE + (u64)index * U24_PAGE,
                             fixture->physical[index],
                             index == 4U ? PTE_U | PTE_R :
                             PTE_U | PTE_R | PTE_W) != 0)
            return fail("user-map", -1);
        if (index < 4U &&
            tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                                  &gap) != 0)
            return fail("gap", -1);
        memset((void *)fixture->physical[index], 0, U24_PAGE);
    }
    for (u32 index = 1U; index < 4U; ++index)
        if (fixture->physical[index] == fixture->physical[index - 1U] +
                                        U24_PAGE)
            return fail("physical-not-fragmented", (int)index);
    for (u32 offset = 0; offset < U24_SPAN; ++offset) {
        u32 position = U24_OFFSET + offset;

        ((u8 *)fixture->physical[position / U24_PAGE])
              [position % U24_PAGE] = expected(offset);
    }
    return 0;
}

static int refs_zero(TuU24Fixture *fixture)
{
    for (u32 index = 0; index < fixture->owner.page_count; ++index)
        if (fixture->owner.pin_refs[index])
            return fail("page-pin-ref", (int)index);
    return 0;
}

static int preflight_and_capacity(TuU24Fixture *fixture)
{
    TuHostRegister *readonly_register =
        (TuHostRegister *)fixture->physical[4];
    TuHostUnregister *readonly_unregister =
        (TuHostUnregister *)(fixture->physical[4] + 64U);
    u64 handle = 0;
    u64 handles[TU_PIN_CAPACITY] = {0};
    u64 bad = 0;

    header(&readonly_register->header, sizeof(*readonly_register));
    readonly_register->user_va = U24_BASE + U24_OFFSET;
    readonly_register->bytes = 4U;
    readonly_register->access = TU_HOST_ACCESS_READ;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_HOST_REGISTER,
                          U24_BASE + 4U * U24_PAGE,
                          sizeof(*readonly_register)) != TU_UAPI_FAULT ||
        readonly_register->pin || refs_zero(fixture))
        return fail("register-output-readonly", -1);
    if (tu_pin_register(&fixture->owner,
                        U24_BASE + 3U * U24_PAGE + U24_OFFSET,
                        U24_PAGE,
                        TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
                        &bad) != TU_UAPI_FAULT || bad || refs_zero(fixture))
        return fail("whole-ro-rollback", -1);
    if (tu_pin_register(&fixture->owner,
                        U24_BASE + 4U * U24_PAGE + U24_OFFSET,
                        U24_PAGE, TU_HOST_ACCESS_READ,
                        &bad) != TU_UAPI_FAULT || bad || refs_zero(fixture))
        return fail("whole-missing-rollback", -1);
    if (tu_pin_register(&fixture->owner,
                        U24_BASE + U24_OFFSET, 32U * U24_PAGE,
                        TU_HOST_ACCESS_READ,
                        &bad) != TU_UAPI_INVALID || bad || refs_zero(fixture))
        return fail("pin-33-pages", -1);
    if (tu_pin_register(&fixture->owner,
                        U24_BASE + 3U * U24_PAGE + U24_OFFSET,
                        U24_PAGE, TU_HOST_ACCESS_READ,
                        &handle) != TU_UAPI_OK || !handle ||
        tu_pin_unregister(&fixture->foreign, handle) != TU_UAPI_STALE)
        return fail("read-only-leaf", -1);
    header(&readonly_unregister->header, sizeof(*readonly_unregister));
    readonly_unregister->pin = handle;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_HOST_UNREGISTER,
                          U24_BASE + 4U * U24_PAGE + 64U,
                          sizeof(*readonly_unregister)) != TU_UAPI_OK ||
        refs_zero(fixture))
        return fail("unregister-input-readonly", -1);
    for (u32 index = 0; index < TU_PIN_CAPACITY; ++index)
        if (tu_pin_register(&fixture->owner,
                            U24_BASE + 256U + 8U * index, 4U,
                            TU_HOST_ACCESS_READ,
                            &handles[index]) != TU_UAPI_OK ||
            !handles[index])
            return fail("pin-capacity-fill", (int)index);
    if (tu_pin_unregister(&fixture->owner, handle) != TU_UAPI_STALE)
        return fail("pin-old-generation", -1);
    if (tu_pin_register(&fixture->owner, U24_BASE + 258U, 4U,
                        TU_HOST_ACCESS_READ,
                        &bad) != TU_UAPI_BUSY || bad)
        return fail("pin-overlap", -1);
    if (tu_pin_register(&fixture->owner, U24_BASE + 512U, 4U,
                        TU_HOST_ACCESS_READ,
                        &bad) != TU_UAPI_NO_MEMORY || bad)
        return fail("pin-capacity-limit", -1);
    for (u32 index = 0; index < TU_PIN_CAPACITY; ++index)
        if (tu_pin_unregister(&fixture->owner,
                              handles[index]) != TU_UAPI_OK)
            return fail("pin-capacity-drain", (int)index);
    return refs_zero(fixture);
}

static int check_segments(TuU24Fixture *fixture)
{
    TuHostPin *pin = NULL;
    u64 done = 0;

    if (tu_pin_acquire(&fixture->owner, fixture->pin, 0,
                       U24_SPAN, TU_HOST_ACCESS_READ,
                       &pin) != TU_UAPI_OK || !pin)
        return fail("pin-acquire", -1);
    while (done < U24_SPAN) {
        u64 physical = 0;
        u32 bytes = 0;
        u32 position = U24_OFFSET + (u32)done;
        u32 page = position / U24_PAGE;
        u32 offset = position % U24_PAGE;
        u32 remaining = U24_SPAN - (u32)done;
        u32 expected_bytes = remaining < U24_PAGE - offset ?
                             remaining : U24_PAGE - offset;

        if (tu_pin_segment(pin, done, remaining,
                           &physical, &bytes) != TU_UAPI_OK ||
            physical != fixture->physical[page] + offset ||
            bytes != expected_bytes) {
            tu_pin_put(pin);
            return fail("segment-physical", (int)page);
        }
        done += bytes;
    }
    tu_pin_put(pin);
    return done == U24_SPAN ? 0 : fail("segment-total", -1);
}

static int progress_until(TuU24Fixture *fixture, u64 stream, int expected)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U24_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("stream-progress", -1);
    }
    return status == expected ? 0 : fail("stream-result", status);
}

/* Observe an actual DMA Fence; this path never invokes implicit Reset. */
static int transfer_page(TuTask *owner, u64 context, u64 bo, u64 offset,
                         DmaBuffer *bounce, bool from_vram)
{
    TuBoTransfer transfer = {0};
    int status = tu_bo_transfer_begin(owner, context, bo, offset,
                                      bounce->phys_addr, U24_PAGE,
                                      from_vram, &transfer);

    if (status != TU_UAPI_OK)
        return fail("peer-submit", status);
    status = TU_UAPI_NOT_READY;
    for (u32 attempt = 0; attempt < U24_PROGRESS_LIMIT; ++attempt) {
        status = tu_ring_poll(transfer.ring, transfer.seqno);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK)
        return fail("peer-fence", status);
    transfer.quiet = true;
    tu_bo_transfer_end(&transfer);
    return 0;
}

static int setup_peers(TuU24Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU24Peer *peer = &tu_u24_peers[card];
        volatile u32 *mmio =
            (volatile u32 *)tu_devices[card].bar[0].addr;

        memset(peer, 0, sizeof(*peer));
        peer->owner.slot = 0U;
        peer->owner.generation = 0x2400U + card;
        if (tu_context_create(&peer->owner, card,
                               &peer->context) != TU_UAPI_OK ||
            tu_bo_create(&peer->owner, peer->context,
                          65536ULL, &peer->bo) != TU_UAPI_OK)
            return fail("peer-setup", (int)card);
        for (u32 byte = 0; byte < U24_PAGE; ++byte)
            ((u8 *)fixture->bounce.cpu_addr)[byte] =
                (u8)(0x40U + card * 17U + byte);
        if (transfer_page(&peer->owner, peer->context,
                          peer->bo, 0, &fixture->bounce, false))
            return -1;
        peer->reset_generation =
            mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    }
    return 0;
}

static int check_peers(TuU24Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU24Peer *peer = &tu_u24_peers[card];
        volatile u32 *mmio =
            (volatile u32 *)tu_devices[card].bar[0].addr;

        memset(fixture->bounce.cpu_addr, 0, U24_PAGE);
        if (transfer_page(&peer->owner, peer->context,
                          peer->bo, 0, &fixture->bounce, true) ||
            mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
                peer->reset_generation)
            return fail("peer-generation", (int)card);
        for (u32 byte = 0; byte < U24_PAGE; ++byte)
            if (((u8 *)fixture->bounce.cpu_addr)[byte] !=
                (u8)(0x40U + card * 17U + byte))
                return fail("peer-value", (int)card);
    }
    return 0;
}

static int release_peers(void)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU24Peer *peer = &tu_u24_peers[card];

        if (tu_bo_destroy(&peer->owner, peer->context,
                           peer->bo) != TU_UAPI_OK ||
            tu_context_destroy(&peer->owner,
                                peer->context) != TU_UAPI_OK)
            return fail("peer-destroy", (int)card);
        tu_task_release(&peer->owner);
    }
    return 0;
}

static int read_bo(TuU24Fixture *fixture)
{
    for (u32 done = 0; done < U24_SPAN; done += U24_PAGE) {
        TuBoTransfer transfer = {0};
        int status;

        memset(fixture->bounce.cpu_addr, 0, U24_PAGE);
        status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                                      fixture->bo, done,
                                      fixture->bounce.phys_addr,
                                      U24_PAGE, true, &transfer);
        if (status != TU_UAPI_OK)
            return fail("readback-submit", status);
        status = TU_UAPI_NOT_READY;
        for (u32 attempt = 0; attempt < U24_PROGRESS_LIMIT; ++attempt) {
            status = tu_ring_poll(transfer.ring, transfer.seqno);
            if (status != TU_UAPI_NOT_READY)
                break;
        }
        if (status != TU_UAPI_OK)
            return fail("readback-fence", status);
        transfer.quiet = true;
        tu_bo_transfer_end(&transfer);
        for (u32 byte = 0; byte < U24_PAGE; ++byte)
            if (((u8 *)fixture->bounce.cpu_addr)[byte] !=
                expected(done + byte))
                return fail("readback-byte", (int)(done + byte));
    }
    return 0;
}

static int read_host_after_d2h(TuU24Fixture *fixture)
{
    for (u32 offset = 0; offset < U24_SPAN; ++offset) {
        u32 position = U24_OFFSET + offset;
        u8 actual = ((u8 *)fixture->physical[position / U24_PAGE])
                         [position % U24_PAGE];

        if (actual != expected(offset))
            return fail("d2h-host-value", (int)offset);
    }
    for (u32 byte = 0; byte < U24_OFFSET; ++byte)
        if (((u8 *)fixture->physical[0])[byte] != 0)
            return fail("d2h-front-guard", (int)byte);
    for (u32 byte = U24_OFFSET; byte < U24_PAGE; ++byte)
        if (((u8 *)fixture->physical[3])[byte] != 0)
            return fail("d2h-back-guard", (int)byte);
    return 0;
}

static int rejected_copy(TuTask *caller, TuCopyAsync *request,
                         int expected_status, TuTask *stream_owner,
                         u64 stream, u64 context, volatile u32 *mmio)
{
    TuContext *token = NULL;
    TuStreamPrefix prefix = {0};
    u64 before;
    u32 ring_tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    int status;

    if (tu_context_acquire(stream_owner, context, &token) != TU_UAPI_OK)
        return fail("reject-prefix-before", -1);
    if (tu_stream_prefix_capture(stream_owner, stream,
                                 token, &prefix) != TU_UAPI_OK) {
        tu_context_put(token);
        return fail("reject-prefix-before", -1);
    }
    before = prefix.tail;
    tu_stream_prefix_put(&prefix);
    tu_context_put(token);
    status = tu_stream_copy_async(caller, request);
    token = NULL;
    if (tu_context_acquire(stream_owner, context, &token) != TU_UAPI_OK)
        return fail("reject-prefix-after", -1);
    if (tu_stream_prefix_capture(stream_owner, stream,
                                 token, &prefix) != TU_UAPI_OK) {
        tu_context_put(token);
        return fail("reject-prefix-after", -1);
    }
    u64 after = prefix.tail;

    tu_stream_prefix_put(&prefix);
    tu_context_put(token);
    if (status != expected_status || after != before ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != ring_tail)
        return fail("reject-copy-state", status);
    return 0;
}

static int copy_request_negatives(TuU24Fixture *fixture,
                                  TuCopyAsync *request, u64 stream,
                                  volatile u32 *mmio)
{
    TuCopyAsync bad = *request;
    u64 second_context = 0;
    u64 foreign_context = 0;
    u64 foreign_stream = 0;
    u64 private_bo[2] = {0};
    const u32 roles[2] = {TU_BO_ROLE_MODULE_CODE,
                          TU_BO_ROLE_MODULE_PARAMS};

    bad.bytes = 0;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, stream, fixture->context, mmio))
        return -1;
    bad = *request;
    bad.direction = 2U;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, stream, fixture->context, mmio))
        return -1;
    bad = *request;
    bad.host_offset = ~0ULL;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, stream, fixture->context, mmio))
        return -1;
    bad = *request;
    bad.bo_offset = ~0ULL;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, stream, fixture->context, mmio))
        return -1;
    if (tu_context_create(&fixture->owner, 0U,
                           &second_context) != TU_UAPI_OK)
        return fail("second-context", -1);
    bad = *request;
    bad.context = second_context;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_STALE,
                      &fixture->owner, stream, fixture->context, mmio) ||
        tu_context_destroy(&fixture->owner,
                            second_context) != TU_UAPI_OK)
        return fail("copy-context-mismatch", -1);
    if (tu_context_create(&fixture->foreign, 0U,
                           &foreign_context) != TU_UAPI_OK ||
        tu_stream_create(&fixture->foreign, foreign_context,
                          &foreign_stream) != TU_UAPI_OK)
        return fail("foreign-copy-setup", -1);
    bad = *request;
    bad.context = foreign_context;
    bad.stream = foreign_stream;
    if (rejected_copy(&fixture->foreign, &bad, TU_UAPI_STALE,
                      &fixture->foreign, foreign_stream,
                      foreign_context, mmio) ||
        tu_stream_destroy(&fixture->foreign,
                           foreign_stream) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->foreign,
                            foreign_context) != TU_UAPI_OK)
        return fail("copy-foreign-pin", -1);
    for (u32 i = 0; i < 2U; ++i) {
        if (tu_bo_module_create(&fixture->owner, fixture->context,
                                 65536ULL, &private_bo[i]) != TU_UAPI_OK ||
            tu_bo_module_mark(&fixture->owner, fixture->context,
                               private_bo[i], roles[i]) != TU_UAPI_OK)
            return fail("private-bo-setup", (int)i);
        bad = *request;
        bad.bo = private_bo[i];
        if (rejected_copy(&fixture->owner, &bad, TU_UAPI_BUSY,
                          &fixture->owner, stream,
                          fixture->context, mmio) ||
            tu_bo_module_destroy(&fixture->owner,
                                  fixture->context,
                                  private_bo[i], roles[i]) != TU_UAPI_OK)
            return fail("private-bo-copy", (int)i);
    }
    return 0;
}

static int trusted_copy(TuU24Fixture *fixture)
{
    volatile u32 *mmio =
        (volatile u32 *)tu_devices[0].bar[0].addr;
    TuCopyAsync request = {0};
    u64 stream = 0;
    u32 tail_before;
    int status;

    if (tu_context_create(&fixture->owner, 0U,
                           &fixture->context) != TU_UAPI_OK ||
        tu_bo_create(&fixture->owner, fixture->context,
                      65536ULL, &fixture->bo) != TU_UAPI_OK ||
        tu_gpuva_reserve(&fixture->owner, fixture->context,
                          0x40000ULL, 65536ULL,
                          &fixture->va) != TU_UAPI_OK ||
        dma_alloc_pages(0, &fixture->bounce) != 0 ||
        tu_pin_register(&fixture->owner,
                        U24_BASE + U24_OFFSET, U24_SPAN,
                        TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
                        &fixture->pin) != TU_UAPI_OK ||
        setup_peers(fixture) ||
        check_segments(fixture))
        return fail("trusted-setup", -1);
    header(&request.header, sizeof(request));
    request.context = fixture->context;
    request.pin = fixture->pin;
    request.bo = fixture->bo;
    request.bytes = U24_SPAN;
    request.direction = TU_BO_COPY_H2D;
    if (tu_stream_create(&fixture->owner, fixture->context,
                          &stream) != TU_UAPI_OK)
        return fail("stream-create", -1);
    request.stream = stream;
    if (copy_request_negatives(fixture, &request, stream, mmio))
        return -1;
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_stream_copy_async(&fixture->owner, &request);
    if (status != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->pin) != TU_UAPI_BUSY ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo) != TU_UAPI_BUSY ||
        tu_gpu_vm_map(&fixture->owner, fixture->context,
                       fixture->va, fixture->bo, 0U, 65536ULL,
                       TU_VM_ACCESS_R | TU_VM_ACCESS_W) != TU_UAPI_BUSY ||
        check_peers(fixture) ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner,
                         stream) != TU_UAPI_CANCELLED ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        tu_stream_destroy(&fixture->owner,
                           stream) != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->pin) != TU_UAPI_OK ||
        refs_zero(fixture))
        return fail("queued-holds-cancel", status);
    fixture->pin = 0;
    stream = 0;
    if (tu_pin_register(&fixture->owner,
                        U24_BASE + U24_OFFSET, U24_SPAN,
                        TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
                        &fixture->pin) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &stream) != TU_UAPI_OK)
        return fail("fresh-after-cancel", -1);
    request.pin = fixture->pin;
    request.stream = stream;
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_stream_copy_async(&fixture->owner, &request);
    if (status != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] - tail_before) != 1U ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->pin) != TU_UAPI_BUSY ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo) != TU_UAPI_BUSY ||
        progress_until(fixture, stream, TU_UAPI_OK) ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] - tail_before) != 4U ||
        tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK ||
        read_bo(fixture))
        return fail("segmented-h2d", status);
    for (u32 offset = 0; offset < U24_SPAN; ++offset) {
        u32 position = U24_OFFSET + offset;

        ((u8 *)fixture->physical[position / U24_PAGE])
              [position % U24_PAGE] = 0x5aU;
    }
    stream = 0;
    if (tu_stream_create(&fixture->owner, fixture->context,
                          &stream) != TU_UAPI_OK)
        return fail("d2h-stream", -1);
    request.stream = stream;
    request.direction = TU_BO_COPY_D2H;
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_stream_copy_async(&fixture->owner, &request);
    if (status != TU_UAPI_OK ||
        progress_until(fixture, stream, TU_UAPI_OK) ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] - tail_before) != 4U ||
        read_host_after_d2h(fixture) ||
        tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->pin) != TU_UAPI_OK ||
        refs_zero(fixture))
        return fail("segmented-d2h", status);
    fixture->pin = 0;
    if (tu_gpuva_release(&fixture->owner, fixture->context,
                          fixture->va, 65536ULL) != TU_UAPI_OK ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK ||
        release_peers())
        return fail("trusted-destroy", -1);
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    return 0;
}

static u8 fault_data(u32 offset)
{
    return (u8)(0x91U + offset * 13U + (offset >> 9));
}

static int fault_setup(TuU24Fault *fixture)
{
    u64 root = 0;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x24f0U;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE, &root) != 0)
        return fail("fault-root", -1);
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    for (u32 page = 0; page < 2U; ++page) {
        if (tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                                  &fixture->physical[page]) != 0 ||
            tu_task_map_page(&fixture->owner,
                             U24_FAULT_BASE + (u64)page * U24_PAGE,
                             fixture->physical[page],
                             PTE_U | PTE_R | PTE_W) != 0)
            return fail("fault-map", (int)page);
        memset((void *)fixture->physical[page], 0x77, U24_PAGE);
    }
    if (tu_context_create(&fixture->owner, 0U,
                           &fixture->context) != TU_UAPI_OK ||
        tu_bo_create(&fixture->owner, fixture->context,
                      65536ULL, &fixture->bo) != TU_UAPI_OK ||
        dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("fault-objects", -1);
    for (u32 page = 0; page < 2U; ++page) {
        for (u32 byte = 0; byte < U24_PAGE; ++byte)
            ((u8 *)fixture->bounce.cpu_addr)[byte] =
                fault_data(page * U24_PAGE + byte);
        if (transfer_page(&fixture->owner, fixture->context,
                          fixture->bo, (u64)page * U24_PAGE,
                          &fixture->bounce, false))
            return -1;
    }
    if (tu_pin_register(&fixture->owner,
                        U24_FAULT_BASE + U24_OFFSET,
                        U24_FAULT_BYTES,
                        TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
                        &fixture->pin) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->stream) != TU_UAPI_OK)
        return fail("fault-pin-stream", -1);
    return 0;
}

static int fault_host_prefix(TuU24Fault *fixture)
{
    u32 first_segment = U24_PAGE - U24_OFFSET;

    for (u32 byte = 0; byte < 2U * U24_PAGE; ++byte) {
        u8 actual = ((u8 *)fixture->physical[byte / U24_PAGE])
                         [byte % U24_PAGE];
        u8 expected_byte = byte >= U24_OFFSET &&
                           byte < U24_OFFSET + first_segment ?
                           fault_data(byte - U24_OFFSET) : 0x77U;

        if (actual != expected_byte)
            return fail("fault-prefix-byte", (int)byte);
    }
    return 0;
}

/* The sole intentionally faulted case runs last; recovery is explicit. */
static int partial_fault_after_first_dma(void)
{
    TuU24Fault *fixture = &tu_u24_fault;
    volatile u32 *mmio =
        (volatile u32 *)tu_devices[0].bar[0].addr;
    TuRing *ring = tu_bo_device_ring(0U);
    TuCopyAsync request = {0};
    const TuPciDevice *card;
    u64 ring_offset, first_seq;
    u32 entries, generation, tail_before;
    int status;

    if (!ring || fault_setup(fixture))
        return fail("fault-setup", -1);
    card = ring->card;
    ring_offset = ring->offset;
    entries = ring->entries;
    generation = mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    first_seq = ring->next_seq;
    header(&request.header, sizeof(request));
    request.context = fixture->context;
    request.stream = fixture->stream;
    request.pin = fixture->pin;
    request.bo = fixture->bo;
    request.bytes = U24_FAULT_BYTES;
    request.direction = TU_BO_COPY_D2H;
    if (tu_stream_copy_async(&fixture->owner, &request) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] - tail_before) != 1U ||
        ring->next_seq != first_seq + 1U)
        return fail("fault-first-submit", -1);
    status = TU_UAPI_NOT_READY;
    for (u32 attempt = 0; attempt < U24_PROGRESS_LIMIT; ++attempt) {
        status = tu_ring_poll(ring, first_seq);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK || fault_host_prefix(fixture))
        return fail("fault-first-complete", status);
    mmio[TU_REG_VM_SELECT / sizeof(u32)] = TU_VM_MAX_CONTEXTS;
    mmio_mb();
    if (mmio[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
        GPGPU_ERR_INVALID_CMD ||
        mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation)
        return fail("fault-inject", -1);
    status = TU_UAPI_NOT_READY;
    for (u32 attempt = 0; attempt < U24_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, fixture->stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("fault-progress", -1);
    }
    if (status != TU_UAPI_EXECUTION ||
        (mmio[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
         GPGPU_STATUS_BUSY) ||
        mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation ||
        fault_host_prefix(fixture))
        return fail("fault-terminal", status);
    if (tu_stream_destroy(&fixture->owner,
                           fixture->stream) != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->pin) != TU_UAPI_OK ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("fault-quiet-cleanup", -1);
    for (u32 page = 0; page < fixture->owner.page_count; ++page)
        if (fixture->owner.pin_refs[page])
            return fail("fault-pin-leak", (int)page);
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    if (tu_ring_init(ring, card, ring_offset, entries) != 0 ||
        mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation + 1U ||
        mmio[GPGPU_REG_ERROR_STATUS / sizeof(u32)] != 0)
        return fail("fault-explicit-reset", -1);
    return 0;
}

int tu_test_unit24(void)
{
    TuU24Fixture *fixture = &tu_u24_fixture;

    if (tu_run_user_unit(24U) != 0)
        return fail("user", -1);
    memset(fixture, 0, sizeof(*fixture));
    if (setup_user_pages(fixture) ||
        preflight_and_capacity(fixture) ||
        trusted_copy(fixture) ||
        partial_fault_after_first_dma())
        return -1;
    tu_puts("TU U24 CHECK pinned fragmented GPA, FIFO copy and lifetime\n");
    return 0;
}
