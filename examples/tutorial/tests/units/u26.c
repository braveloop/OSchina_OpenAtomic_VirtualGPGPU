#include "gpu_vm.h"
#include "managed.h"
#include "fence.h"
#include "uapi.h"
#include "tu_contract.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_bind_dependency_start[];
extern const u8 tu_gpu_bind_dependency_end[];
extern const u8 tu_gpu_managed_ownership_start[];
extern const u8 tu_gpu_managed_ownership_end[];

#define U26_WORDS 512U
#define U26_PAGE64K 65536ULL

typedef struct TuU17Fixture {
    TuTask owner;
    DmaBuffer bounce;
    u64 context;
    u64 bo[5];
    u64 va[4];
    u32 card;
} TuU17Fixture;

/* One hart runs fixed units serially; keep the 2 KiB DMA image off its stack. */
static u32 tu_u17_words[U26_WORDS];

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U26 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int copy(TuU17Fixture *fixture, u32 object, void *buffer,
                u32 bytes, bool from_vram)
{
    TuBoTransfer transfer = {0};
    u8 *page = fixture->bounce.cpu_addr;
    u8 *data = buffer;
    int status;

    if (object >= 5U || !page || !buffer || !bytes ||
        bytes > TU_DMA_PAGE_BYTES)
        return fail("copy-args", fixture->card, -1);
    if (!from_vram)
        for (u32 i = 0; i < bytes; ++i)
            page[i] = data[i];
    status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                                  fixture->bo[object], 0U,
                                  fixture->bounce.phys_addr, bytes,
                                  from_vram, &transfer);
    if (status != TU_UAPI_OK)
        return fail("copy-begin", fixture->card, status);
    status = tu_bo_transfer_wait(&transfer);
    if (!transfer.quiet)
        panic("tutorial U26 DMA page not quiet");
    tu_bo_transfer_end(&transfer);
    if (status != TU_UAPI_OK)
        return fail("copy-wait", fixture->card, status);
    if (from_vram)
        for (u32 i = 0; i < bytes; ++i)
            data[i] = page[i];
    return 0;
}

static int setup(TuU17Fixture *fixture, u32 card)
{
    static const u32 permissions[4] = {
        TU_VM_ACCESS_X, TU_VM_ACCESS_R, TU_VM_ACCESS_W,
        TU_VM_ACCESS_R,
    };
    u32 code_bytes = (u32)(tu_gpu_bind_dependency_end -
                            tu_gpu_bind_dependency_start);
    int status;

    fixture->card = card;
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x1700U + card;
    status = tu_context_create(&fixture->owner, card,
                                &fixture->context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    if (dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("bounce", card, -1);
    for (u32 i = 0; i < 5U; ++i) {
        status = tu_bo_create(&fixture->owner, fixture->context,
                              U26_PAGE64K, &fixture->bo[i]);
        if (status != TU_UAPI_OK)
            return fail("bo", card, status);
        if (i == 4U)
            continue; /* Unmapped BO proves execution hold blocks BO DMA. */
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  (u64)(i + 1U) << 16, U26_PAGE64K,
                                  &fixture->va[i]);
        if (status != TU_UAPI_OK ||
            fixture->va[i] != ((u64)(i + 1U) << 16))
            return fail("va", card, status);
        if (i == 3U)
            continue; /* The asynchronous batch will install this mapping. */
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[i], fixture->bo[i], 0,
                               U26_PAGE64K, permissions[i]);
        if (status != TU_UAPI_OK)
            return fail("map", card, status);
    }
    if (!code_bytes || code_bytes > TU_DMA_PAGE_BYTES ||
        (code_bytes & 3U) ||
        copy(fixture, 0U, (void *)tu_gpu_bind_dependency_start,
              code_bytes, false) != 0)
        return fail("blob", card, -1);
    return 0;
}

static int cleanup(TuU17Fixture *fixture)
{
    if (tu_gpu_vm_async_cancel_owner(&fixture->owner) != TU_UAPI_OK ||
        tu_fence_drop_owner(&fixture->owner) != TU_UAPI_OK ||
        tu_gpu_vm_drop_owner(&fixture->owner) != TU_UAPI_OK ||
        tu_gpuva_drop_owner(&fixture->owner) != TU_UAPI_OK ||
        tu_bo_drop_owner(&fixture->owner) != TU_UAPI_OK)
        return fail("cleanup-objects", fixture->card, -1);
    if (fixture->context &&
        tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("cleanup-context", fixture->card, -1);
    if (fixture->bounce.cpu_addr)
        dma_free_pages(&fixture->bounce);
    return 0;
}

static u32 data_value(u32 card, u32 index)
{
    return card * 10000U + index * 7U + 31U;
}

static int upload(TuU17Fixture *fixture, u32 round, u32 mode)
{
    u32 args[4] = {(u32)fixture->va[2], (u32)fixture->va[3],
                   round, mode};

    for (u32 i = 0; i < U26_WORDS; ++i)
        tu_u17_words[i] = data_value(fixture->card, i);
    if (copy(fixture, 1U, args, sizeof(args), false) != 0 ||
        copy(fixture, 3U, tu_u17_words, sizeof(tu_u17_words), false) != 0)
        return fail("upload", fixture->card, -1);
    for (u32 i = 0; i < U26_WORDS; ++i)
        tu_u17_words[i] = 0xdeadbeefU;
    if (copy(fixture, 2U, tu_u17_words,
              sizeof(tu_u17_words), false) != 0)
        return fail("upload-sentinel", fixture->card, -1);
    return 0;
}

static int values(TuU17Fixture *fixture, u32 round, u32 mode)
{
    if (copy(fixture, 2U, tu_u17_words,
              sizeof(tu_u17_words), true) != 0)
        return fail("readback", fixture->card, -1);
    for (u32 i = 0; i < U26_WORDS; ++i) {
        u32 cta = i >> 5;
        u32 lane = i & 31U;
        u32 expected = mode == 0U ?
            512U * (lane + cta + round + 1U) + i :
            data_value(fixture->card, i) + i + round;

        if (tu_u17_words[i] == expected)
            continue;
        tu_puts("TU U26 VALUE index/actual/expected=");
        tu_print_dec(i);
        tu_puts("/");
        tu_print_hex(tu_u17_words[i]);
        tu_puts("/");
        tu_print_hex(expected);
        tu_puts("\n");
        return fail("value", fixture->card, -1);
    }
    return 0;
}

typedef struct TuU17Peer {
    TuTask owner;
    u64 context;
    u64 bo;
    u64 va;
    u32 slot;
    bool live;
} TuU17Peer;

static int peer_setup(TuU17Peer *peer, u32 card)
{
    TuContext *context;
    int status;

    peer->owner.slot = 1U;
    peer->owner.generation = 0x1780U + card;
    status = tu_context_create(&peer->owner, card, &peer->context);
    if (status != TU_UAPI_OK)
        return fail("peer-context", card, status);
    peer->live = true;
    status = tu_context_resolve(&peer->owner, peer->context, &context);
    if (status != TU_UAPI_OK)
        return fail("peer-resolve", card, status);
    peer->slot = tu_context_slot(context);
    status = tu_bo_create(&peer->owner, peer->context,
                          U26_PAGE64K, &peer->bo);
    if (status != TU_UAPI_OK)
        return fail("peer-bo", card, status);
    status = tu_gpuva_reserve(&peer->owner, peer->context,
                              0x80000ULL, U26_PAGE64K, &peer->va);
    if (status != TU_UAPI_OK)
        return fail("peer-va", card, status);
    status = tu_gpu_vm_map(&peer->owner, peer->context,
                           peer->va, peer->bo, 0, U26_PAGE64K,
                           TU_VM_ACCESS_R);
    return status == TU_UAPI_OK ? 0 : fail("peer-map", card, status);
}

static int peer_drop(TuU17Peer *peer, u32 card)
{
    if (!peer->live)
        return 0;
    if (tu_gpu_vm_drop_owner(&peer->owner) != TU_UAPI_OK ||
        tu_gpuva_drop_owner(&peer->owner) != TU_UAPI_OK ||
        tu_bo_drop_owner(&peer->owner) != TU_UAPI_OK ||
        tu_context_destroy(&peer->owner,
                            peer->context) != TU_UAPI_OK)
        return fail("peer-drop", card, -1);
    peer->live = false;
    return 0;
}

static u64 read_seq(volatile u32 *regs, u32 low, u32 high)
{
    u32 first, lo, last;

    do {
        first = regs[high / sizeof(u32)];
        lo = regs[low / sizeof(u32)];
        last = regs[high / sizeof(u32)];
    } while (first != last);
    return ((u64)last << 32) | lo;
}

/* Trusted primitive witness, not a fabricated U-mode copyout failure. */
static int rollback_before_arm(TuU17Fixture *fixture,
                               const TuVmBindOp *operation)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card].bar[0].addr;
    TuFence *ticket = NULL;
    TuRing *ring = tu_bo_device_ring(fixture->card);
    u64 handle = 0;
    u64 free_before = tu_bo_free_bytes(fixture->card);
    u32 tail_before = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    u32 root_before = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    u32 generation_before = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    u32 control_before = regs[TU_REG_VM_CONTROL / sizeof(u32)];
    u32 state;
    int result;

    if (!ring || tu_gpu_vm_async_prepare(&fixture->owner,
                                          fixture->context, operation, 1U,
                                          0, &ticket, &handle) !=
                     TU_UAPI_OK || !ticket || !handle)
        return fail("rollback-prepare", fixture->card, -1);
    if (tu_bo_free_bytes(fixture->card) >= free_before ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        ring->tail != tail_before ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation_before ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != control_before) {
        tu_gpu_vm_async_rollback(ticket);
        return fail("rollback-no-dma", fixture->card, -1);
    }
    tu_gpu_vm_async_rollback(ticket);
    if (tu_bo_free_bytes(fixture->card) != free_before ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        ring->tail != tail_before ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation_before ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != control_before ||
        tu_fence_query(&fixture->owner, handle, &state, &result) !=
            TU_UAPI_STALE)
        return fail("rollback-resources", fixture->card, -1);
    return 0;
}

/* Real RO PTE and live owner objects, exercised through the UAPI dispatcher. */
static int readonly_outer_request(u32 card)
{
    static TuTask owner;
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    TuVmBindAsync *request;
    TuVmBindOp *operation;
    u8 before[sizeof(TuVmBindAsync)];
    u64 root = 0, readonly = 0, context = 0, bo = 0, va = 0;
    u64 free_before;
    u32 tail_before, root_before, gen_before, control_before;
    int result = -1;

    memset(&owner, 0, sizeof(owner));
    owner.slot = 1U;
    owner.generation = 0x17c0U + card;
    if (tu_context_create(&owner, card, &context) != TU_UAPI_OK ||
        tu_bo_create(&owner, context, U26_PAGE64K, &bo) != TU_UAPI_OK ||
        tu_gpuva_reserve(&owner, context, 0x90000ULL,
                          U26_PAGE64K, &va) != TU_UAPI_OK ||
        tu_task_allocate_page(&owner, TU_PAGE_TABLE, &root) != 0)
        goto done;
    owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&owner, TU_PAGE_USER, &readonly) != 0 ||
        tu_task_map_page(&owner, 0x500000ULL, readonly,
                         PTE_U | PTE_R) != 0)
        goto done;
    memset((void *)readonly, 0, PAGE_SIZE);
    request = (TuVmBindAsync *)readonly;
    operation = (TuVmBindOp *)(readonly + 0x100U);
    request->header.version = TU_UAPI_VERSION;
    request->header.size = sizeof(*request);
    request->context = context;
    request->operations = 0x500100ULL;
    request->count = 1U;
    operation->operation = TU_VM_BIND_MAP;
    operation->permissions = TU_VM_ACCESS_R;
    operation->address = va;
    operation->bytes = U26_PAGE64K;
    operation->bo_handle = bo;
    for (u32 i = 0; i < sizeof(before); ++i)
        before[i] = ((u8 *)request)[i];
    free_before = tu_bo_free_bytes(card);
    tail_before = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    root_before = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    gen_before = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    control_before = regs[TU_REG_VM_CONTROL / sizeof(u32)];
    if (tu_uapi_dispatch(&owner, TU_UAPI_ASYNC_VM_BIND,
                          0x500000ULL, sizeof(*request)) !=
            TU_UAPI_FAULT ||
        tu_bo_free_bytes(card) != free_before ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != gen_before ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != control_before)
        goto done;
    for (u32 i = 0; i < sizeof(before); ++i)
        if (((u8 *)request)[i] != before[i])
            goto done;
    result = 0;
done:
    tu_task_release(&owner);
    return result == 0 ? 0 : fail("readonly-outer", card, -1);
}

static int run_card(u32 card)
{
    static TuU17Fixture fixture;
    static TuU17Peer peer;
    TuVmBindOp op = {0};
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    TuRing *ring = tu_bo_device_ring(card);
    TuContext *context;
    TuFence *output = NULL;
    u64 input_handle = 0, output_handle = 0, seqno = 0;
    u64 old_completed;
    u32 old_root = 0, old_gen = 0, old_control = 0;
    u32 accepted_round = 0;
    u32 state;
    int fence_result, status = -1, result = -1;
    bool observed = false;

    memset(&fixture, 0, sizeof(fixture));
    memset(&peer, 0, sizeof(peer));
    if (!ring || readonly_outer_request(card) != 0 ||
        setup(&fixture, card) != 0 ||
        peer_setup(&peer, card) != 0)
        goto done;
    status = tu_context_resolve(&fixture.owner, fixture.context,
                                &context);
    if (status != TU_UAPI_OK)
        goto done;
    regs[TU_REG_VM_SELECT / sizeof(u32)] = tu_context_slot(context);
    mmio_mb();
    if (regs[TU_REG_VM_SELECT / sizeof(u32)] != tu_context_slot(context))
        goto done;
    op.operation = TU_VM_BIND_MAP;
    op.permissions = TU_VM_ACCESS_R;
    op.address = fixture.va[3];
    op.bytes = U26_PAGE64K;
    op.bo_handle = fixture.bo[3];
    if (rollback_before_arm(&fixture, &op) != 0)
        goto done;
    for (u32 round = 0; round < 16U; ++round) {
        if (upload(&fixture, round, 0U) != 0)
            goto done;
        old_root = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
        old_gen = regs[TU_REG_VM_GENERATION / sizeof(u32)];
        old_control = regs[TU_REG_VM_CONTROL / sizeof(u32)];
        status = tu_gpu_vm_submit_fenced(&fixture.owner,
                                         fixture.context,
                                         fixture.va[0], fixture.va[1],
                                         16U, 32U, 0U,
                                         &input_handle);
        if (status != TU_UAPI_OK)
            goto done;
        status = tu_fence_observe_ring(&fixture.owner, input_handle);
        if (status == TU_UAPI_OK) {
            if (values(&fixture, round, 0U) != 0 ||
                tu_fence_destroy(&fixture.owner,
                                  input_handle) != TU_UAPI_OK)
                goto done;
            input_handle = 0;
            continue; /* A real job completed before this attempt's accept. */
        }
        if (status != TU_UAPI_NOT_READY)
            goto done;
        status = tu_gpu_vm_async_prepare(&fixture.owner,
                                         fixture.context, &op, 1U,
                                         input_handle, &output,
                                         &output_handle);
        if (status != TU_UAPI_OK)
            goto done;
        tu_gpu_vm_async_arm(output);
        if (tu_fence_query(&fixture.owner, output_handle, &state,
                            &fence_result) != TU_UAPI_OK ||
            state != TU_FENCE_PENDING ||
            fence_result != TU_UAPI_NOT_READY ||
            regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != old_root ||
            regs[TU_REG_VM_GENERATION / sizeof(u32)] != old_gen ||
            regs[TU_REG_VM_CONTROL / sizeof(u32)] != old_control ||
            tu_context_destroy(&fixture.owner,
                                fixture.context) != TU_UAPI_BUSY)
            goto done;
        {
            TuBoTransfer rejected = {0};

            status = tu_bo_transfer_begin(&fixture.owner, fixture.context,
                                           fixture.bo[4], 0,
                                           fixture.bounce.phys_addr, 4U,
                                           false, &rejected);
            if (status != TU_UAPI_BUSY) {
                if (rejected.submitted) {
                    if (tu_bo_transfer_wait(&rejected) != TU_UAPI_OK ||
                        !rejected.quiet)
                        panic("tutorial unexpected BO transfer not quiet");
                    tu_bo_transfer_end(&rejected);
                }
                goto done;
            }
        }
        status = tu_fence_observe_ring(&fixture.owner, input_handle);
        if (status == TU_UAPI_NOT_READY) {
            observed = true;
            accepted_round = round;
            break; /* Return-before is backed by a real post-accept poll. */
        }
        if (status != TU_UAPI_OK ||
            tu_fence_progress() != TU_UAPI_OK ||
            tu_fence_query(&fixture.owner, output_handle, &state,
                            &fence_result) != TU_UAPI_OK ||
            state != TU_FENCE_SUCCEEDED ||
            values(&fixture, round, 0U) != 0 ||
            tu_fence_destroy(&fixture.owner,
                              output_handle) != TU_UAPI_OK ||
            tu_fence_destroy(&fixture.owner,
                              input_handle) != TU_UAPI_OK ||
            tu_gpu_vm_unmap(&fixture.owner, fixture.context,
                             fixture.va[3], U26_PAGE64K) != TU_UAPI_OK)
            goto done;
        output_handle = input_handle = 0;
    }
    if (!observed) {
        fail("return-before-not-observed", card, -1);
        goto done;
    }
    if (tu_fence_drain_ring(&fixture.owner, input_handle) != TU_UAPI_OK ||
        tu_fence_query(&fixture.owner, output_handle, &state,
                        &fence_result) != TU_UAPI_OK ||
        state != TU_FENCE_PENDING ||
        peer_drop(&peer, card) != 0)
        goto done;
    /* Reuse the retired peer Context slot before A commits its snapshot. */
    status = tu_context_create(&peer.owner, card, &peer.context);
    if (status != TU_UAPI_OK)
        goto done;
    peer.live = true;
    status = tu_context_resolve(&peer.owner, peer.context, &context);
    if (status != TU_UAPI_OK || tu_context_slot(context) != peer.slot)
        goto done;
    if (tu_fence_progress() != TU_UAPI_OK ||
        tu_fence_query(&fixture.owner, output_handle, &state,
                        &fence_result) != TU_UAPI_OK ||
        state != TU_FENCE_SUCCEEDED ||
        fence_result != TU_UAPI_OK ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] == old_root ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] !=
            TU_VM_CONTROL_ENABLE ||
        tu_gpu_vm_unmap(&peer.owner, peer.context,
                         0x80000ULL, U26_PAGE64K) != TU_UAPI_INVALID ||
        tu_gpuva_release(&fixture.owner, fixture.context,
                          fixture.va[3], U26_PAGE64K) != TU_UAPI_BUSY)
        goto done;
    if (values(&fixture, accepted_round, 0U) != 0) {
        goto done;
    }
    if (tu_fence_destroy(&fixture.owner, output_handle) != TU_UAPI_OK ||
        tu_fence_destroy(&fixture.owner, input_handle) != TU_UAPI_OK)
        goto done;
    output_handle = input_handle = 0;
    if (peer_drop(&peer, card) != 0 ||
        upload(&fixture, 71U, 1U) != 0)
        goto done;
    status = tu_gpu_vm_submit(&fixture.owner, fixture.context,
                              fixture.va[0], fixture.va[1],
                              16U, 32U, 0U, &seqno);
    if (status != TU_UAPI_OK || tu_ring_wait(ring, seqno) != 0 ||
        values(&fixture, 71U, 1U) != 0)
        goto done;
    if (upload(&fixture, 72U, 2U) != 0)
        goto done;
    old_completed = read_seq(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                             GPGPU_REG_COMPLETED_SEQ_HI);
    status = tu_gpu_vm_submit(&fixture.owner, fixture.context,
                              fixture.va[0], fixture.va[1],
                              1U, 32U, 0U, &seqno);
    if (status != TU_UAPI_OK || tu_ring_wait(ring, seqno) == 0 ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
            (GPGPU_ERR_KERNEL_FAULT | GPGPU_ERR_PAGE_FAULT) ||
        regs[TU_REG_VM_FAULT_VA / sizeof(u32)] != fixture.va[3] ||
        regs[TU_REG_VM_FAULT_ACCESS / sizeof(u32)] != TU_VM_ACCESS_W ||
        regs[TU_REG_VM_FAULT_REASON / sizeof(u32)] !=
            TU_VM_REASON_PERMISSION ||
        read_seq(regs, GPGPU_REG_FAULT_SEQ_LO,
                  GPGPU_REG_FAULT_SEQ_HI) != seqno ||
        read_seq(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                  GPGPU_REG_COMPLETED_SEQ_HI) != old_completed ||
        tu_ring_init(ring, &tu_devices[card],
                      TU_RING_OFFSET, TU_RING_ENTRIES) != 0)
        goto done;
    result = 0;
done:
    if (cleanup(&fixture) != 0 || peer_drop(&peer, card) != 0)
        result = -1;
    return result == 0 ? 0 : fail("card", card, status);
}

static int error_busy_attempt(u32 card, u32 round, bool *observed)
{
    static TuU17Fixture fixture;
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    TuVmBindOp op = {0};
    TuFence *output = NULL;
    u64 input_handle = 0, output_handle = 0;
    u64 free_before = 0;
    u64 completed_before = 0;
    u32 root_before = 0, gen_before = 0, control_before = 0;
    u32 tail_before = 0, state = 0;
    int fence_result = 0, result = -1, status = -1;
    bool active_fault = false;

    memset(&fixture, 0, sizeof(fixture));
    if (setup(&fixture, card) != 0 || upload(&fixture, round, 0U) != 0)
        goto done;
    op.operation = TU_VM_BIND_MAP;
    op.permissions = TU_VM_ACCESS_R;
    op.address = fixture.va[3];
    op.bytes = U26_PAGE64K;
    op.bo_handle = fixture.bo[3];
    status = tu_gpu_vm_submit_fenced(&fixture.owner, fixture.context,
                                     fixture.va[0], fixture.va[1],
                                     16U, 32U, 0U, &input_handle);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_fence_observe_ring(&fixture.owner, input_handle);
    if (status == TU_UAPI_OK) {
        result = values(&fixture, round, 0U);
        goto done; /* Job was already terminal: not a BUSY witness. */
    }
    if (status != TU_UAPI_NOT_READY)
        goto done;
    root_before = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    gen_before = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    control_before = regs[TU_REG_VM_CONTROL / sizeof(u32)];
    tail_before = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    completed_before = read_seq(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                                GPGPU_REG_COMPLETED_SEQ_HI);
    free_before = tu_bo_free_bytes(card);
    status = tu_gpu_vm_async_prepare(&fixture.owner, fixture.context,
                                     &op, 1U, input_handle,
                                     &output, &output_handle);
    if (status != TU_UAPI_OK)
        goto done;
    tu_gpu_vm_async_arm(output);
    if (regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != gen_before ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != control_before)
        goto done;
    if (!(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
          GPGPU_STATUS_BUSY)) {
        /* No fault injected into an already quiet successful dispatch. */
        if (tu_gpu_vm_async_cancel_owner(&fixture.owner) != TU_UAPI_OK ||
            tu_fence_drain_ring(&fixture.owner, input_handle) !=
                TU_UAPI_OK ||
            values(&fixture, round, 0U) != 0)
            goto done;
        result = 0;
        goto done;
    }
    /* The invalid register write is a real device fault, never a fake Fence. */
    regs[TU_REG_VM_SELECT / sizeof(u32)] = TU_VM_MAX_CONTEXTS;
    mmio_mb();
    if (regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
            GPGPU_ERR_INVALID_CMD ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != gen_before ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != control_before ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before)
        goto done;
    active_fault = (regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
                    (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY)) ==
                   (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY);
    if (active_fault) {
        TuBoTransfer rejected = {0};
        int observed_status = tu_fence_observe_ring(&fixture.owner,
                                                    input_handle);
        u32 after_status = regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)];

        if (observed_status != TU_UAPI_NOT_READY &&
            observed_status != TU_UAPI_EXECUTION)
            goto done;
        if (observed_status == TU_UAPI_EXECUTION &&
            (after_status & GPGPU_STATUS_BUSY))
            goto done; /* Terminal while a worker is active releases hold. */
        if (observed_status == TU_UAPI_EXECUTION ||
            !(after_status & GPGPU_STATUS_BUSY))
            active_fault = false; /* Worker quiet won this observation race. */
        if (active_fault) {
            if (read_seq(regs, GPGPU_REG_FAULT_SEQ_LO,
                          GPGPU_REG_FAULT_SEQ_HI) != 0 ||
                read_seq(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                          GPGPU_REG_COMPLETED_SEQ_HI) != completed_before ||
                tu_fence_query(&fixture.owner, output_handle, &state,
                                &fence_result) != TU_UAPI_OK ||
                state != TU_FENCE_PENDING ||
                tu_gpu_vm_unmap(&fixture.owner, fixture.context,
                                 fixture.va[0], U26_PAGE64K) != TU_UAPI_BUSY)
                goto done;
            status = tu_bo_transfer_begin(&fixture.owner, fixture.context,
                                          fixture.bo[4], 0,
                                          fixture.bounce.phys_addr, 4U,
                                          false, &rejected);
            if (status != TU_UAPI_BUSY || rejected.submitted)
                goto done;
        }
    }
    if (!active_fault &&
        tu_gpu_vm_async_cancel_owner(&fixture.owner) != TU_UAPI_OK)
        goto done;
    if (tu_ring_init(tu_bo_device_ring(card), &tu_devices[card],
                      TU_RING_OFFSET, TU_RING_ENTRIES) != 0)
        goto done;
    status = tu_fence_observe_ring(&fixture.owner, input_handle);
    if ((active_fault && status != TU_UAPI_STALE) ||
        (!active_fault && status == TU_UAPI_NOT_READY) ||
        (active_fault &&
         (tu_fence_query(&fixture.owner, input_handle, &state,
                          &fence_result) != TU_UAPI_OK ||
          state != TU_FENCE_FAILED || fence_result != TU_UAPI_STALE)) ||
        tu_fence_progress() != TU_UAPI_OK ||
        tu_fence_query(&fixture.owner, output_handle, &state,
                        &fence_result) != TU_UAPI_OK ||
        state != TU_FENCE_FAILED ||
        (active_fault && fence_result != TU_UAPI_STALE) ||
        (!active_fault && fence_result == TU_UAPI_OK) ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != 0 ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != 0 ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != 0 ||
        tu_bo_free_bytes(card) != free_before)
        goto done;
    {
        TuContext *stale = NULL;

        status = tu_context_acquire(&fixture.owner, fixture.context,
                                    &stale);
        if (status == TU_UAPI_OK)
            tu_context_put(stale);
        if (status != TU_UAPI_STALE)
            goto done;
    }
    *observed = active_fault;
    result = 0;
done:
    if (cleanup(&fixture) != 0)
        result = -1;
    return result == 0 ? 0 : fail("busy-fault", card, status);
}

static int error_busy_window(u32 card)
{
    bool observed = false;

    for (u32 attempt = 0; attempt < 16U; ++attempt) {
        if (error_busy_attempt(card, attempt + 101U, &observed) != 0)
            return -1;
        if (observed)
            return 0;
    }
    return fail("error-busy-not-observed", card, -1);
}

/* A real parked Managed job is the input dependency of an unrelated Bind.
 * The fence must let fault service finish, but exclude new ownership changes
 * until the deferred shadow publishes its execute-time leaf state. */
static int managed_wait_bind_window(u32 card)
{
    static TuU17Fixture fixture;
    TuManagedInfo a_info = {0}, b_info = {0};
    TuGpuWaitInfo wait = {0};
    TuVmBindOp op = {0};
    TuFence *output = NULL;
    TuContext *selected = NULL;
    TuRing *ring;
    volatile u32 *regs;
    volatile u64 *b_leaf;
    u64 root_page = 0, a = 0, a_va = 0, b = 0, b_va = 0;
    u64 input_handle = 0, output_handle = 0, seqno = 0;
    u64 physical = 0, free_pending, vm_root, b_leaf_offset;
    u32 args[2], empty[96] = {0}, values[96];
    u32 root_before, root_hi_before, generation_before, tail_before;
    u32 state;
    bool gpu_valid = false, managed_invalid = false;
    int status = -1, fence_result, result = -1;
    u32 bytes = (u32)(tu_gpu_managed_ownership_end -
                      tu_gpu_managed_ownership_start);

    memset(&fixture, 0, sizeof(fixture));
    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        setup(&fixture, card) != 0 ||
        tu_task_allocate_page(&fixture.owner, TU_PAGE_TABLE,
                               &root_page) != 0)
        goto failed;
    fixture.owner.user_table.root_ppn.value = root_page >> PAGE_SIZE_BITS;
    if (tu_managed_alloc(&fixture.owner, fixture.context, 4096U,
                          &a, &a_va) != TU_UAPI_OK ||
        tu_managed_alloc(&fixture.owner, fixture.context, 4096U,
                          &b, &b_va) != TU_UAPI_OK ||
        tu_managed_query(&fixture.owner, a, &a_info) != TU_UAPI_OK ||
        tu_managed_query(&fixture.owner, b, &b_info) != TU_UAPI_OK)
        goto failed;
    for (u32 lane = 0; lane < 32U; ++lane)
        ((volatile u32 *)a_info.ram_physical)[lane] =
            0x2600U + card * 0x100U + lane * 3U;
    args[0] = (u32)a_va;
    args[1] = (u32)fixture.va[2];
    if (copy(&fixture, 0U, (void *)tu_gpu_managed_ownership_start,
              bytes, false) != 0 ||
        copy(&fixture, 1U, args, sizeof(args), false) != 0 ||
        copy(&fixture, 2U, empty, sizeof(empty), false) != 0)
        goto failed;
    ring = tu_bo_device_ring(card);
    if (!ring || tu_context_resolve(&fixture.owner, fixture.context,
                                     &selected) != TU_UAPI_OK)
        goto failed;
    regs = (volatile u32 *)ring->card->bar[0].addr;
    regs[TU_REG_VM_SELECT / sizeof(u32)] = tu_context_slot(selected);
    mmio_mb();
    if (regs[TU_REG_VM_SELECT / sizeof(u32)] !=
        tu_context_slot(selected))
        goto failed;
    vm_root = read_seq(regs, TU_REG_VM_ROOT_LO, TU_REG_VM_ROOT_HI);
    b_leaf_offset = vm_root + TU_VM_TABLE_ALIGN *
        (1U + ((u32)b_va >> 24)) +
        ((((u32)b_va >> TU_VM_PAGE_SHIFT) & 0xffU) * sizeof(u64));
    if (!vm_root || b_leaf_offset > ring->card->bar[2].size ||
        sizeof(u64) > ring->card->bar[2].size - b_leaf_offset)
        goto failed;
    b_leaf = (volatile u64 *)(ring->card->bar[2].addr + b_leaf_offset);
    mmio_acquire();
    if (*b_leaf != (b_info.vram_physical | TU_VM_PTE_LEAF |
                    TU_VM_PTE_MANAGED))
        goto failed;
    status = tu_gpu_vm_submit_fenced(&fixture.owner, fixture.context,
                                      fixture.va[0], fixture.va[1],
                                      1U, 64U, 0U, &input_handle);
    if (status != TU_UAPI_OK)
        goto failed;
    for (u32 spin = 0; spin < 20000000U; ++spin) {
        status = tu_gpu_vm_wait_query(&fixture.owner, fixture.context,
                                       &wait);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK || !wait.token ||
        wait.page != (u32)a_va || wait.access != TU_VM_ACCESS_R ||
        tu_fence_query(&fixture.owner, input_handle, &state,
                        &fence_result) != TU_UAPI_OK ||
        state != TU_FENCE_PENDING ||
        tu_managed_query(&fixture.owner, b, &b_info) != TU_UAPI_OK ||
        b_info.residency != TU_MANAGED_GPU_LEASED)
        goto failed;
    mmio_acquire();
    if (*b_leaf != (b_info.vram_physical | TU_VM_PTE_LEAF |
                    TU_VM_PTE_MANAGED))
        goto failed;
    op = (TuVmBindOp){TU_VM_BIND_MAP, TU_VM_ACCESS_R,
                      fixture.va[3], U26_PAGE64K, fixture.bo[3], 0, 0};
    root_before = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    root_hi_before = regs[TU_REG_VM_ROOT_HI / sizeof(u32)];
    generation_before = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    status = tu_gpu_vm_async_prepare(&fixture.owner, fixture.context,
                                      &op, 1U, input_handle, &output,
                                      &output_handle);
    if (status != TU_UAPI_OK || !output || !output_handle)
        goto failed;
    tu_gpu_vm_async_arm(output);
    free_pending = tu_bo_free_bytes(card);
    tail_before = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_fence_query(&fixture.owner, output_handle, &state,
                        &fence_result) != TU_UAPI_OK ||
        state != TU_FENCE_PENDING ||
        tu_managed_cpu_fault(&fixture.owner, a_va, true) != TU_UAPI_BUSY ||
        tu_managed_cpu_fault(&fixture.owner, b_va, true) != TU_UAPI_BUSY ||
        tu_managed_publish_gpu(&fixture.owner, b) != TU_UAPI_BUSY ||
        tu_managed_free(&fixture.owner, b) != TU_UAPI_BUSY ||
        tu_gpu_vm_managed_set_gpu(&fixture.owner, fixture.context,
                                   a_va, TU_MANAGED_BLOCK_BYTES,
                                   true) != TU_UAPI_BUSY ||
        tu_gpu_vm_managed_unmap(&fixture.owner, fixture.context,
                                 b_va, TU_MANAGED_BLOCK_BYTES) !=
            TU_UAPI_BUSY ||
        tu_gpu_vm_submit(&fixture.owner, fixture.context,
                          fixture.va[0], fixture.va[1], 1U, 64U, 0U,
                          &seqno) != TU_UAPI_BUSY ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != root_hi_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation_before ||
        tu_bo_free_bytes(card) != free_pending ||
        tu_managed_query(&fixture.owner, b, &b_info) != TU_UAPI_OK ||
        b_info.residency != TU_MANAGED_GPU_LEASED)
        goto failed;
    /* The input is parked on a genuine GPU fault while Bind is armed. */
    status = tu_managed_gpu_fault_service(&fixture.owner, a, &wait);
    if (status != TU_UAPI_OK ||
        tu_fence_drain_ring(&fixture.owner, input_handle) != TU_UAPI_OK ||
        tu_fence_query(&fixture.owner, output_handle, &state,
                        &fence_result) != TU_UAPI_OK ||
        state != TU_FENCE_PENDING ||
        tu_managed_cpu_fault(&fixture.owner, b_va, false) != TU_UAPI_BUSY)
        goto failed;
    if (tu_gpu_vm_managed_state(&fixture.owner, fixture.context,
                                 a_va, (1ULL << TU_VM_PAGE_SHIFT), &gpu_valid,
                                 &managed_invalid, &physical) !=
            TU_UAPI_OK || !gpu_valid || managed_invalid ||
        physical != a_info.vram_physical ||
        tu_gpu_vm_managed_state(&fixture.owner, fixture.context,
                                 b_va, (1ULL << TU_VM_PAGE_SHIFT), &gpu_valid,
                                 &managed_invalid, &physical) !=
            TU_UAPI_OK || gpu_valid || !managed_invalid ||
        physical != b_info.vram_physical)
        goto failed;
    if (tu_fence_progress() != TU_UAPI_OK ||
        tu_fence_query(&fixture.owner, output_handle, &state,
                        &fence_result) != TU_UAPI_OK ||
        state != TU_FENCE_SUCCEEDED || fence_result != TU_UAPI_OK ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] == root_before ||
        tu_gpu_vm_managed_state(&fixture.owner, fixture.context,
                                 a_va, (1ULL << TU_VM_PAGE_SHIFT), &gpu_valid,
                                 &managed_invalid, &physical) !=
            TU_UAPI_OK || !gpu_valid || managed_invalid ||
        physical != a_info.vram_physical ||
        tu_gpu_vm_managed_state(&fixture.owner, fixture.context,
                                 b_va, (1ULL << TU_VM_PAGE_SHIFT), &gpu_valid,
                                 &managed_invalid, &physical) !=
            TU_UAPI_OK || gpu_valid || !managed_invalid ||
        physical != b_info.vram_physical)
        goto failed;
    if (copy(&fixture, 2U, values, sizeof(values), true) != 0)
        goto failed;
    for (u32 lane = 0; lane < 32U; ++lane)
        if (values[lane] != 1U || values[32U + lane] != 85U ||
            values[64U + lane] !=
                0x2601U + card * 0x100U + lane * 3U)
            goto failed;
    if (tu_fence_destroy(&fixture.owner, output_handle) != TU_UAPI_OK ||
        tu_fence_destroy(&fixture.owner, input_handle) != TU_UAPI_OK)
        goto failed;
    output_handle = input_handle = 0;
    /* A prepare discarded before arm must release the Managed barrier. */
    op = (TuVmBindOp){TU_VM_BIND_PROTECT,
                      TU_VM_ACCESS_R | TU_VM_ACCESS_W,
                      fixture.va[3], U26_PAGE64K, 0, 0, 0};
    status = tu_gpu_vm_async_prepare(&fixture.owner, fixture.context,
                                      &op, 1U, 0, &output,
                                      &output_handle);
    if (status != TU_UAPI_OK || !output || !output_handle ||
        tu_managed_cpu_fault(&fixture.owner, b_va, false) != TU_UAPI_BUSY)
        goto failed;
    tu_gpu_vm_async_rollback(output);
    output = NULL;
    if (tu_fence_query(&fixture.owner, output_handle, &state,
                        &fence_result) != TU_UAPI_STALE ||
        tu_managed_cpu_fault(&fixture.owner, b_va, false) != TU_UAPI_OK ||
        tu_managed_query(&fixture.owner, b, &b_info) != TU_UAPI_OK ||
        b_info.residency != TU_MANAGED_CPU_RESIDENT ||
        tu_managed_cpu_fault(&fixture.owner, a_va, false) != TU_UAPI_OK ||
        tu_managed_free(&fixture.owner, b) != TU_UAPI_OK ||
        tu_managed_free(&fixture.owner, a) != TU_UAPI_OK)
        goto failed;
    b = a = 0;
    result = 0;
failed:
    if (result != 0) {
        /* Retain in-flight backing on failure, rather than masking a UAF. */
        return fail("managed-bind-wait", card, status);
    }
    if (cleanup(&fixture) != 0)
        return fail("managed-bind-cleanup", card, -1);
    tu_task_release(&fixture.owner);
    return 0;
}

int tu_test_unit26(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (run_card(card) != 0 || error_busy_window(card) != 0 ||
            managed_wait_bind_window(card) != 0)
            return -1;
    if (tu_run_user_unit(26U) != 0)
        return -1;
    tu_puts("TU U26 CHECK opaque fences, deferred bind and mapped GPU work\n");
    tu_puts("TU U26 CHECK Managed WAIT service precedes deferred Bind commit\n");
    return 0;
}
