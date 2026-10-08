#include "context.h"
#include "managed.h"
#include "task.h"
#include "tu_contract.h"

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U32 FAIL phase=");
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
    u64 physical = 0;
    bool contiguous = false;
    bool gpu_valid = false;
    bool managed_invalid = false;
    int status;

    owner.slot = 0U;
    owner.generation = 0x3200U + card;
    foreign.slot = 1U;
    foreign.generation = 0x32f0U + card;
    if (tu_task_allocate_page(&owner, TU_PAGE_TABLE, &root) != 0)
        return fail("root", card, -1);
    owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    status = tu_context_create(&owner, card, &context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    status = tu_managed_alloc(&owner, context, TU_MANAGED_BLOCK_BYTES,
                              &handle, &address);
    if (status != TU_UAPI_OK)
        return fail("allocate", card, status);
    status = tu_managed_query(&owner, handle, &info);
    if (status != TU_UAPI_OK)
        return fail("query-cpu", card, status);

    for (u32 page = 0; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
        volatile u32 *word = (volatile u32 *)(info.ram_physical +
                                              (u64)page * PAGE_SIZE);

        word[0] = 0x32000000U | (card << 16) | page;
        word[(PAGE_SIZE / sizeof(u32)) - 1U] =
            0x32ff0000U | (card << 8) | page;
    }
    status = tu_managed_publish_gpu(&owner, handle);
    if (status != TU_UAPI_OK)
        return fail("publish-gpu", card, status);
    if (PageTable_user_range(&owner.user_table, address, 1U, PTE_R,
                             &physical, &contiguous) == 0)
        return fail("cpu-still-valid", card, -1);
    status = tu_gpu_vm_managed_state(&owner, context, address,
                                     TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                     &managed_invalid, &physical);
    if (status != TU_UAPI_OK || !gpu_valid || managed_invalid ||
        physical != info.vram_physical)
        return fail("gpu-valid", card, status);

    memset((void *)info.ram_physical, 0, TU_MANAGED_BLOCK_BYTES);
    status = tu_managed_cpu_fault(&owner, address + 12345U, false);
    if (status != TU_UAPI_OK)
        return fail("cpu-fault", card, status);
    status = tu_managed_query(&owner, handle, &info);
    if (status != TU_UAPI_OK || info.residency != TU_MANAGED_CPU_RESIDENT)
        return fail("query-restored", card, status);
    status = tu_gpu_vm_managed_state(&owner, context, address,
                                     TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                     &managed_invalid, &physical);
    if (status != TU_UAPI_OK || gpu_valid || !managed_invalid)
        return fail("gpu-revoked", card, status);
    if (PageTable_user_range(&owner.user_table, address,
                             TU_MANAGED_BLOCK_BYTES, PTE_R | PTE_W,
                             &physical, &contiguous) != 0 || !contiguous ||
        physical != info.ram_physical)
        return fail("cpu-remap", card, -1);
    for (u32 page = 0; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
        volatile u32 *word = (volatile u32 *)(info.ram_physical +
                                              (u64)page * PAGE_SIZE);

        if (word[0] != (0x32000000U | (card << 16) | page) ||
            word[(PAGE_SIZE / sizeof(u32)) - 1U] !=
                (0x32ff0000U | (card << 8) | page))
            return fail("d2h-data", card, -1);
    }

    PageTable_unmap_range(&owner.user_table, address,
                          TU_MANAGED_BLOCK_BYTES);
    sfence_vma();
    if (tu_managed_cpu_fault(&owner, address, true) != TU_UAPI_OK ||
        PageTable_user_range(&owner.user_table, address, 1U,
                             PTE_R | PTE_W, &physical,
                             &contiguous) != 0)
        return fail("resident-remap", card, -1);
    if (tu_managed_cpu_fault(&foreign, address, false) != TU_UAPI_INVALID ||
        tu_managed_cpu_fault(&owner,
                             address + TU_MANAGED_BLOCK_BYTES,
                             false) != TU_UAPI_INVALID)
        return fail("fault-ownership", card, -1);

    status = tu_managed_free(&owner, handle);
    if (status != TU_UAPI_OK)
        return fail("free", card, status);
    status = tu_context_destroy(&owner, context);
    if (status != TU_UAPI_OK)
        return fail("context-destroy", card, status);
    tu_task_release(&owner);
    return 0;
}

int tu_test_unit32(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (run_card(card))
            return -1;
    return 0;
}
