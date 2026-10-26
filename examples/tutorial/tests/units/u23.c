#include "managed.h"
#include "iommu.h"
#include "tu_contract.h"
#include "tu_test_support.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_managed_ownership_start[];
extern const u8 tu_gpu_managed_ownership_end[];

enum { U23_CODE, U23_ARGS, U23_OUTPUT, U23_OBJECTS };
#define U23_PAGE (1ULL << TU_VM_PAGE_SHIFT)

typedef struct TuU35Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 context;
    u64 bo[U23_OBJECTS];
    u64 va[U23_OBJECTS];
    u64 managed;
    u64 managed_va;
} TuU35Fixture;

static TuU35Fixture fixture;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U23 FAIL phase=");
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

    if (object >= U23_OBJECTS || !source || !bytes ||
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

static int setup(u32 card, TuManagedInfo *info)
{
    static const u64 addresses[U23_OBJECTS] = {
        0x10000ULL, 0x20000ULL, 0x40000ULL,
    };
    u32 bytes = (u32)(tu_gpu_managed_ownership_end -
                      tu_gpu_managed_ownership_start);
    u32 args[2];
    u32 empty[96] = {0};
    u64 root;
    int status;

    fixture.owner.slot = 0;
    fixture.owner.generation = 0x3500U + card;
    fixture.foreign.slot = 1;
    fixture.foreign.generation = 0x35f0U + card;
    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        tu_task_allocate_page(&fixture.owner, TU_PAGE_TABLE, &root) != 0)
        return TU_UAPI_NO_MEMORY;
    fixture.owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    status = tu_context_create(&fixture.owner, card, &fixture.context);
    if (status != TU_UAPI_OK)
        return status;
    if (dma_alloc_pages(0, &fixture.bounce) != 0)
        return TU_UAPI_NO_MEMORY;
    for (u32 i = 0; i < U23_OBJECTS; ++i) {
        u32 access = i == U23_CODE ? TU_VM_ACCESS_X :
                     i == U23_ARGS ? TU_VM_ACCESS_R :
                     TU_VM_ACCESS_W;

        status = tu_bo_create(&fixture.owner, fixture.context,
                              U23_PAGE, &fixture.bo[i]);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_gpuva_reserve(&fixture.owner, fixture.context,
                                  addresses[i], U23_PAGE,
                                  &fixture.va[i]);
        if (status != TU_UAPI_OK || fixture.va[i] != addresses[i])
            return TU_UAPI_EXECUTION;
        status = tu_gpu_vm_map(&fixture.owner, fixture.context,
                               fixture.va[i], fixture.bo[i], 0,
                               U23_PAGE, access);
        if (status != TU_UAPI_OK)
            return status;
    }
    status = tu_managed_alloc(&fixture.owner, fixture.context,
                              TU_MANAGED_BLOCK_BYTES,
                              &fixture.managed, &fixture.managed_va);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_managed_query(&fixture.owner, fixture.managed, info);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 page = 0; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
        volatile u32 *word = (volatile u32 *)(info->ram_physical +
                                              (u64)page * PAGE_SIZE);
        word[0] = 0x35000000U | (card << 16) | page;
        word[1023] = 0x35ff0000U | (card << 8) | page;
    }
    for (u32 lane = 0; lane < 32; ++lane)
        ((volatile u32 *)info->ram_physical)[lane] = 0x3500U + lane * 3U;
    args[0] = (u32)fixture.managed_va;
    args[1] = (u32)fixture.va[U23_OUTPUT];
    if (transfer(U23_CODE, tu_gpu_managed_ownership_start, bytes) !=
            TU_UAPI_OK ||
        transfer(U23_ARGS, args, sizeof(args)) != TU_UAPI_OK ||
        transfer(U23_OUTPUT, empty, sizeof(empty)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return TU_UAPI_OK;
}

static int cleanup(void)
{
    int result = 0;

    if (fixture.managed &&
        tu_managed_free(&fixture.owner, fixture.managed) != TU_UAPI_OK)
        result = -1;
    if (tu_gpu_vm_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (tu_gpuva_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (tu_bo_drop_owner(&fixture.owner) != TU_UAPI_OK)
        result = -1;
    if (fixture.context && tu_context_destroy(&fixture.owner,
                                               fixture.context) != TU_UAPI_OK)
        result = -1;
    if (fixture.bounce.cpu_addr)
        dma_free_pages(&fixture.bounce);
    tu_task_release(&fixture.owner);
    return result;
}

/* WAIT_DMA is a private fault-token operation, not an ordinary ring DMA. */
static int reject_bad_wait_dma(u32 card, const TuManagedInfo *info,
                               const TuGpuWaitInfo *wait, TuRing *ring)
{
    volatile u32 *regs = (volatile u32 *)ring->card->bar[0].addr;
    volatile u32 *target = (volatile u32 *)(ring->card->bar[2].addr +
                                              info->vram_physical);
    TuGpuWaitInfo after = {0};
    u64 guest = fixture.bounce.phys_addr;
    u64 completed, fault;
    u32 canary[4];
    int result = -1;
#if TU_IOMMU
    TuIommuMap *mapping = NULL;

    if (tu_iommu_map(card, guest, TU_DMA_PAGE_BYTES, false,
                     &mapping, &guest) != 0)
        return -1;
#endif
    mmio_acquire();
    completed = (u64)regs[GPGPU_REG_COMPLETED_SEQ_LO / sizeof(u32)] |
                ((u64)regs[GPGPU_REG_COMPLETED_SEQ_HI / sizeof(u32)] << 32);
    fault = (u64)regs[GPGPU_REG_FAULT_SEQ_LO / sizeof(u32)] |
            ((u64)regs[GPGPU_REG_FAULT_SEQ_HI / sizeof(u32)] << 32);
    canary[0] = target[0];
    canary[1] = target[1];
    canary[2] = target[TU_DMA_PAGE_BYTES / sizeof(u32) - 1U];
    canary[3] = target[TU_DMA_PAGE_BYTES / sizeof(u32)];
    ((u32 *)fixture.bounce.cpu_addr)[0] = 0xa5d23c71U;
    ((u32 *)fixture.bounce.cpu_addr)[1] = 0x5a7ce314U;
    ((u8 *)fixture.bounce.cpu_addr)[TU_DMA_PAGE_BYTES - 1U] = 0x6dU;
    regs[TU_REG_VM_WAIT_DMA_GUEST_LO / sizeof(u32)] = (u32)guest;
    regs[TU_REG_VM_WAIT_DMA_GUEST_HI / sizeof(u32)] = (u32)(guest >> 32);
    regs[TU_REG_VM_WAIT_DMA_OFFSET_LO / sizeof(u32)] =
        (u32)info->vram_physical;
    regs[TU_REG_VM_WAIT_DMA_OFFSET_HI / sizeof(u32)] =
        (u32)(info->vram_physical >> 32);

    /* Correct token with zero length, then a 4 KiB page crossing. */
    regs[TU_REG_VM_WAIT_DMA_BYTES / sizeof(u32)] = 0;
    mmio_release();
    regs[TU_REG_VM_WAIT_DMA_EXEC / sizeof(u32)] = wait->token;
    mmio_acquire();
    if (regs[TU_REG_VM_WAIT_DMA_STATUS / sizeof(u32)] !=
            TU_VM_WAIT_DMA_FAILED)
        goto done;
    regs[TU_REG_VM_WAIT_DMA_GUEST_LO / sizeof(u32)] =
        (u32)(guest + TU_DMA_PAGE_BYTES - 1U);
    regs[TU_REG_VM_WAIT_DMA_GUEST_HI / sizeof(u32)] =
        (u32)((guest + TU_DMA_PAGE_BYTES - 1U) >> 32);
    regs[TU_REG_VM_WAIT_DMA_OFFSET_LO / sizeof(u32)] =
        (u32)(info->vram_physical + TU_DMA_PAGE_BYTES - 1U);
    regs[TU_REG_VM_WAIT_DMA_OFFSET_HI / sizeof(u32)] =
        (u32)((info->vram_physical + TU_DMA_PAGE_BYTES - 1U) >> 32);
    regs[TU_REG_VM_WAIT_DMA_BYTES / sizeof(u32)] = 2U;
    mmio_release();
    regs[TU_REG_VM_WAIT_DMA_EXEC / sizeof(u32)] = wait->token;
    mmio_acquire();
    if (regs[TU_REG_VM_WAIT_DMA_STATUS / sizeof(u32)] !=
            TU_VM_WAIT_DMA_FAILED)
        goto done;

    /* Valid shape with the wrong token cannot copy or retire the dispatch. */
    regs[TU_REG_VM_WAIT_DMA_GUEST_LO / sizeof(u32)] = (u32)guest;
    regs[TU_REG_VM_WAIT_DMA_GUEST_HI / sizeof(u32)] = (u32)(guest >> 32);
    regs[TU_REG_VM_WAIT_DMA_OFFSET_LO / sizeof(u32)] =
        (u32)info->vram_physical;
    regs[TU_REG_VM_WAIT_DMA_OFFSET_HI / sizeof(u32)] =
        (u32)(info->vram_physical >> 32);
    regs[TU_REG_VM_WAIT_DMA_BYTES / sizeof(u32)] = TU_DMA_PAGE_BYTES;
    mmio_release();
    regs[TU_REG_VM_WAIT_DMA_EXEC / sizeof(u32)] = wait->token + 1U;
    mmio_acquire();
    if (regs[TU_REG_VM_WAIT_DMA_STATUS / sizeof(u32)] !=
            TU_VM_WAIT_DMA_FAILED ||
        regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] != TU_VM_WAITING ||
        regs[TU_REG_VM_WAIT_TOKEN / sizeof(u32)] != wait->token ||
        ((u64)regs[GPGPU_REG_COMPLETED_SEQ_LO / sizeof(u32)] |
         ((u64)regs[GPGPU_REG_COMPLETED_SEQ_HI / sizeof(u32)] << 32)) !=
            completed ||
        ((u64)regs[GPGPU_REG_FAULT_SEQ_LO / sizeof(u32)] |
         ((u64)regs[GPGPU_REG_FAULT_SEQ_HI / sizeof(u32)] << 32)) != fault ||
        target[0] != canary[0] || target[1] != canary[1] ||
        target[TU_DMA_PAGE_BYTES / sizeof(u32) - 1U] != canary[2] ||
        target[TU_DMA_PAGE_BYTES / sizeof(u32)] != canary[3] ||
        tu_gpu_vm_wait_query(&fixture.owner, fixture.context, &after) !=
            TU_UAPI_OK ||
        after.token != wait->token || after.seqno != wait->seqno ||
        after.page != wait->page || after.access != wait->access ||
        tu_ring_poll(ring, wait->seqno) != TU_UAPI_NOT_READY)
        goto done;
    result = 0;
done:
#if TU_IOMMU
    if (tu_iommu_unmap(mapping) != 0)
        tu_iommu_failstop("U23 rejected WAIT DMA mapping unmap");
#endif
    return result;
}

static int run_card(u32 card)
{
    TuManagedInfo info = {0};
    TuGpuWaitInfo wait = {0}, wrong;
    TuRing *ring;
    TuBo *mapped = NULL;
    volatile u32 *output;
    u64 output_offset = 0, seqno = 0, physical = 0;
    bool contiguous = false;
    int status, result = -1;

    fixture = (TuU35Fixture){0};
    status = setup(card, &info);
    if (status != TU_UAPI_OK) {
        fail("setup", card, status);
        goto done;
    }
    ring = tu_bo_device_ring(card);
    status = tu_gpu_vm_submit(&fixture.owner, fixture.context,
                              fixture.va[U23_CODE], fixture.va[U23_ARGS],
                              1U, 64U, 0U, &seqno);
    if (status != TU_UAPI_OK ||
        PageTable_user_range(&fixture.owner.user_table,
                             fixture.managed_va, 1, PTE_R,
                             &physical, &contiguous) == 0 ||
        tu_managed_query(&fixture.owner, fixture.managed, &info) !=
            TU_UAPI_OK || info.residency != TU_MANAGED_GPU_LEASED) {
        fail("lease-before-accept", card, status);
        goto done;
    }
    for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
        status = tu_gpu_vm_wait_query(&fixture.owner, fixture.context,
                                       &wait);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK || wait.seqno != seqno ||
        wait.page != fixture.managed_va ||
        wait.access != TU_VM_ACCESS_R ||
        tu_ring_poll(ring, seqno) != TU_UAPI_NOT_READY ||
        tu_gpu_vm_wait_query(&fixture.foreign, fixture.context,
                              &wrong) != TU_UAPI_STALE) {
        fail("wait-lease", card, status);
        goto done;
    }
    if (tu_managed_free(&fixture.owner, fixture.managed) != TU_UAPI_BUSY) {
        fail("free-while-waiting", card, -1);
        goto done;
    }
    if (reject_bad_wait_dma(card, &info, &wait, ring)) {
        fail("bad-wait-dma", card, -1);
        goto done;
    }
    if (tu_bo_map_acquire(&fixture.owner, fixture.context,
                          fixture.bo[U23_OUTPUT], 0, U23_PAGE,
                          &mapped, &output_offset) != TU_UAPI_OK) {
        fail("output-map", card, -1);
        goto done;
    }
    output = (volatile u32 *)(ring->card->bar[2].addr + output_offset);
    mmio_acquire();
    for (u32 lane = 0; lane < 32; ++lane)
        if (output[lane] != 1 || output[32 + lane] != 85 ||
            output[64 + lane] != 0) {
            fail("peer-while-waiting", card, lane);
            goto done;
        }
    wrong = wait;
    wrong.token++;
    if (tu_managed_gpu_fault_service(&fixture.owner, fixture.managed,
                                      &wrong) != TU_UAPI_STALE ||
        tu_managed_gpu_fault_service(&fixture.foreign, fixture.managed,
                                      &wait) != TU_UAPI_STALE ||
        tu_ring_poll(ring, seqno) != TU_UAPI_NOT_READY) {
        fail("stale-foreign", card, -1);
        goto done;
    }
    status = tu_managed_gpu_fault_service(&fixture.owner, fixture.managed,
                                           &wait);
    if (status != TU_UAPI_OK || tu_ring_wait(ring, seqno) != 0) {
        fail("fault-h2d-resume", card, status);
        goto done;
    }
    mmio_acquire();
    for (u32 lane = 0; lane < 32; ++lane)
        if (output[64 + lane] != 0x3501U + lane * 3U) {
            fail("gpu-result", card, lane);
            goto done;
        }
    if (tu_managed_gpu_fault_service(&fixture.owner, fixture.managed,
                                      &wait) != TU_UAPI_NOT_READY) {
        fail("late-idempotent", card, -1);
        goto done;
    }
    status = tu_managed_cpu_fault(&fixture.owner,
                                   fixture.managed_va + 97U, true);
    if (status != TU_UAPI_OK ||
        tu_managed_query(&fixture.owner, fixture.managed, &info) !=
            TU_UAPI_OK || info.residency != TU_MANAGED_CPU_RESIDENT ||
        PageTable_user_range(&fixture.owner.user_table,
                             fixture.managed_va,
                             TU_MANAGED_BLOCK_BYTES,
                             PTE_R | PTE_W, &physical,
                             &contiguous) != 0 || !contiguous) {
        fail("cpu-reclaim", card, status);
        goto done;
    }
    for (u32 lane = 0; lane < 32; ++lane)
        if (((volatile u32 *)info.ram_physical)[lane] !=
            0x3501U + lane * 3U) {
            fail("d2h-result", card, lane);
            goto done;
        }
    for (u32 page = 1; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE;
         ++page) {
        volatile u32 *word = (volatile u32 *)(info.ram_physical +
                                              (u64)page * PAGE_SIZE);
        if (word[0] != (0x35000000U | (card << 16) | page) ||
            word[1023] != (0x35ff0000U | (card << 8) | page)) {
            fail("unmigrated-pages", card, page);
            goto done;
        }
    }
    result = 0;
done:
    if (mapped)
        tu_bo_map_release(mapped);
    if (cleanup() != 0)
        result = -1;
    return result;
}

int tu_test_unit23(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (run_card(card) != 0)
            return -1;
    tu_puts("TU U23 CHECK lease=1 h2d=1 resume=1 d2h=1 rollback=1 cards=");
    tu_print_dec(tu_device_count);
    tu_puts("\n");
    return 0;
}
