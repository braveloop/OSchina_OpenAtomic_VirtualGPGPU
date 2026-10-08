#include "context.h"
#include "managed.h"
#include "task.h"
#include "tu_contract.h"

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U31 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card=");
    tu_print_dec(card);
    tu_puts(" status=");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int run_card(u32 card)
{
    TuTask owner = {0};
    TuTask foreign = {0};
    TuManagedInfo info = {0};
    u64 root = 0;
    u64 context = 0;
    u64 handle = 0;
    u64 address = 0;
    u64 cpu_physical = 0;
    u64 gpu_physical = 0;
    bool contiguous = false;
    bool gpu_valid = true;
    bool managed_invalid = false;
    int status;

    owner.slot = 0U;
    owner.generation = 0x3100U + card;
    foreign.slot = 1U;
    foreign.generation = 0x31f0U + card;
    if (tu_task_allocate_page(&owner, TU_PAGE_TABLE, &root) != 0)
        return fail("root", card, -1);
    owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    status = tu_context_create(&owner, card, &context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    if (tu_managed_alloc(&owner, context, 0, &handle, &address) !=
            TU_UAPI_INVALID ||
        tu_managed_alloc(&owner, context,
                         TU_MANAGED_BLOCK_BYTES + 1U,
                         &handle, &address) != TU_UAPI_INVALID)
        return fail("size-guard", card, -1);
    status = tu_managed_alloc(&owner, context, 4097U, &handle, &address);
    if (status != TU_UAPI_OK)
        return fail("allocate", card, status);
    if (address < TU_MANAGED_VA_START ||
        address + TU_MANAGED_BLOCK_BYTES > TU_MANAGED_VA_END ||
        (address & (TU_MANAGED_BLOCK_BYTES - 1U)))
        return fail("managed-va", card, -1);
    status = tu_managed_query(&owner, handle, &info);
    if (status != TU_UAPI_OK || info.handle != handle ||
        info.address != address ||
        info.bytes != TU_MANAGED_BLOCK_BYTES || info.device != card ||
        info.residency != TU_MANAGED_CPU_RESIDENT)
        return fail("query", card, status);
    status = PageTable_user_range(&owner.user_table, address,
                                  TU_MANAGED_BLOCK_BYTES,
                                  PTE_R | PTE_W, &cpu_physical,
                                  &contiguous);
    if (status != 0 || !contiguous || cpu_physical != info.ram_physical)
        return fail("cpu-map", card, status);
    status = tu_gpu_vm_managed_state(&owner, context, address,
                                     TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                     &managed_invalid, &gpu_physical);
    if (status != TU_UAPI_OK || gpu_valid || !managed_invalid ||
        gpu_physical != info.vram_physical ||
        gpu_physical == info.ram_physical)
        return fail("gpu-marker", card, status);
    if (tu_managed_query(&foreign, handle, &info) != TU_UAPI_STALE)
        return fail("foreign-owner", card, -1);
    ((volatile u32 *)cpu_physical)[0] = 0x31000000U | card;
    ((volatile u32 *)(cpu_physical + TU_MANAGED_BLOCK_BYTES - 4U))[0] =
        0x31ff0000U | card;
    if (((volatile u32 *)cpu_physical)[0] != (0x31000000U | card) ||
        ((volatile u32 *)(cpu_physical +
                          TU_MANAGED_BLOCK_BYTES - 4U))[0] !=
            (0x31ff0000U | card))
        return fail("cpu-boundaries", card, -1);
    status = tu_managed_free(&owner, handle);
    if (status != TU_UAPI_OK)
        return fail("free", card, status);
    if (tu_managed_query(&owner, handle, &info) != TU_UAPI_STALE ||
        PageTable_user_range(&owner.user_table, address, 1U, PTE_R,
                             &cpu_physical, &contiguous) == 0)
        return fail("stale-after-free", card, -1);
    status = tu_context_destroy(&owner, context);
    if (status != TU_UAPI_OK)
        return fail("context-destroy", card, status);
    tu_task_release(&owner);
    return 0;
}

int tu_test_unit31(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (run_card(card))
            return -1;
    return 0;
}
