#include "gpu_vm.h"
#include "tu_contract.h"
#include "tu_test_support.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_warp_resume_start[], tu_gpu_warp_resume_end[];

enum { U22_CODE, U22_ARGS, U22_TARGET, U22_OUTPUT, U22_OBJECTS };
#define U22_PAGE (1ULL << TU_VM_PAGE_SHIFT)

typedef struct TuU34Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 context;
    u64 bo[U22_OBJECTS];
    u64 va[U22_OBJECTS];
    u32 card;
} TuU34Fixture;

static TuU34Fixture fixture;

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

static int transfer(u32 object, const void *source, u32 bytes)
{
    TuBoTransfer work = {0};
    int status;

    if (object >= U22_OBJECTS || !source || !bytes ||
        bytes > TU_DMA_PAGE_BYTES)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < bytes; ++i)
        ((u8 *)fixture.bounce.cpu_addr)[i] = ((const u8 *)source)[i];
    status = tu_bo_transfer_begin(&fixture.owner, fixture.context,
                                  fixture.bo[object], 0,
                                  fixture.bounce.phys_addr, bytes,
                                  false, &work);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_transfer_wait(&work);
    if (work.quiet)
        tu_bo_transfer_end(&work);
    return status;
}

static int setup(u32 card)
{
    static const u64 addresses[U22_OBJECTS] = {
        0x10000ULL, 0x20000ULL, 0x30000ULL, 0x40000ULL,
    };
    u32 program_bytes = (u32)(tu_gpu_warp_resume_end -
                              tu_gpu_warp_resume_start);
    u32 args[2];
    u32 target[32];
    u32 empty[96] = {0};
    int status;

    fixture.card = card;
    fixture.owner.slot = 0U;
    fixture.owner.generation = 0x3400U + card;
    fixture.foreign.slot = 1U;
    fixture.foreign.generation = 0x34f0U + card;
    if (!program_bytes || program_bytes > TU_DMA_PAGE_BYTES ||
        (program_bytes & 3U))
        return TU_UAPI_INVALID;
    status = tu_context_create(&fixture.owner, card, &fixture.context);
    if (status != TU_UAPI_OK)
        return status;
    if (dma_alloc_pages(0, &fixture.bounce) != 0)
        return TU_UAPI_NO_MEMORY;
    for (u32 i = 0; i < U22_OBJECTS; ++i) {
        u32 permissions = i == U22_CODE ? TU_VM_ACCESS_X :
                          i == U22_ARGS || i == U22_TARGET ?
                          TU_VM_ACCESS_R : TU_VM_ACCESS_W;

        status = tu_bo_create(&fixture.owner, fixture.context,
                              U22_PAGE, &fixture.bo[i]);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_gpuva_reserve(&fixture.owner, fixture.context,
                                  addresses[i], U22_PAGE,
                                  &fixture.va[i]);
        if (status != TU_UAPI_OK || fixture.va[i] != addresses[i])
            return status == TU_UAPI_OK ? TU_UAPI_EXECUTION : status;
        status = tu_gpu_vm_map(&fixture.owner, fixture.context,
                               fixture.va[i], fixture.bo[i], 0,
                               U22_PAGE, permissions);
        if (status != TU_UAPI_OK)
            return status;
    }
    args[0] = (u32)fixture.va[U22_TARGET];
    args[1] = (u32)fixture.va[U22_OUTPUT];
    for (u32 lane = 0; lane < 32U; ++lane)
        target[lane] = 0x3400U + lane * 7U;
    if (transfer(U22_CODE, tu_gpu_warp_resume_start,
                 program_bytes) != TU_UAPI_OK ||
        transfer(U22_ARGS, args, sizeof(args)) != TU_UAPI_OK ||
        transfer(U22_TARGET, target, sizeof(target)) != TU_UAPI_OK ||
        transfer(U22_OUTPUT, empty, sizeof(empty)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return tu_gpu_vm_managed_set_gpu(&fixture.owner, fixture.context,
                                     fixture.va[U22_TARGET], U22_PAGE,
                                     false);
}

static int cleanup(void)
{
    int result = 0;

    if (tu_gpu_vm_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (tu_gpuva_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (tu_bo_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (fixture.context &&
        tu_context_destroy(&fixture.owner, fixture.context) != TU_UAPI_OK)
        result = -1;
    if (!result && fixture.bounce.cpu_addr)
        dma_free_pages(&fixture.bounce);
    tu_task_release(&fixture.owner);
    return result;
}

static int await_wait_record(TuGpuWaitInfo *wait)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
        status = tu_gpu_vm_wait_query(&fixture.owner, fixture.context, wait);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    return status;
}

static int run_card(u32 card)
{
    TuGpuWaitInfo wait = {0}, again = {0};
    TuRing *ring;
    TuBo *mapped = NULL;
    TuBo *target_map = NULL;
    volatile u32 *regs;
    volatile u32 *output;
    volatile u64 *leaf;
    u64 output_offset = 0, target_offset = 0, seqno = 0, completed;
    u64 root, leaf_offset, prior, wanted;
    int status, result = -1;

    fixture = (TuU34Fixture){0};
    status = setup(card);
    if (status != TU_UAPI_OK) {
        fail("setup", card, status);
        goto done;
    }
    ring = tu_bo_device_ring(card);
    regs = (volatile u32 *)ring->card->bar[0].addr;
    if (tu_gpu_vm_wait_query(&fixture.owner, fixture.context, &wait) !=
        TU_UAPI_NOT_READY ||
        tu_gpu_vm_wait_query(&fixture.foreign, fixture.context, &wait) !=
            TU_UAPI_STALE) {
        fail("premature-or-foreign", card, -1);
        goto done;
    }
    completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                               GPGPU_REG_COMPLETED_SEQ_HI);
    status = tu_gpu_vm_submit(&fixture.owner, fixture.context,
                              fixture.va[U22_CODE], fixture.va[U22_ARGS],
                              1U, 64U, 0U, &seqno);
    if (status != TU_UAPI_OK) {
        fail("submit", card, status);
        goto done;
    }
    status = await_wait_record(&wait);
    if (status != TU_UAPI_OK || !wait.token || wait.seqno != seqno ||
        wait.reset_generation != ring->generation ||
        wait.page != (u32)fixture.va[U22_TARGET] ||
        wait.address < wait.page ||
        wait.address - wait.page >= U22_PAGE ||
        wait.access != TU_VM_ACCESS_R ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] ||
        tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                       GPGPU_REG_COMPLETED_SEQ_HI) != completed ||
        tu_ring_poll(ring, seqno) != TU_UAPI_NOT_READY) {
        fail("waiting-record", card, status);
        goto done;
    }
    if (tu_bo_map_acquire(&fixture.owner, fixture.context,
                          fixture.bo[U22_OUTPUT], 0, U22_PAGE,
                          &mapped, &output_offset) != TU_UAPI_OK) {
        fail("output-map", card, -1);
        goto done;
    }
    output = (volatile u32 *)(ring->card->bar[2].addr + output_offset);
    mmio_acquire();
    for (u32 lane = 0; lane < 32U; ++lane)
        if (output[lane] != 1U || output[32U + lane] != 85U ||
            output[64U + lane] != 0U) {
            fail("warp-progress", card, (int)lane);
            goto done;
        }
    regs[TU_REG_VM_WAIT_RESUME / sizeof(u32)] = wait.token + 1U;
    regs[TU_REG_VM_WAIT_ABORT / sizeof(u32)] = wait.token + 1U;
    if (tu_gpu_vm_wait_query(&fixture.owner, fixture.context,
                              &again) != TU_UAPI_OK ||
        again.token != wait.token ||
        tu_ring_poll(ring, seqno) != TU_UAPI_NOT_READY) {
        fail("wrong-token", card, -1);
        goto done;
    }
    if (tu_bo_map_acquire(&fixture.owner, fixture.context,
                          fixture.bo[U22_TARGET], 0, U22_PAGE,
                          &target_map, &target_offset) != TU_UAPI_OK) {
        fail("target-map", card, -1);
        goto done;
    }
    root = tu_unit_read64(ring, TU_REG_VM_ROOT_LO, TU_REG_VM_ROOT_HI);
    leaf_offset = root + TU_VM_TABLE_ALIGN *
                  (1U + (wait.page >> 24)) +
                  (((wait.page >> TU_VM_PAGE_SHIFT) & 0xffU) * sizeof(u64));
    if (leaf_offset > ring->card->bar[2].size ||
        sizeof(u64) > ring->card->bar[2].size - leaf_offset) {
        fail("leaf-range", card, -1);
        goto done;
    }
    leaf = (volatile u64 *)(ring->card->bar[2].addr + leaf_offset);
    prior = target_offset | TU_VM_PTE_LEAF | TU_VM_PTE_MANAGED;
    wanted = target_offset | TU_VM_PTE_VALID | TU_VM_PTE_LEAF |
             TU_VM_PTE_R;
    mmio_acquire();
    if (*leaf != prior) {
        fail("managed-leaf", card, -1);
        goto done;
    }
    *leaf = wanted;
    mmio_release();
    if (*leaf != wanted) {
        fail("leaf-publish", card, -1);
        goto done;
    }
    regs[TU_REG_VM_WAIT_RESUME / sizeof(u32)] = wait.token;
    mmio_mb();
    if (tu_gpu_vm_wait_query(&fixture.owner, fixture.context,
                              &again) != TU_UAPI_OK ||
        again.token != wait.token ||
        tu_ring_poll(ring, seqno) != TU_UAPI_NOT_READY ||
        regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] != TU_VM_WAITING) {
        fail("missing-invalidate", card, -1);
        goto done;
    }
    mmio_acquire();
    for (u32 lane = 0; lane < 32U; ++lane)
        if (output[64U + lane] != 0U) {
            fail("premature-replay", card, (int)lane);
            goto done;
        }
    tu_bo_map_release(target_map);
    target_map = NULL;
    status = tu_gpu_vm_fault_publish_page(&fixture.owner,
                                           fixture.context,
                                           fixture.va[U22_TARGET],
                                           U22_PAGE, &wait);
    if (status != TU_UAPI_OK ||
        tu_gpu_vm_wait_resume(&fixture.owner, fixture.context,
                              &wait) != TU_UAPI_OK ||
        tu_ring_wait(ring, seqno) != 0) {
        fail("resume", card, status);
        goto done;
    }
    mmio_acquire();
    for (u32 lane = 0; lane < 32U; ++lane)
        if (output[lane] != 1U || output[32U + lane] != 85U ||
            output[64U + lane] != 0x3400U + lane * 7U) {
            fail("replay-value", card, (int)lane);
            goto done;
        }
    if (regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)]) {
        fail("resume-terminal", card, -1);
        goto done;
    }
    result = 0;
done:
    if (target_map)
        tu_bo_map_release(target_map);
    if (mapped)
        tu_bo_map_release(mapped);
    ring = tu_bo_device_ring(card);
    if (ring && tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                             TU_RING_ENTRIES) != 0)
        result = -1;
    if (ring) {
        regs = (volatile u32 *)ring->card->bar[0].addr;
        regs[TU_REG_VM_WAIT_RESUME / sizeof(u32)] = wait.token;
        if (regs[TU_REG_VM_WAIT_STATE / sizeof(u32)])
            result = -1;
    }
    if (cleanup() != 0)
        result = -1;
    return result;
}

/* A parked Warp must fail closed on explicit abort and on reset/join. */
static int terminate_wait_card(u32 card, bool abort)
{
    TuGpuWaitInfo wait = {0};
    TuRing *ring;
    TuBo *mapped = NULL;
    volatile u32 *regs;
    volatile u32 *output;
    u64 seqno = 0, completed, output_offset = 0;
    int status, result = -1;
    bool reset_done = false;

    fixture = (TuU34Fixture){0};
    status = setup(card);
    if (status != TU_UAPI_OK) {
        fail("terminate-setup", card, status);
        goto done;
    }
    ring = tu_bo_device_ring(card);
    regs = (volatile u32 *)ring->card->bar[0].addr;
    completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                               GPGPU_REG_COMPLETED_SEQ_HI);
    status = tu_gpu_vm_submit(&fixture.owner, fixture.context,
                              fixture.va[U22_CODE], fixture.va[U22_ARGS],
                              1U, 64U, 0U, &seqno);
    if (status != TU_UAPI_OK || await_wait_record(&wait) != TU_UAPI_OK ||
        !wait.token || wait.seqno != seqno ||
        wait.reset_generation != ring->generation ||
        tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                       GPGPU_REG_COMPLETED_SEQ_HI) != completed ||
        tu_ring_poll(ring, seqno) != TU_UAPI_NOT_READY) {
        fail("terminate-waiting", card, status);
        goto done;
    }
    if (tu_bo_map_acquire(&fixture.owner, fixture.context,
                          fixture.bo[U22_OUTPUT], 0, U22_PAGE,
                          &mapped, &output_offset) != TU_UAPI_OK) {
        fail("terminate-output-map", card, -1);
        goto done;
    }
    output = (volatile u32 *)(ring->card->bar[2].addr + output_offset);
    if (abort) {
        regs[TU_REG_VM_WAIT_ABORT / sizeof(u32)] = wait.token;
        mmio_mb();
        status = TU_UAPI_NOT_READY;
        for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
            status = tu_ring_poll(ring, seqno);
            if (status != TU_UAPI_NOT_READY)
                break;
        }
        if (status != TU_UAPI_EXECUTION ||
            tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                           GPGPU_REG_COMPLETED_SEQ_HI) != completed ||
            tu_unit_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                           GPGPU_REG_FAULT_SEQ_HI) != seqno ||
            !regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] ||
            regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] ||
            tu_gpu_vm_wait_query(&fixture.owner, fixture.context,
                                  &wait) != TU_UAPI_NOT_READY) {
            fail("terminate-abort", card, status);
            goto done;
        }
    } else {
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0) {
            fail("terminate-reset", card, -1);
            goto done;
        }
        reset_done = true;
        if (tu_ring_poll(ring, seqno) != TU_UAPI_STALE ||
            tu_gpu_vm_wait_query(&fixture.owner, fixture.context,
                                  &wait) != TU_UAPI_STALE ||
            regs[TU_REG_VM_WAIT_STATE / sizeof(u32)]) {
            fail("terminate-stale", card, -1);
            goto done;
        }
    }
    mmio_acquire();
    for (u32 lane = 0; lane < 32U; ++lane)
        if (output[lane] != 1U || output[32U + lane] != 85U ||
            output[64U + lane] != 0U) {
            fail("terminate-output-poison", card, (int)lane);
            goto done;
        }
    result = 0;
done:
    if (mapped)
        tu_bo_map_release(mapped);
    ring = tu_bo_device_ring(card);
    if (ring && !reset_done &&
        tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                     TU_RING_ENTRIES) != 0)
        result = -1;
    if (cleanup() != 0)
        result = -1;
    return result;
}

int tu_test_unit22(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (run_card(card) != 0 || terminate_wait_card(card, true) != 0 ||
            terminate_wait_card(card, false) != 0 || run_card(card) != 0)
            return -1;
    tu_puts("TU U22 CHECK no-invalidate resume denied, waiting abort/reset\n");
    tu_puts("TU U22 CHECK waiting=1 peer-progress=1 replay-once=1 token=1 reset=1 cards=");
    tu_print_dec(tu_device_count);
    tu_puts("\n");
    return 0;
}
