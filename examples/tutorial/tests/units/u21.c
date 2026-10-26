#include "gpu_vm.h"
#include "tu_contract.h"
#include "tu_test_support.h"

extern const u8 tu_gpu_managed_fault_start[];
extern const u8 tu_gpu_managed_fault_end[];

enum {
    U21_CODE,
    U21_ARGS,
    U21_TARGET,
    U21_OBJECTS,
};

typedef struct TuU33Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 context;
    u64 bo[U21_OBJECTS];
    u64 va[U21_OBJECTS];
    u32 card;
} TuU33Fixture;

static int fail(const char *phase, u32 card, u32 reason, int status)
{
    tu_puts("TU U21 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/reason/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_dec(reason);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int copy_to_bo(TuU33Fixture *fixture, u32 object,
                      const void *source, u32 bytes)
{
    TuBoTransfer transfer = {0};
    const u8 *input = source;
    int status;

    if (!source || object >= U21_OBJECTS || !bytes ||
        bytes > TU_DMA_PAGE_BYTES)
        return TU_UAPI_INVALID;
    for (u32 index = 0; index < bytes; ++index)
        ((u8 *)fixture->bounce.cpu_addr)[index] = input[index];
    status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                                  fixture->bo[object], 0,
                                  fixture->bounce.phys_addr, bytes,
                                  false, &transfer);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_transfer_wait(&transfer);
    if (transfer.quiet)
        tu_bo_transfer_end(&transfer);
    return status;
}

static int cleanup(TuU33Fixture *fixture)
{
    int result = 0;

    if (tu_gpu_vm_drop_owner(&fixture->owner) != TU_UAPI_OK)
        result = -1;
    if (tu_gpuva_drop_owner(&fixture->owner) != TU_UAPI_OK)
        result = -1;
    if (tu_bo_drop_owner(&fixture->owner) != TU_UAPI_OK)
        result = -1;
    if (fixture->context &&
        tu_context_destroy(&fixture->owner, fixture->context) !=
            TU_UAPI_OK)
        result = -1;
    if (result == 0 && fixture->bounce.cpu_addr)
        dma_free_pages(&fixture->bounce);
    return result;
}

static int setup(TuU33Fixture *fixture, u32 card, u32 reason)
{
    static const u64 address[U21_OBJECTS] = {
        0x10000ULL,
        0x20000ULL,
        0x30000ULL,
    };
    u32 target_permissions = reason == TU_VM_REASON_PERMISSION ?
                             TU_VM_ACCESS_W : TU_VM_ACCESS_R;
    int status;

    fixture->card = card;
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x3300U + card * 4U + reason;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = 0x33f0U + card;
    status = tu_context_create(&fixture->owner, card, &fixture->context);
    if (status != TU_UAPI_OK)
        return status;
    if (dma_alloc_pages(0, &fixture->bounce) != 0)
        return TU_UAPI_NO_MEMORY;
    for (u32 object = 0; object < U21_OBJECTS; ++object) {
        u32 permissions = object == U21_CODE ? TU_VM_ACCESS_X :
                          object == U21_ARGS ? TU_VM_ACCESS_R :
                          target_permissions;

        status = tu_bo_create(&fixture->owner, fixture->context,
                              1ULL << TU_VM_PAGE_SHIFT,
                              &fixture->bo[object]);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  address[object],
                                  1ULL << TU_VM_PAGE_SHIFT,
                                  &fixture->va[object]);
        if (status != TU_UAPI_OK || fixture->va[object] != address[object])
            return status == TU_UAPI_OK ? TU_UAPI_EXECUTION : status;
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[object], fixture->bo[object],
                               0, 1ULL << TU_VM_PAGE_SHIFT, permissions);
        if (status != TU_UAPI_OK)
            return status;
    }
    if (reason == TU_VM_REASON_MANAGED) {
        status = tu_gpu_vm_managed_set_gpu(&fixture->owner,
                                           fixture->context,
                                           fixture->va[U21_TARGET],
                                           1ULL << TU_VM_PAGE_SHIFT,
                                           false);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}

static int run_fault(u32 card, u32 reason)
{
    TuU33Fixture fixture = {0};
    TuGpuFaultInfo info = {0};
    const u32 code_bytes = (u32)(tu_gpu_managed_fault_end -
                                 tu_gpu_managed_fault_start);
    u32 argument;
    u64 completed_before;
    u64 seqno = 0;
    TuRing *ring;
    int status;
    int result = -1;

    status = setup(&fixture, card, reason);
    if (status != TU_UAPI_OK) {
        fail("setup", card, reason, status);
        goto done;
    }
    ring = tu_bo_device_ring(card);
    if (!ring || !code_bytes || code_bytes > TU_DMA_PAGE_BYTES ||
        (code_bytes & 3U)) {
        fail("code", card, reason, -1);
        goto done;
    }
    argument = (u32)fixture.va[U21_TARGET];
    if (copy_to_bo(&fixture, U21_CODE,
                   tu_gpu_managed_fault_start, code_bytes) != TU_UAPI_OK ||
        copy_to_bo(&fixture, U21_ARGS, &argument,
                   sizeof(argument)) != TU_UAPI_OK) {
        fail("upload", card, reason, -1);
        goto done;
    }
    if (tu_gpu_vm_fault_query(&fixture.owner, fixture.context, &info) !=
        TU_UAPI_NOT_READY) {
        fail("premature-record", card, reason, -1);
        goto done;
    }
    completed_before = tu_unit_read64(ring,
                                      GPGPU_REG_COMPLETED_SEQ_LO,
                                      GPGPU_REG_COMPLETED_SEQ_HI);
    status = tu_gpu_vm_submit(&fixture.owner, fixture.context,
                              fixture.va[U21_CODE],
                              fixture.va[U21_ARGS], 1U, 32U, 0U, &seqno);
    if (status != TU_UAPI_OK) {
        fail("submit", card, reason, status);
        goto done;
    }
#if TU_HAS_UNIT_22
    if (reason == TU_VM_REASON_MANAGED) {
        volatile u32 *regs = (volatile u32 *)ring->card->bar[0].addr;
        u32 token = 0;

        for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
            if (regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] == TU_VM_WAITING) {
                token = regs[TU_REG_VM_WAIT_TOKEN / sizeof(u32)];
                break;
            }
        }
        if (!token ||
            regs[TU_REG_VM_WAIT_GENERATION / sizeof(u32)] !=
                ring->generation ||
            regs[TU_REG_VM_WAIT_SEQ_LO / sizeof(u32)] != (u32)seqno ||
            regs[TU_REG_VM_WAIT_CONTEXT / sizeof(u32)] !=
                (u32)(fixture.context & 0xffU) - 1U ||
            regs[TU_REG_VM_WAIT_VA / sizeof(u32)] !=
                (u32)fixture.va[U21_TARGET] ||
            regs[TU_REG_VM_WAIT_ACCESS / sizeof(u32)] != TU_VM_ACCESS_R ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] ||
            tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                           GPGPU_REG_COMPLETED_SEQ_HI) != completed_before) {
            fail("managed-wait", card, reason, -1);
            goto done;
        }
        regs[TU_REG_VM_WAIT_ABORT / sizeof(u32)] = token + 1U;
        if (regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] != TU_VM_WAITING) {
            fail("wrong-token-abort", card, reason, -1);
            goto done;
        }
        regs[TU_REG_VM_WAIT_ABORT / sizeof(u32)] = token;
    }
#endif
    if (tu_ring_wait(ring, seqno) == 0) {
        fail("unexpected-success", card, reason, -1);
        goto done;
    }
    status = tu_gpu_vm_fault_query(&fixture.owner, fixture.context, &info);
    if (status != TU_UAPI_OK || info.seqno != seqno ||
        info.completed_seqno != completed_before ||
        info.address != (u32)fixture.va[U21_TARGET] ||
        info.access != TU_VM_ACCESS_R || info.reason != reason ||
        info.error != (GPGPU_ERR_KERNEL_FAULT |
                       GPGPU_ERR_PAGE_FAULT) ||
        info.reset_generation != ring->generation) {
        fail("fault-record", card, reason, status);
        goto done;
    }
    if (tu_gpu_vm_fault_query(&fixture.foreign, fixture.context, &info) !=
        TU_UAPI_STALE) {
        fail("foreign-context", card, reason, -1);
        goto done;
    }
    result = 0;

done:
    ring = tu_bo_device_ring(card);
    if (ring && tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                             TU_RING_ENTRIES) != 0)
        result = -1;
    if (cleanup(&fixture) != 0)
        result = -1;
    return result;
}

int tu_test_unit21(void)
{
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (run_fault(card, TU_VM_REASON_PERMISSION) != 0 ||
            run_fault(card, TU_VM_REASON_MANAGED) != 0)
            return -1;
    }
    return 0;
}
