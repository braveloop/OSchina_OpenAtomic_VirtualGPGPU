#include "tu_contract.h"
#include "user_loader.h"
#include "task.h"
#include "usercopy.h"

extern u8 tu_user_u12_start[];
extern u8 tu_user_u12_end[];

static int tu_check_copyout_preflight(void)
{
    static TuTask fixture;
    u8 payload[40];
    u64 root, writable, read_only;
    int result = -1;

    memset(&fixture, 0, sizeof(fixture));
    memset(payload, 0x29, sizeof(payload));
    if (tu_task_allocate_page(&fixture, TU_PAGE_TABLE, &root) != 0)
        goto done;
    fixture.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&fixture, TU_PAGE_USER, &writable) != 0 ||
        tu_task_allocate_page(&fixture, TU_PAGE_USER, &read_only) != 0 ||
        tu_task_map_page(&fixture, 0x400000U, writable,
                         PTE_U | PTE_R | PTE_W) != 0 ||
        tu_task_map_page(&fixture, 0x401000U, read_only,
                         PTE_U | PTE_R) != 0)
        goto done;
    memset((void *)(writable + PAGE_SIZE - 24U), 0xa5, 24U);
    if (tu_copy_to_user(&fixture.user_table, 0x401000U - 24U,
                        payload, sizeof(payload)) == 0)
        goto done;
    for (u32 index = 0; index < 24U; ++index) {
        if (((u8 *)writable)[PAGE_SIZE - 24U + index] != 0xa5U)
            goto done;
    }
    result = 0;
done:
    tu_task_release(&fixture);
    return result;
}

int tu_test_unit12(void)
{
    static TuTask rejected;
    _Alignas(8) u8 header_bytes[520U];
    elf64_ehdr_t *header = (elf64_ehdr_t *)header_bytes;

    if (tu_user_u12_end - tu_user_u12_start < 512U)
        return -1;
    memcpy(header_bytes + 1U, tu_user_u12_start, 512U);
    if (tu_user_load_elf(&rejected, header_bytes + 1U,
                         512U) == 0)
        return -1;
    memcpy(header_bytes, tu_user_u12_start, 512U);
    header->e_phoff = 1U;
    if (tu_user_load_elf(&rejected, header_bytes, 512U) == 0)
        return -1;
    if (tu_check_copyout_preflight() != 0)
        return -1;
    if (tu_run_user_unit(12U) != 0)
        return -1;
    tu_puts("TU U12 CHECK two U-mode Tasks, yield, ELF and query\n");
    return 0;
}
