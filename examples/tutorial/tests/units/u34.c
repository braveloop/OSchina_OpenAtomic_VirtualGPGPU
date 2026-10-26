#include "bo.h"
#include "context.h"
#include "pin.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include "uapi.h"
#include <rvos/mmio.h>

#define U34_PAGE 4096U
#define U34_SPAN (4U * U34_PAGE)
#define U34_SOURCE 0x800000ULL
#define U34_TARGET 0x810000ULL
#define U34_REQUEST 0x820000ULL
#define U34_WIDTH 4109U
#define U34_HEIGHT 3U
#define U34_SOURCE_OFFSET 37U
#define U34_SOURCE_PITCH 4237U
#define U34_BO_OFFSET 53U
#define U34_BO_PITCH 4351U
#define U34_TARGET_OFFSET 61U
#define U34_TARGET_PITCH 4511U
#define U34_SMALL_WIDTH 73U
#define U34_SMALL_HEIGHT 5U
#define U34_SMALL_SOURCE_PITCH 127U
#define U34_SMALL_BO_PITCH 149U
#define U34_SMALL_TARGET_PITCH 181U
#define U34_PROGRESS_LIMIT 20000000U

typedef struct TuU25Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 source[4];
    u64 target[4];
    u64 request_page;
    u64 context;
    u64 bo;
    u64 source_pin;
    u64 target_pin;
    u64 stream;
} TuU25Fixture;

typedef struct TuU25Peer {
    TuTask owner;
    u64 context;
    u64 bo;
    u32 generation;
} TuU25Peer;

static TuU25Fixture tu_u25_fixture;
static TuU25Fixture tu_u25_fault;
static TuU25Peer tu_u25_peers[6];

static int fail(const char *phase, int status)
{
    tu_puts("TU U34 FAIL phase=");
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

static u8 value(u32 row, u32 byte)
{
    return (u8)(0x25U + row * 71U + byte * 13U + (byte >> 8));
}

static u8 page_byte(const u64 *pages, u32 absolute)
{
    return ((const u8 *)pages[absolute / U34_PAGE])
                     [absolute % U34_PAGE];
}

static void set_page_byte(const u64 *pages, u32 absolute, u8 byte)
{
    ((u8 *)pages[absolute / U34_PAGE])[absolute % U34_PAGE] = byte;
}

static int row_at(u32 position, u32 offset, u32 pitch, u32 width,
                  u32 height, u32 *row, u32 *column)
{
    for (u32 index = 0; index < height; ++index) {
        u32 begin = offset + index * pitch;

        if (position >= begin && position - begin < width) {
            *row = index;
            *column = position - begin;
            return 1;
        }
    }
    return 0;
}

static int add_mapping(TuU25Fixture *fixture, u64 virtual_base,
                       u64 *physical, u8 permissions, u32 count)
{
    for (u32 page = 0; page < count; ++page) {
        u64 gap = 0;

        if (tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                                  &physical[page]) != 0 ||
            tu_task_map_page(&fixture->owner,
                             virtual_base + (u64)page * U34_PAGE,
                             physical[page], permissions) != 0 ||
            tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                                  &gap) != 0)
            return fail("fragment-map", (int)page);
        memset((void *)physical[page], 0, U34_PAGE);
        if (page && physical[page] == physical[page - 1U] + U34_PAGE)
            return fail("not-fragmented", (int)page);
    }
    return 0;
}

static int setup_pages(TuU25Fixture *fixture, u32 generation)
{
    u64 root = 0;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = generation;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = generation + 1U;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE,
                              &root) != 0)
        return fail("root", -1);
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (add_mapping(fixture, U34_SOURCE, fixture->source,
                    PTE_U | PTE_R, 4U) ||
        add_mapping(fixture, U34_TARGET, fixture->target,
                    PTE_U | PTE_R | PTE_W, 4U) ||
        add_mapping(fixture, U34_REQUEST, &fixture->request_page,
                    PTE_U | PTE_R, 1U))
        return -1;
    return 0;
}

static int refs_zero(TuU25Fixture *fixture)
{
    for (u32 page = 0; page < fixture->owner.page_count; ++page)
        if (fixture->owner.pin_refs[page])
            return fail("pin-ref", (int)page);
    return 0;
}

static int transfer_page(TuTask *owner, u64 context, u64 bo,
                         u64 offset, DmaBuffer *bounce, bool from_vram)
{
    TuBoTransfer transfer = {0};
    int status = tu_bo_transfer_begin(owner, context, bo, offset,
                                      bounce->phys_addr, U34_PAGE,
                                      from_vram, &transfer);

    if (status != TU_UAPI_OK)
        return fail("dma-submit", status);
    status = TU_UAPI_NOT_READY;
    for (u32 attempt = 0; attempt < U34_PROGRESS_LIMIT; ++attempt) {
        status = tu_ring_poll(transfer.ring, transfer.seqno);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK)
        return fail("dma-fence", status);
    transfer.quiet = true;
    tu_bo_transfer_end(&transfer);
    return 0;
}

static int seed_bo(TuU25Fixture *fixture, bool rows)
{
    for (u32 page = 0; page < 16U; ++page) {
        u8 *bounce = fixture->bounce.cpu_addr;

        for (u32 byte = 0; byte < U34_PAGE; ++byte) {
            u32 absolute = page * U34_PAGE + byte;
            u32 row = 0, column = 0;

            bounce[byte] = rows &&
                row_at(absolute, U34_BO_OFFSET, U34_BO_PITCH,
                       U34_WIDTH, U34_HEIGHT, &row, &column) ?
                value(row, column) : 0x66U;
        }
        if (transfer_page(&fixture->owner, fixture->context, fixture->bo,
                          (u64)page * U34_PAGE, &fixture->bounce, false))
            return -1;
    }
    return 0;
}

static int check_bo(TuU25Fixture *fixture, bool rows)
{
    for (u32 page = 0; page < 16U; ++page) {
        u8 *bounce = fixture->bounce.cpu_addr;

        memset(bounce, 0, U34_PAGE);
        if (transfer_page(&fixture->owner, fixture->context, fixture->bo,
                          (u64)page * U34_PAGE, &fixture->bounce, true))
            return -1;
        for (u32 byte = 0; byte < U34_PAGE; ++byte) {
            u32 absolute = page * U34_PAGE + byte;
            u32 row = 0, column = 0;
            u8 expected = rows &&
                row_at(absolute, U34_BO_OFFSET, U34_BO_PITCH,
                       U34_WIDTH, U34_HEIGHT, &row, &column) ?
                value(row, column) : 0x66U;

            if (bounce[byte] != expected)
                return fail("bo-byte", (int)absolute);
        }
    }
    return 0;
}

static int check_host(TuU25Fixture *fixture, bool copied)
{
    for (u32 byte = 0; byte < U34_SPAN; ++byte) {
        u32 row = 0, column = 0;
        u8 source_expected =
            row_at(byte, U34_SOURCE_OFFSET, U34_SOURCE_PITCH,
                   U34_WIDTH, U34_HEIGHT, &row, &column) ?
            value(row, column) : 0xa5U;
        u8 target_expected = copied &&
            row_at(byte, U34_TARGET_OFFSET, U34_TARGET_PITCH,
                   U34_WIDTH, U34_HEIGHT, &row, &column) ?
            value(row, column) : 0x7bU;

        if (page_byte(fixture->source, byte) != source_expected ||
            page_byte(fixture->target, byte) != target_expected)
            return fail("host-byte", (int)byte);
    }
    return 0;
}

static int check_segments(TuU25Fixture *fixture)
{
    TuHostPin *pin = NULL;

    if (tu_pin_acquire(&fixture->owner, fixture->source_pin,
                       0, U34_SPAN, TU_HOST_ACCESS_READ,
                       &pin) != TU_UAPI_OK || !pin)
        return fail("pin-acquire", -1);
    for (u32 row = 0; row < U34_HEIGHT; ++row) {
        u32 done = 0;

        while (done < U34_WIDTH) {
            u64 gpa = 0;
            u32 bytes = 0;
            u32 absolute = U34_SOURCE_OFFSET +
                           row * U34_SOURCE_PITCH + done;
            u32 index = absolute / U34_PAGE;
            u32 offset = absolute % U34_PAGE;
            u32 remaining = U34_WIDTH - done;
            u32 expected_bytes = remaining < U34_PAGE - offset ?
                                 remaining : U34_PAGE - offset;

            if (tu_pin_segment(pin, absolute, remaining,
                               &gpa, &bytes) != TU_UAPI_OK ||
                gpa != fixture->source[index] + offset ||
                bytes != expected_bytes) {
                tu_pin_put(pin);
                return fail("pin-segment", (int)absolute);
            }
            done += bytes;
        }
    }
    tu_pin_put(pin);
    return 0;
}

static int progress_until(TuU25Fixture *fixture, int expected)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U34_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, fixture->stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", -1);
    }
    return status == expected ? 0 : fail("stream-status", status);
}

static TuCopy2DAsync make_copy(TuU25Fixture *fixture, bool d2h)
{
    TuCopy2DAsync request = {0};

    header(&request.header, sizeof(request));
    request.context = fixture->context;
    request.stream = fixture->stream;
    request.pin = d2h ? fixture->target_pin : fixture->source_pin;
    request.host_offset = d2h ? U34_TARGET_OFFSET : U34_SOURCE_OFFSET;
    request.bo = fixture->bo;
    request.bo_offset = U34_BO_OFFSET;
    request.width_bytes = U34_WIDTH;
    request.height = U34_HEIGHT;
    request.host_pitch = d2h ? U34_TARGET_PITCH : U34_SOURCE_PITCH;
    request.bo_pitch = U34_BO_PITCH;
    request.direction = d2h ? TU_BO_COPY_D2H : TU_BO_COPY_H2D;
    return request;
}

static int setup_peers(TuU25Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU25Peer *peer = &tu_u25_peers[card];
        volatile u32 *mmio =
            (volatile u32 *)tu_devices[card].bar[0].addr;

        memset(peer, 0, sizeof(*peer));
        peer->owner.slot = 0U;
        peer->owner.generation = 0x2500U + card;
        if (tu_context_create(&peer->owner, card,
                               &peer->context) != TU_UAPI_OK ||
            tu_bo_create(&peer->owner, peer->context,
                          65536ULL, &peer->bo) != TU_UAPI_OK)
            return fail("peer-setup", (int)card);
        for (u32 byte = 0; byte < U34_PAGE; ++byte)
            ((u8 *)fixture->bounce.cpu_addr)[byte] =
                (u8)(0x40U + card * 17U + byte);
        if (transfer_page(&peer->owner, peer->context, peer->bo,
                          0, &fixture->bounce, false))
            return -1;
        peer->generation =
            mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    }
    return 0;
}

static int check_peers(TuU25Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU25Peer *peer = &tu_u25_peers[card];
        volatile u32 *mmio =
            (volatile u32 *)tu_devices[card].bar[0].addr;

        memset(fixture->bounce.cpu_addr, 0, U34_PAGE);
        if (transfer_page(&peer->owner, peer->context, peer->bo,
                          0, &fixture->bounce, true) ||
            mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
                peer->generation)
            return fail("peer-generation", (int)card);
        for (u32 byte = 0; byte < U34_PAGE; ++byte)
            if (((u8 *)fixture->bounce.cpu_addr)[byte] !=
                (u8)(0x40U + card * 17U + byte))
                return fail("peer-byte", (int)card);
    }
    return 0;
}

static int release_peers(void)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU25Peer *peer = &tu_u25_peers[card];

        if (tu_bo_destroy(&peer->owner, peer->context,
                           peer->bo) != TU_UAPI_OK ||
            tu_context_destroy(&peer->owner,
                                peer->context) != TU_UAPI_OK)
            return fail("peer-release", (int)card);
        tu_task_release(&peer->owner);
    }
    return 0;
}

static int rejected_copy(TuTask *caller, TuCopy2DAsync *request,
                         int expected, TuTask *stream_owner,
                         u64 stream, u64 context, volatile u32 *mmio)
{
    TuContext *token = NULL;
    TuStreamPrefix prefix = {0};
    u32 tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    u64 before, after;
    int status;

    if (tu_context_acquire(stream_owner, context, &token) != TU_UAPI_OK ||
        tu_stream_prefix_capture(stream_owner, stream,
                                 token, &prefix) != TU_UAPI_OK)
        return fail("reject-before", -1);
    before = prefix.tail;
    tu_stream_prefix_put(&prefix);
    tu_context_put(token);
    status = tu_stream_copy_2d_async(caller, request);
    token = NULL;
    if (tu_context_acquire(stream_owner, context, &token) != TU_UAPI_OK ||
        tu_stream_prefix_capture(stream_owner, stream,
                                 token, &prefix) != TU_UAPI_OK)
        return fail("reject-after", -1);
    after = prefix.tail;
    tu_stream_prefix_put(&prefix);
    tu_context_put(token);
    if (status != expected || before != after ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("reject-state", status);
    return 0;
}

static int request_negatives(TuU25Fixture *fixture)
{
    volatile u32 *mmio =
        (volatile u32 *)tu_devices[0].bar[0].addr;
    TuCopy2DAsync normal = make_copy(fixture, false);
    TuCopy2DAsync bad = normal;
    u64 other_context = 0;
    u64 foreign_context = 0, foreign_stream = 0;
    u64 private_bo[2] = {0};
    const u32 roles[2] = {TU_BO_ROLE_MODULE_CODE,
                          TU_BO_ROLE_MODULE_PARAMS};

    bad.width_bytes = 0;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.height = 0;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.host_pitch = U34_WIDTH - 1U;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.bo_pitch = U34_WIDTH - 1U;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.host_pitch = ~0ULL;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.bo_pitch = ~0ULL;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.host_offset = ~0ULL;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.bo_offset = ~0ULL;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.height = ~0ULL;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.host_offset = U34_SPAN - 2U * U34_SOURCE_PITCH -
                      U34_WIDTH + 1U;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.bo_offset = 65536ULL - 2U * U34_BO_PITCH -
                    U34_WIDTH + 1U;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.direction = 2U;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = normal;
    bad.reserved = 1U;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    bad = make_copy(fixture, true);
    bad.pin = fixture->source_pin;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_INVALID,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio))
        return -1;
    if (tu_context_create(&fixture->owner, 0U,
                           &other_context) != TU_UAPI_OK)
        return fail("other-context", -1);
    bad = normal;
    bad.context = other_context;
    if (rejected_copy(&fixture->owner, &bad, TU_UAPI_STALE,
                      &fixture->owner, fixture->stream,
                      fixture->context, mmio) ||
        tu_context_destroy(&fixture->owner,
                            other_context) != TU_UAPI_OK)
        return fail("other-context-reject", -1);
    if (tu_context_create(&fixture->foreign, 0U,
                           &foreign_context) != TU_UAPI_OK ||
        tu_stream_create(&fixture->foreign, foreign_context,
                          &foreign_stream) != TU_UAPI_OK)
        return fail("foreign-setup", -1);
    bad = normal;
    bad.context = foreign_context;
    bad.stream = foreign_stream;
    if (rejected_copy(&fixture->foreign, &bad, TU_UAPI_STALE,
                      &fixture->foreign, foreign_stream,
                      foreign_context, mmio) ||
        tu_stream_destroy(&fixture->foreign,
                           foreign_stream) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->foreign,
                            foreign_context) != TU_UAPI_OK)
        return fail("foreign-reject", -1);
    for (u32 index = 0; index < 2U; ++index) {
        if (tu_bo_module_create(&fixture->owner, fixture->context,
                                 65536ULL, &private_bo[index]) !=
                TU_UAPI_OK ||
            tu_bo_module_mark(&fixture->owner, fixture->context,
                               private_bo[index], roles[index]) !=
                TU_UAPI_OK)
            return fail("private-setup", (int)index);
        bad = normal;
        bad.bo = private_bo[index];
        if (rejected_copy(&fixture->owner, &bad, TU_UAPI_BUSY,
                          &fixture->owner, fixture->stream,
                          fixture->context, mmio) ||
            tu_bo_module_destroy(&fixture->owner, fixture->context,
                                  private_bo[index], roles[index]) !=
                TU_UAPI_OK)
            return fail("private-reject", (int)index);
    }
    return 0;
}

static int check_small(TuU25Fixture *fixture)
{
    for (u32 byte = 0; byte < U34_SPAN; ++byte) {
        u32 row = 0, column = 0;
        u8 source_expected =
            row_at(byte, U34_SOURCE_OFFSET,
                   U34_SMALL_SOURCE_PITCH, U34_SMALL_WIDTH,
                   U34_SMALL_HEIGHT, &row, &column) ?
            value(row, column) : 0xa5U;
        u8 target_expected =
            row_at(byte, U34_TARGET_OFFSET,
                   U34_SMALL_TARGET_PITCH, U34_SMALL_WIDTH,
                   U34_SMALL_HEIGHT, &row, &column) ?
            value(row, column) : 0x7bU;

        if (page_byte(fixture->source, byte) != source_expected ||
            page_byte(fixture->target, byte) != target_expected)
            return fail("small-host", (int)byte);
    }
    for (u32 page = 0; page < 16U; ++page) {
        u8 *bounce = fixture->bounce.cpu_addr;

        if (transfer_page(&fixture->owner, fixture->context, fixture->bo,
                          (u64)page * U34_PAGE, &fixture->bounce, true))
            return -1;
        for (u32 byte = 0; byte < U34_PAGE; ++byte) {
            u32 absolute = page * U34_PAGE + byte;
            u32 row = 0, column = 0;
            u8 expected =
                row_at(absolute, U34_BO_OFFSET,
                       U34_SMALL_BO_PITCH, U34_SMALL_WIDTH,
                       U34_SMALL_HEIGHT, &row, &column) ?
                value(row, column) : 0x66U;

            if (bounce[byte] != expected)
                return fail("small-bo", (int)absolute);
        }
    }
    return 0;
}

static int small_shape(TuU25Fixture *fixture)
{
    TuCopy2DAsync h2d = make_copy(fixture, false);
    TuCopy2DAsync d2h = make_copy(fixture, true);

    for (u32 byte = 0; byte < U34_SPAN; ++byte) {
        set_page_byte(fixture->source, byte, 0xa5U);
        set_page_byte(fixture->target, byte, 0x7bU);
    }
    for (u32 row = 0; row < U34_SMALL_HEIGHT; ++row)
        for (u32 byte = 0; byte < U34_SMALL_WIDTH; ++byte)
            set_page_byte(fixture->source,
                          U34_SOURCE_OFFSET +
                          row * U34_SMALL_SOURCE_PITCH + byte,
                          value(row, byte));
    if (seed_bo(fixture, false))
        return -1;
    h2d.width_bytes = d2h.width_bytes = U34_SMALL_WIDTH;
    h2d.height = d2h.height = U34_SMALL_HEIGHT;
    h2d.host_pitch = U34_SMALL_SOURCE_PITCH;
    d2h.host_pitch = U34_SMALL_TARGET_PITCH;
    h2d.bo_pitch = d2h.bo_pitch = U34_SMALL_BO_PITCH;
    if (tu_stream_copy_2d_async(&fixture->owner, &h2d) != TU_UAPI_OK ||
        tu_stream_copy_2d_async(&fixture->owner, &d2h) != TU_UAPI_OK ||
        progress_until(fixture, TU_UAPI_OK) ||
        check_small(fixture))
        return fail("small-shape", -1);
    return 0;
}

static int normal_copy(TuU25Fixture *fixture)
{
    volatile u32 *mmio =
        (volatile u32 *)tu_devices[0].bar[0].addr;
    TuCopy2DAsync request;
    TuRing *ring = tu_bo_device_ring(0U);
    u32 tail_before;
    int status;

    if (!ring || setup_pages(fixture, 0x2500U))
        return fail("normal-pages", -1);
    for (u32 byte = 0; byte < U34_SPAN; ++byte) {
        set_page_byte(fixture->source, byte, 0xa5U);
        set_page_byte(fixture->target, byte, 0x7bU);
    }
    for (u32 row = 0; row < U34_HEIGHT; ++row)
        for (u32 byte = 0; byte < U34_WIDTH; ++byte)
            set_page_byte(fixture->source,
                          U34_SOURCE_OFFSET +
                          row * U34_SOURCE_PITCH + byte,
                          value(row, byte));
    if (tu_context_create(&fixture->owner, 0U,
                           &fixture->context) != TU_UAPI_OK ||
        tu_bo_create(&fixture->owner, fixture->context,
                      65536ULL, &fixture->bo) != TU_UAPI_OK ||
        dma_alloc_pages(0, &fixture->bounce) != 0 ||
        tu_pin_register(&fixture->owner, U34_SOURCE, U34_SPAN,
                        TU_HOST_ACCESS_READ,
                        &fixture->source_pin) != TU_UAPI_OK ||
        tu_pin_register(&fixture->owner, U34_TARGET, U34_SPAN,
                        TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
                        &fixture->target_pin) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->stream) != TU_UAPI_OK ||
        setup_peers(fixture) || check_segments(fixture) ||
        seed_bo(fixture, false) || check_host(fixture, false) ||
        request_negatives(fixture))
        return fail("normal-setup", -1);
    if (tu_pin_unregister(&fixture->owner,
                           fixture->source_pin) != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->target_pin) != TU_UAPI_OK ||
        refs_zero(fixture) ||
        tu_pin_register(&fixture->owner, U34_SOURCE, U34_SPAN,
                        TU_HOST_ACCESS_READ,
                        &fixture->source_pin) != TU_UAPI_OK ||
        tu_pin_register(&fixture->owner, U34_TARGET, U34_SPAN,
                        TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
                        &fixture->target_pin) != TU_UAPI_OK)
        return fail("reject-no-ref", -1);
    request = make_copy(fixture, false);
    *(TuCopy2DAsync *)fixture->request_page = request;
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_uapi_dispatch(&fixture->owner, TU_UAPI_COPY_2D_ASYNC,
                              U34_REQUEST, sizeof(request));
    if (status != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->source_pin) != TU_UAPI_BUSY ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo) != TU_UAPI_BUSY ||
        tu_stream_cancel_queued(&fixture->owner,
                                 fixture->stream) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner,
                         fixture->stream) != TU_UAPI_CANCELLED ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        check_bo(fixture, false) || check_host(fixture, false) ||
        check_peers(fixture))
        return fail("queued-cancel", status);
    if (tu_stream_destroy(&fixture->owner,
                           fixture->stream) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->stream) != TU_UAPI_OK)
        return fail("fresh-stream", -1);
    request = make_copy(fixture, false);
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_stream_copy_2d_async(&fixture->owner, &request);
    if (status != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] -
              tail_before) != 1U ||
        tu_stream_cancel_queued(&fixture->owner,
                                 fixture->stream) != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->source_pin) != TU_UAPI_BUSY ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo) != TU_UAPI_BUSY ||
        progress_until(fixture, TU_UAPI_OK) ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] -
              tail_before) != 6U ||
        check_bo(fixture, true) || check_peers(fixture))
        return fail("started-h2d", status);
    if (tu_stream_destroy(&fixture->owner,
                           fixture->stream) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->stream) != TU_UAPI_OK)
        return fail("after-started-cancel", -1);
    request = make_copy(fixture, true);
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_stream_copy_2d_async(&fixture->owner, &request);
    if (status != TU_UAPI_OK ||
        progress_until(fixture, TU_UAPI_OK) ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] -
              tail_before) != 6U ||
        check_host(fixture, true))
        return fail("large-d2h", status);
    if (small_shape(fixture) ||
        tu_stream_destroy(&fixture->owner,
                           fixture->stream) != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->source_pin) != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->target_pin) != TU_UAPI_OK ||
        refs_zero(fixture) ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("normal-cleanup", -1);
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    return 0;
}

static int check_fault_prefix(TuU25Fixture *fixture)
{
    const u32 first = U34_PAGE - U34_SOURCE_OFFSET;

    for (u32 byte = 0; byte < U34_SPAN; ++byte) {
        u8 expected = byte >= U34_SOURCE_OFFSET &&
                      byte < U34_SOURCE_OFFSET + first ?
                      value(0, byte - U34_SOURCE_OFFSET) : 0x77U;

        if (page_byte(fixture->target, byte) != expected)
            return fail("fault-prefix-byte", (int)byte);
    }
    return 0;
}

/* The intentional device fault runs last; recovery is an explicit reset. */
static int fault_after_first_segment(TuU25Fixture *fixture)
{
    volatile u32 *mmio =
        (volatile u32 *)tu_devices[0].bar[0].addr;
    TuRing *ring = tu_bo_device_ring(0U);
    TuCopy2DAsync request;
    const TuPciDevice *card;
    u64 ring_offset, first_seq;
    u32 entries, generation, tail_before;
    int status;

    if (!ring || setup_pages(fixture, 0x25f0U))
        return fail("fault-pages", -1);
    for (u32 byte = 0; byte < U34_SPAN; ++byte)
        set_page_byte(fixture->target, byte, 0x77U);
    if (tu_context_create(&fixture->owner, 0U,
                           &fixture->context) != TU_UAPI_OK ||
        tu_bo_create(&fixture->owner, fixture->context,
                      65536ULL, &fixture->bo) != TU_UAPI_OK ||
        dma_alloc_pages(0, &fixture->bounce) != 0 ||
        seed_bo(fixture, true) ||
        tu_pin_register(&fixture->owner,
                        U34_TARGET, U34_SPAN,
                        TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
                        &fixture->target_pin) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->stream) != TU_UAPI_OK)
        return fail("fault-setup", -1);
    card = ring->card;
    ring_offset = ring->offset;
    entries = ring->entries;
    generation = mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    first_seq = ring->next_seq;
    request = make_copy(fixture, true);
    request.host_offset = U34_SOURCE_OFFSET;
    request.host_pitch = U34_SOURCE_PITCH;
    if (tu_stream_copy_2d_async(&fixture->owner, &request) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK ||
        (u32)(mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] -
              tail_before) != 1U ||
        ring->next_seq != first_seq + 1U)
        return fail("fault-first-submit", -1);
    status = TU_UAPI_NOT_READY;
    for (u32 attempt = 0; attempt < U34_PROGRESS_LIMIT; ++attempt) {
        status = tu_ring_poll(ring, first_seq);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK || check_fault_prefix(fixture))
        return fail("fault-first-fence", status);
    mmio[TU_REG_VM_SELECT / sizeof(u32)] = TU_VM_MAX_CONTEXTS;
    mmio_mb();
    if (mmio[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
        GPGPU_ERR_INVALID_CMD ||
        mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation)
        return fail("fault-inject", -1);
    status = TU_UAPI_NOT_READY;
    for (u32 attempt = 0; attempt < U34_PROGRESS_LIMIT; ++attempt) {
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
        check_fault_prefix(fixture))
        return fail("fault-terminal", status);
    if (tu_stream_destroy(&fixture->owner,
                           fixture->stream) != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           fixture->target_pin) != TU_UAPI_OK ||
        refs_zero(fixture) ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("fault-quiet-cleanup", -1);
    if (tu_ring_init(ring, card, ring_offset, entries) != 0 ||
        mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            generation + 1U ||
        mmio[GPGPU_REG_ERROR_STATUS / sizeof(u32)] != 0 ||
        check_peers(fixture) || release_peers())
        return fail("fault-reset-peers", -1);
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    return 0;
}

int tu_test_unit34(void)
{
    if (tu_run_user_unit(34U) != 0)
        return fail("user", -1);
    if (normal_copy(&tu_u25_fixture) ||
        fault_after_first_segment(&tu_u25_fault))
        return -1;
    tu_puts("TU U34 CHECK pitched rows, guards, FIFO and quiet fault\n");
    return 0;
}
