#include "bo.h"
#include "context.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include "uapi.h"
#include <rvos/mmio.h>

#define U35_PAGE 65536ULL
#define U35_SPAN (2ULL * U35_PAGE)
#define U35_SOURCE_VA 0x40000ULL
#define U35_TARGET_VA 0x60000ULL
#define U35_ALIAS_VA 0xa0000ULL
#define U35_OVERLAP_VA 0xc0000ULL
#define U35_SRC_OFFSET 17ULL
#define U35_DST_OFFSET 29ULL
#define U35_BYTES (U35_PAGE + 4096ULL + 37ULL)
#define U35_REQUEST_VA 0x900000ULL
#define U35_PROGRESS_LIMIT 20000000U

typedef struct TuU26Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 request_page;
    u64 context;
    u64 bo[2];
    u64 stream;
    u64 other_context;
    u64 other_bo;
    u64 other_va;
    u64 target_offset;
    u32 generation;
} TuU26Fixture;

typedef struct TuU26Peer {
    TuTask owner;
    u64 context;
    u64 bo;
    u32 generation;
} TuU26Peer;

static TuU26Fixture tu_u26_fixture;
static TuU26Fixture tu_u26_fault;
static TuU26Peer tu_u26_peers[6];

static int fail(const char *phase, int status)
{
    tu_puts("TU U35 FAIL phase=");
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

static u8 pattern(u32 card, u32 byte)
{
    return (u8)(0x26U + card * 19U + byte * 7U + (byte >> 8));
}

static TuCopyD2DAsync request(TuU26Fixture *fixture)
{
    TuCopyD2DAsync copy = {0};

    header(&copy.header, sizeof(copy));
    copy.context = fixture->context;
    copy.stream = fixture->stream;
    copy.src_va = U35_SOURCE_VA + U35_SRC_OFFSET;
    copy.dst_va = U35_TARGET_VA + U35_DST_OFFSET;
    copy.bytes = U35_BYTES;
    return copy;
}

static int transfer(TuTask *owner, u64 context, u64 bo,
                    u64 offset, DmaBuffer *bounce, bool from_vram)
{
    TuBoTransfer copy = {0};
    int status = tu_bo_transfer_begin(owner, context, bo, offset,
                                      bounce->phys_addr, 4096U,
                                      from_vram, &copy);

    if (status != TU_UAPI_OK)
        return fail("bo-submit", status);
    status = TU_UAPI_NOT_READY;
    for (u32 attempt = 0; attempt < U35_PROGRESS_LIMIT; ++attempt) {
        status = tu_ring_poll(copy.ring, copy.seqno);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK)
        return fail("bo-fence", status);
    copy.quiet = true;
    tu_bo_transfer_end(&copy);
    return 0;
}

static int fill_bo(TuU26Fixture *fixture, u32 object, bool source)
{
    for (u32 page = 0; page < 32U; ++page) {
        u8 *bytes = fixture->bounce.cpu_addr;

        for (u32 i = 0; i < 4096U; ++i)
            bytes[i] = source ? pattern(0U, page * 4096U + i) : 0x6dU;
        if (transfer(&fixture->owner, fixture->context,
                     fixture->bo[object], (u64)page * 4096U,
                     &fixture->bounce, false))
            return -1;
    }
    return 0;
}

static int check_bo(TuU26Fixture *fixture, u32 object, bool copied)
{
    for (u32 page = 0; page < 32U; ++page) {
        u8 *bytes = fixture->bounce.cpu_addr;

        memset(bytes, 0, 4096U);
        if (transfer(&fixture->owner, fixture->context,
                     fixture->bo[object], (u64)page * 4096U,
                     &fixture->bounce, true))
            return -1;
        for (u32 i = 0; i < 4096U; ++i) {
            u32 position = page * 4096U + i;
            u8 expected = object == 0U ? pattern(0U, position) :
                copied && position >= U35_DST_OFFSET &&
                (u64)position - U35_DST_OFFSET < U35_BYTES ?
                pattern(0U, (u32)(U35_SRC_OFFSET + position -
                                  U35_DST_OFFSET)) : 0x6dU;

            if (bytes[i] != expected)
                return fail("bo-byte", (int)position);
        }
    }
    return 0;
}

static int map_bo(TuU26Fixture *fixture, u32 object, u64 va,
                  u64 offset, u64 bytes, u32 permissions)
{
    u64 actual = 0;
    int status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                   va, bytes, &actual);

    if (status != TU_UAPI_OK || actual != va)
        return fail("reserve", status);
    status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                           va, fixture->bo[object], offset,
                           bytes, permissions);
    return status == TU_UAPI_OK ? 0 : fail("map", status);
}

static int unmap_bo(TuU26Fixture *fixture, u64 va, u64 bytes)
{
    if (tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                         va, bytes) != TU_UAPI_OK ||
        tu_gpuva_release(&fixture->owner, fixture->context,
                          va, bytes) != TU_UAPI_OK)
        return fail("unmap", (int)va);
    return 0;
}

static int setup(TuU26Fixture *fixture, u32 generation)
{
    u64 root = 0;
    TuBo *target = NULL;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = generation;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = generation + 1U;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE,
                              &root) != 0)
        return fail("task-root", -1);
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                              &fixture->request_page) != 0 ||
        tu_task_map_page(&fixture->owner, U35_REQUEST_VA,
                         fixture->request_page, PTE_U | PTE_R) != 0 ||
        tu_context_create(&fixture->owner, 0U,
                           &fixture->context) != TU_UAPI_OK ||
        dma_alloc_pages(0, &fixture->bounce) != 0 ||
        tu_bo_create(&fixture->owner, fixture->context,
                      U35_SPAN, &fixture->bo[0]) != TU_UAPI_OK ||
        tu_bo_create(&fixture->owner, fixture->context,
                      U35_SPAN, &fixture->bo[1]) != TU_UAPI_OK ||
        map_bo(fixture, 0U, U35_SOURCE_VA, 0,
                U35_SPAN, TU_VM_ACCESS_R) ||
        map_bo(fixture, 1U, U35_TARGET_VA, 0,
                U35_SPAN, TU_VM_ACCESS_R | TU_VM_ACCESS_W) ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->stream) != TU_UAPI_OK ||
        fill_bo(fixture, 0U, true) || fill_bo(fixture, 1U, false))
        return fail("setup", -1);
    if (tu_bo_map_acquire(&fixture->owner, fixture->context,
                           fixture->bo[1], 0, U35_SPAN,
                           &target, &fixture->target_offset) != TU_UAPI_OK ||
        fixture->target_offset + U35_SPAN > TU_MAPPED_VRAM_SIZE)
        return fail("target-bar2", -1);
    tu_bo_map_release(target);
    fixture->generation =
        ((volatile u32 *)tu_devices[0].bar[0].addr)
            [GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    return 0;
}

static int setup_peers(TuU26Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU26Peer *peer = &tu_u26_peers[card];
        volatile u32 *mmio =
            (volatile u32 *)tu_devices[card].bar[0].addr;

        memset(peer, 0, sizeof(*peer));
        peer->owner.slot = 0U;
        peer->owner.generation = 0x2600U + card;
        if (tu_context_create(&peer->owner, card,
                               &peer->context) != TU_UAPI_OK ||
            tu_bo_create(&peer->owner, peer->context,
                          U35_PAGE, &peer->bo) != TU_UAPI_OK)
            return fail("peer-setup", (int)card);
        for (u32 byte = 0; byte < 4096U; ++byte)
            ((u8 *)fixture->bounce.cpu_addr)[byte] =
                (u8)(0x40U + card * 23U + byte);
        if (transfer(&peer->owner, peer->context, peer->bo,
                     0, &fixture->bounce, false))
            return -1;
        peer->generation =
            mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    }
    return 0;
}

static int check_peers(TuU26Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU26Peer *peer = &tu_u26_peers[card];
        volatile u32 *mmio =
            (volatile u32 *)tu_devices[card].bar[0].addr;

        memset(fixture->bounce.cpu_addr, 0, 4096U);
        if (transfer(&peer->owner, peer->context, peer->bo,
                     0, &fixture->bounce, true) ||
            mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
                peer->generation)
            return fail("peer-generation", (int)card);
        for (u32 byte = 0; byte < 4096U; ++byte)
            if (((u8 *)fixture->bounce.cpu_addr)[byte] !=
                (u8)(0x40U + card * 23U + byte))
                return fail("peer-byte", (int)card);
    }
    return 0;
}

static int release_peers(void)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU26Peer *peer = &tu_u26_peers[card];

        if (tu_bo_destroy(&peer->owner, peer->context,
                           peer->bo) != TU_UAPI_OK ||
            tu_context_destroy(&peer->owner,
                                peer->context) != TU_UAPI_OK)
            return fail("peer-release", (int)card);
        tu_task_release(&peer->owner);
    }
    return 0;
}

static u64 read64(volatile u32 *mmio, u32 low, u32 high)
{
    return (u64)mmio[low / sizeof(u32)] |
           ((u64)mmio[high / sizeof(u32)] << 32);
}

static int clear_pte(TuU26Fixture *fixture, u64 va, u64 bits)
{
    volatile u32 *mmio = (volatile u32 *)tu_devices[0].bar[0].addr;
    TuContext *context = NULL;
    TuRing *ring = tu_bo_device_ring(0U);
    u64 root, table, entry = 0;
    u32 slot, index, serial;
    u8 *bytes;

    if (!ring || tu_context_resolve(&fixture->owner, fixture->context,
                                     &context) != TU_UAPI_OK)
        return fail("pte-context", -1);
    slot = tu_context_slot(context);
    mmio[TU_REG_VM_SELECT / sizeof(u32)] = slot;
    mmio_mb();
    root = read64(mmio, TU_REG_VM_ROOT_LO, TU_REG_VM_ROOT_HI);
    if (!root || (root & (TU_VM_TABLE_ALIGN - 1U)) ||
        mmio[TU_REG_VM_SELECT / sizeof(u32)] != slot)
        return fail("pte-root", (int)slot);
    table = root + TU_VM_TABLE_ALIGN * (1U + ((u32)va >> 24));
    index = ((u32)va >> TU_VM_PAGE_SHIFT) & 0xffU;
    mmio[TU_REG_VM_CONTROL / sizeof(u32)] = 0;
    mmio_mb();
    if (tu_dma_transfer(ring, fixture->bounce.phys_addr, table,
                        TU_DMA_PAGE_BYTES, true) != 0)
        return fail("pte-read", -1);
    bytes = (u8 *)fixture->bounce.cpu_addr + index * sizeof(u64);
    for (u32 i = 0; i < 8U; ++i)
        entry |= (u64)bytes[i] << (i * 8U);
    if ((entry & (TU_VM_PTE_VALID | TU_VM_PTE_LEAF)) !=
        (TU_VM_PTE_VALID | TU_VM_PTE_LEAF) || !(entry & bits))
        return fail("pte-original", (int)entry);
    entry &= ~bits;
    for (u32 i = 0; i < 8U; ++i)
        bytes[i] = (u8)(entry >> (i * 8U));
    if (tu_dma_transfer(ring, fixture->bounce.phys_addr, table,
                        TU_DMA_PAGE_BYTES, false) != 0)
        return fail("pte-write", -1);
    serial = mmio[TU_REG_VM_INVALIDATE / sizeof(u32)];
    mmio[TU_REG_VM_RANGE_START_VA / sizeof(u32)] = (u32)va;
    mmio[TU_REG_VM_RANGE_PAGES / sizeof(u32)] = 1U;
    mmio_mb();
    mmio[TU_REG_VM_INVALIDATE / sizeof(u32)] =
        TU_VM_INVALIDATE_RANGE;
    mmio_mb();
    mmio[TU_REG_VM_CONTROL / sizeof(u32)] = TU_VM_CONTROL_ENABLE;
    mmio_mb();
    if (mmio[TU_REG_VM_INVALIDATE / sizeof(u32)] != serial + 1U ||
        mmio[TU_REG_VM_CONTROL / sizeof(u32)] != TU_VM_CONTROL_ENABLE)
        return fail("pte-invalidate", -1);
    return 0;
}

static int progress_until(TuU26Fixture *fixture, int expected)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U35_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(&fixture->owner, fixture->stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", -1);
    }
    return status == expected ? 0 : fail("stream-result", status);
}

static int rejected(TuU26Fixture *fixture, TuTask *caller,
                    TuCopyD2DAsync *copy, int expected)
{
    TuContext *context = NULL;
    TuStreamPrefix before = {0}, after = {0};
    volatile u32 *mmio = (volatile u32 *)tu_devices[0].bar[0].addr;
    u32 tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    u64 old_tail, new_tail;
    int status;

    if (tu_context_acquire(&fixture->owner, fixture->context,
                            &context) != TU_UAPI_OK ||
        tu_stream_prefix_capture(&fixture->owner, fixture->stream,
                                  context, &before) != TU_UAPI_OK)
        return fail("reject-before", -1);
    old_tail = before.tail;
    tu_stream_prefix_put(&before);
    tu_context_put(context);
    status = tu_stream_copy_d2d_async(caller, copy);
    context = NULL;
    if (tu_context_acquire(&fixture->owner, fixture->context,
                            &context) != TU_UAPI_OK ||
        tu_stream_prefix_capture(&fixture->owner, fixture->stream,
                                  context, &after) != TU_UAPI_OK)
        return fail("reject-after", -1);
    new_tail = after.tail;
    tu_stream_prefix_put(&after);
    tu_context_put(context);
    if (status != expected || old_tail != new_tail ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("reject-state", status);
    return 0;
}

static int negatives(TuU26Fixture *fixture)
{
    TuCopyD2DAsync copy = request(fixture);
    u64 foreign_context = 0, foreign_stream = 0;
    u64 peer_context = 0, peer_bo = 0, peer_va = 0;
    int status;

    copy.flags = 1U;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID))
        return -1;
    copy = request(fixture);
    copy.reserved = 1U;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID))
        return -1;
    copy = request(fixture);
    copy.bytes = 0;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID))
        return -1;
    copy = request(fixture);
    copy.src_va = ~0ULL - 3ULL;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID))
        return -1;
    copy = request(fixture);
    copy.src_va = 0x1000ULL;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID))
        return -1;
    copy = request(fixture);
    copy.src_va = 0x30000ULL;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID))
        return -1;
    copy = request(fixture);
    copy.src_va = U35_SOURCE_VA + U35_SPAN - 4ULL;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID))
        return -1;
    copy = request(fixture);
    copy.dst_va = U35_SOURCE_VA + 8ULL;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID))
        return -1;
    copy = request(fixture);
    copy.dst_va = copy.src_va + 1ULL;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID))
        return -1;
    copy = request(fixture);
    copy.stream = 0;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_STALE))
        return -1;
    status = tu_context_create(&fixture->foreign, 0U,
                                &foreign_context);
    if (status != TU_UAPI_OK ||
        tu_stream_create(&fixture->foreign, foreign_context,
                          &foreign_stream) != TU_UAPI_OK)
        return fail("foreign-create", status);
    copy = request(fixture);
    copy.context = foreign_context;
    copy.stream = foreign_stream;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_STALE))
        return -1;
    copy = request(fixture);
    if (rejected(fixture, &fixture->foreign, &copy, TU_UAPI_STALE) ||
        tu_stream_destroy(&fixture->foreign, foreign_stream) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->foreign,
                            foreign_context) != TU_UAPI_OK)
        return fail("foreign-release", -1);
    if (tu_context_create(&fixture->owner, 0U,
                           &peer_context) != TU_UAPI_OK ||
        tu_bo_create(&fixture->owner, peer_context,
                      U35_PAGE, &peer_bo) != TU_UAPI_OK ||
        tu_gpuva_reserve(&fixture->owner, peer_context,
                          0x100000ULL, U35_PAGE,
                          &peer_va) != TU_UAPI_OK ||
        peer_va != 0x100000ULL ||
        tu_gpu_vm_map(&fixture->owner, peer_context,
                       peer_va, peer_bo, 0, U35_PAGE,
                       TU_VM_ACCESS_R) != TU_UAPI_OK)
        return fail("peer-context-map", -1);
    copy = request(fixture);
    copy.src_va = peer_va;
    copy.bytes = 128U;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID) ||
        tu_gpu_vm_unmap(&fixture->owner, peer_context,
                         peer_va, U35_PAGE) != TU_UAPI_OK ||
        tu_gpuva_release(&fixture->owner, peer_context,
                          peer_va, U35_PAGE) != TU_UAPI_OK ||
        tu_bo_destroy(&fixture->owner, peer_context,
                       peer_bo) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->owner,
                            peer_context) != TU_UAPI_OK)
        return fail("peer-context-only", -1);
    return 0;
}

static int cleanup(TuU26Fixture *fixture)
{
    if (fixture->stream &&
        tu_stream_destroy(&fixture->owner,
                           fixture->stream) != TU_UAPI_OK)
        return fail("stream-destroy", -1);
    if (fixture->other_context &&
        (tu_gpu_vm_unmap(&fixture->owner, fixture->other_context,
                          fixture->other_va, U35_PAGE) != TU_UAPI_OK ||
         tu_gpuva_release(&fixture->owner, fixture->other_context,
                           fixture->other_va, U35_PAGE) != TU_UAPI_OK ||
         tu_bo_destroy(&fixture->owner, fixture->other_context,
                        fixture->other_bo) != TU_UAPI_OK ||
         tu_context_destroy(&fixture->owner,
                             fixture->other_context) != TU_UAPI_OK))
        return fail("other-cleanup", -1);
    if (unmap_bo(fixture, U35_TARGET_VA, U35_SPAN) ||
        unmap_bo(fixture, U35_SOURCE_VA, U35_SPAN) ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo[1]) != TU_UAPI_OK ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo[0]) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("cleanup", -1);
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    tu_task_release(&fixture->foreign);
    return 0;
}

static int setup_other(TuU26Fixture *fixture)
{
    if (tu_context_create(&fixture->owner, 0U,
                           &fixture->other_context) != TU_UAPI_OK ||
        tu_bo_create(&fixture->owner, fixture->other_context,
                      U35_PAGE, &fixture->other_bo) != TU_UAPI_OK ||
        tu_gpuva_reserve(&fixture->owner, fixture->other_context,
                          0x100000ULL, U35_PAGE,
                          &fixture->other_va) != TU_UAPI_OK ||
        fixture->other_va != 0x100000ULL ||
        tu_gpu_vm_map(&fixture->owner, fixture->other_context,
                       fixture->other_va, fixture->other_bo, 0,
                       U35_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W) !=
            TU_UAPI_OK)
        return fail("other-setup", -1);
    return 0;
}

static int same_bo_and_alias(TuU26Fixture *fixture)
{
    TuCopyD2DAsync copy = request(fixture);

    if (map_bo(fixture, 0U, U35_ALIAS_VA, U35_PAGE,
                U35_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W) ||
        map_bo(fixture, 0U, U35_OVERLAP_VA, 0,
                U35_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W))
        return -1;
    copy.src_va = U35_SOURCE_VA + 16ULL;
    copy.dst_va = U35_OVERLAP_VA + 16ULL;
    copy.bytes = 4096ULL;
    if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_INVALID))
        return -1;
    copy.dst_va = U35_ALIAS_VA + 32ULL;
    if (tu_stream_copy_d2d_async(&fixture->owner, &copy) != TU_UAPI_OK ||
        tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                         U35_ALIAS_VA, U35_PAGE) != TU_UAPI_BUSY ||
        progress_until(fixture, TU_UAPI_OK))
        return fail("same-bo-submit", -1);
    for (u32 page = 0; page < 32U; ++page) {
        u8 *bytes = fixture->bounce.cpu_addr;

        if (transfer(&fixture->owner, fixture->context,
                     fixture->bo[0], (u64)page * 4096U,
                     &fixture->bounce, true))
            return -1;
        for (u32 i = 0; i < 4096U; ++i) {
            u32 position = page * 4096U + i;
            u32 source = position >= U35_PAGE + 32ULL &&
                position < U35_PAGE + 32ULL + 4096ULL ?
                position - (u32)U35_PAGE - 32U + 16U : position;

            if (bytes[i] != pattern(0U, source))
                return fail("same-bo-byte", (int)position);
        }
    }
    if (unmap_bo(fixture, U35_OVERLAP_VA, U35_PAGE) ||
        unmap_bo(fixture, U35_ALIAS_VA, U35_PAGE))
        return -1;
    return 0;
}

static int private_role_negatives(TuU26Fixture *fixture)
{
    static const u32 roles[2] = {
        TU_BO_ROLE_MODULE_CODE, TU_BO_ROLE_MODULE_PARAMS,
    };

    for (u32 index = 0; index < 2U; ++index) {
        u64 bo = 0, va = 0;
        TuCopyD2DAsync copy = request(fixture);

        if (tu_bo_module_create(&fixture->owner, fixture->context,
                                 U35_PAGE, &bo) != TU_UAPI_OK ||
            tu_gpuva_reserve(&fixture->owner, fixture->context,
                              0xe0000ULL, U35_PAGE,
                              &va) != TU_UAPI_OK ||
            va != 0xe0000ULL ||
            tu_gpu_vm_map(&fixture->owner, fixture->context,
                           va, bo, 0, U35_PAGE,
                           TU_VM_ACCESS_R | TU_VM_ACCESS_W) != TU_UAPI_OK ||
            tu_bo_module_mark(&fixture->owner, fixture->context,
                               bo, roles[index]) != TU_UAPI_OK)
            return fail("private-setup", (int)index);
        copy.src_va = va;
        copy.bytes = 128U;
        if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_BUSY))
            return -1;
        copy = request(fixture);
        copy.dst_va = va;
        copy.bytes = 128U;
        if (rejected(fixture, &fixture->owner, &copy, TU_UAPI_BUSY) ||
            tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                             va, U35_PAGE) != TU_UAPI_OK ||
            tu_gpuva_release(&fixture->owner, fixture->context,
                              va, U35_PAGE) != TU_UAPI_OK ||
            tu_bo_module_destroy(&fixture->owner, fixture->context,
                                   bo, roles[index]) != TU_UAPI_OK)
            return fail("private-reject", (int)index);
    }
    return 0;
}

static int capacity_case(TuU26Fixture *fixture)
{
    u64 streams[5] = {fixture->stream, 0, 0, 0, 0};
    TuContext *context = NULL;
    TuStreamPrefix before = {0}, after = {0};
    volatile u32 *mmio = (volatile u32 *)tu_devices[0].bar[0].addr;
    u32 tail;
    u64 accepted;

    for (u32 i = 1U; i < 5U; ++i)
        if (tu_stream_create(&fixture->owner, fixture->context,
                              &streams[i]) != TU_UAPI_OK)
            return fail("capacity-stream", (int)i);
    for (u32 i = 0; i < 4U; ++i)
        for (u32 j = 0; j < 4U; ++j) {
            TuCopyD2DAsync copy = request(fixture);

            copy.stream = streams[i];
            if (tu_stream_copy_d2d_async(&fixture->owner,
                                          &copy) != TU_UAPI_OK)
                return fail("capacity-fill", (int)(i * 4U + j));
        }
    if (tu_context_acquire(&fixture->owner, fixture->context,
                            &context) != TU_UAPI_OK ||
        tu_stream_prefix_capture(&fixture->owner, streams[4],
                                  context, &before) != TU_UAPI_OK)
        return fail("capacity-prefix", -1);
    accepted = before.tail;
    tu_stream_prefix_put(&before);
    tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    {
        TuCopyD2DAsync copy = request(fixture);

        copy.stream = streams[4];
        if (tu_stream_copy_d2d_async(&fixture->owner,
                                      &copy) != TU_UAPI_NO_MEMORY)
            return fail("capacity-nomem", -1);
    }
    if (tu_stream_prefix_capture(&fixture->owner, streams[4],
                                  context, &after) != TU_UAPI_OK)
        return fail("capacity-after", -1);
    if (accepted != after.tail ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail)
        return fail("capacity-state", -1);
    tu_stream_prefix_put(&after);
    tu_context_put(context);
    for (u32 i = 0; i < 4U; ++i)
        if (tu_stream_cancel_queued(&fixture->owner,
                                     streams[i]) != TU_UAPI_OK ||
            tu_stream_query(&fixture->owner,
                             streams[i]) != TU_UAPI_CANCELLED)
            return fail("capacity-cancel", (int)i);
    if (check_bo(fixture, 0U, false) || check_bo(fixture, 1U, false))
        return -1;
    for (u32 i = 0; i < 5U; ++i)
        if (tu_stream_destroy(&fixture->owner,
                               streams[i]) != TU_UAPI_OK)
            return fail("capacity-destroy", (int)i);
    if (tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->stream) != TU_UAPI_OK)
        return fail("capacity-reuse", -1);
    return 0;
}

static int normal_case(TuU26Fixture *fixture)
{
    TuCopyD2DAsync copy;
    volatile u32 *mmio = (volatile u32 *)tu_devices[0].bar[0].addr;
    TuVmBindOp protect = {0};
    u32 tail;
    int status;

    if (setup(fixture, 0x2600U) || negatives(fixture) ||
        private_role_negatives(fixture) || capacity_case(fixture))
        return -1;
    copy = request(fixture);
    *((TuCopyD2DAsync *)fixture->request_page) = copy;
    tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_uapi_dispatch(&fixture->owner,
                               TU_UAPI_COPY_D2D_ASYNC,
                               U35_REQUEST_VA, sizeof(copy));
    if (status != TU_UAPI_OK ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
        tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                         U35_SOURCE_VA, U35_SPAN) != TU_UAPI_BUSY ||
        tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                         U35_TARGET_VA, U35_SPAN) != TU_UAPI_BUSY ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo[0]) != TU_UAPI_BUSY ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo[1]) != TU_UAPI_BUSY)
        return fail("queued-holds", status);
    protect.operation = TU_VM_BIND_PROTECT;
    protect.address = U35_SOURCE_VA;
    protect.bytes = U35_SPAN;
    protect.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    if (tu_gpu_vm_bind(&fixture->owner, fixture->context,
                        &protect, 1U) != TU_UAPI_BUSY ||
        tu_stream_cancel_queued(&fixture->owner,
                                 fixture->stream) != TU_UAPI_OK ||
        rejected(fixture, &fixture->owner, &copy, TU_UAPI_BUSY) ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
        tu_stream_query(&fixture->owner,
                         fixture->stream) != TU_UAPI_CANCELLED ||
        check_bo(fixture, 0U, false) || check_bo(fixture, 1U, false) ||
        tu_stream_destroy(&fixture->owner,
                           fixture->stream) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->stream) != TU_UAPI_OK)
        return fail("queued-cancel", -1);
    copy = request(fixture);
    if (tu_stream_copy_d2d_async(&fixture->owner, &copy) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK ||
        !tu_bo_device_ring(0U)->active_d2d_seq ||
        tu_stream_cancel_queued(&fixture->owner,
                                 fixture->stream) != TU_UAPI_OK ||
        tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                         U35_SOURCE_VA, U35_SPAN) != TU_UAPI_BUSY ||
        tu_bo_destroy(&fixture->owner, fixture->context,
                       fixture->bo[1]) != TU_UAPI_BUSY ||
        progress_until(fixture, TU_UAPI_OK) ||
        check_bo(fixture, 0U, false) || check_bo(fixture, 1U, true) ||
        tu_stream_destroy(&fixture->owner,
                           fixture->stream) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->stream) != TU_UAPI_OK)
        return fail("started-cancel", -1);
    copy = request(fixture);
    if (tu_stream_copy_d2d_async(&fixture->owner, &copy) != TU_UAPI_OK ||
        progress_until(fixture, TU_UAPI_OK) ||
        check_bo(fixture, 0U, false) || check_bo(fixture, 1U, true))
        return fail("normal-copy", -1);
    if (same_bo_and_alias(fixture))
        return -1;
    if (cleanup(fixture))
        return -1;
    return 0;
}

static int check_fault_bytes(TuU26Fixture *fixture, bool partial)
{
    volatile u8 *vram =
        (volatile u8 *)tu_devices[0].bar[2].addr + fixture->target_offset;

    for (u32 byte = 0; byte < U35_SPAN; ++byte) {
        u8 expected = partial &&
            byte >= U35_PAGE - 1024ULL && byte < U35_PAGE ?
            pattern(0U, byte) : 0x6dU;

        if (vram[byte] != expected)
            return fail("fault-bar2-byte", (int)byte);
    }
    return 0;
}

static int fault_round(TuU26Fixture *fixture, u32 kind)
{
    volatile u32 *mmio = (volatile u32 *)tu_devices[0].bar[0].addr;
    TuRing *ring = tu_bo_device_ring(0U);
    TuContext *context = NULL;
    TuCopyD2DAsync copy;
    u32 vm_slot, access, reason, generation, old_tail;
    u64 fault_va, completed_before, fault_seq;
    u64 ring_offset;
    u32 ring_entries;
    int status;

    if (!ring || setup(fixture, 0x2680U + kind * 4U) ||
        setup_other(fixture))
        return -1;
    if (kind == 0U && setup_peers(fixture))
        return -1;
    if (tu_context_resolve(&fixture->owner, fixture->context,
                            &context) != TU_UAPI_OK)
        return fail("fault-context", -1);
    vm_slot = tu_context_slot(context);
    copy = request(fixture);
    if (kind == 0U) {
        if (clear_pte(fixture, U35_SOURCE_VA, TU_VM_PTE_R))
            return -1;
        fault_va = copy.src_va;
        access = TU_VM_ACCESS_R;
        reason = TU_VM_REASON_PERMISSION;
    } else if (kind == 1U) {
        if (clear_pte(fixture, U35_TARGET_VA, TU_VM_PTE_W))
            return -1;
        fault_va = copy.dst_va;
        access = TU_VM_ACCESS_W;
        reason = TU_VM_REASON_PERMISSION;
    } else if (kind == 2U) {
        if (clear_pte(fixture, U35_SOURCE_VA, TU_VM_PTE_VALID))
            return -1;
        fault_va = copy.src_va;
        access = TU_VM_ACCESS_R;
        reason = TU_VM_REASON_MISSING;
    } else {
        copy.src_va = U35_SOURCE_VA + U35_PAGE - 1024ULL;
        copy.dst_va = U35_TARGET_VA + U35_PAGE - 1024ULL;
        copy.bytes = 8192ULL;
        if (clear_pte(fixture, U35_TARGET_VA + U35_PAGE,
                       TU_VM_PTE_W))
            return -1;
        fault_va = U35_TARGET_VA + U35_PAGE;
        access = TU_VM_ACCESS_W;
        reason = TU_VM_REASON_PERMISSION;
    }
    generation = mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    completed_before = read64(mmio, GPGPU_REG_COMPLETED_SEQ_LO,
                               GPGPU_REG_COMPLETED_SEQ_HI);
    old_tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    status = tu_stream_copy_d2d_async(&fixture->owner, &copy);
    if (status != TU_UAPI_OK ||
        tu_gpu_vm_unmap(&fixture->owner, fixture->other_context,
                         fixture->other_va, U35_PAGE) != TU_UAPI_BUSY ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != old_tail)
        return fail("fault-accepted", status);
    if (progress_until(fixture, TU_UAPI_EXECUTION))
        return -1;
    fault_seq = read64(mmio, GPGPU_REG_FAULT_SEQ_LO,
                       GPGPU_REG_FAULT_SEQ_HI);
    if (mmio[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
            (GPGPU_ERR_DMA_FAULT | GPGPU_ERR_PAGE_FAULT) ||
        !fault_seq || fault_seq <= completed_before ||
        read64(mmio, GPGPU_REG_COMPLETED_SEQ_LO,
               GPGPU_REG_COMPLETED_SEQ_HI) >= fault_seq ||
        mmio[TU_REG_VM_FAULT_VA / sizeof(u32)] != fault_va ||
        mmio[TU_REG_VM_FAULT_CONTEXT / sizeof(u32)] != vm_slot ||
        mmio[TU_REG_VM_FAULT_ACCESS / sizeof(u32)] != access ||
        mmio[TU_REG_VM_FAULT_REASON / sizeof(u32)] != reason ||
        (mmio[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
         GPGPU_STATUS_BUSY) ||
        !ring->sticky_d2d_fault ||
        tu_ring_recover(ring) != -1 ||
        mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation ||
        tu_gpu_vm_unmap(&fixture->owner, fixture->other_context,
                         fixture->other_va, U35_PAGE) != TU_UAPI_EXECUTION ||
        mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation ||
        check_fault_bytes(fixture, kind == 3U) ||
        check_peers(fixture))
        return fail("fault-evidence", (int)kind);
    ring_offset = ring->offset;
    ring_entries = ring->entries;
    if (tu_ring_init(ring, ring->card, ring_offset,
                      ring_entries) != 0 ||
        mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] == generation ||
        ring->sticky_d2d_fault ||
        cleanup(fixture))
        return fail("explicit-reset", (int)kind);
    return 0;
}

int tu_test_unit35(void)
{
    if (tu_run_user_unit(35U) != 0)
        return fail("user", -1);
    if (normal_case(&tu_u26_fixture))
        return -1;
    for (u32 kind = 0; kind < 4U; ++kind)
        if (fault_round(&tu_u26_fault, kind))
            return -1;
    if (release_peers())
        return -1;
    tu_puts("TU U35 CHECK two Tasks, D2D spans/guards, FIFO, holds, "
            "walker fault, peer data and explicit reset\n");
    return 0;
}
