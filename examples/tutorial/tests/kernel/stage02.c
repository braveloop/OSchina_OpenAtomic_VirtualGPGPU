#include "tu_contract.h"
#include <rvos/os.h>

extern PageTable kernel_pagetable;

static TuVram tu_test_allocator;

static int tu_check_supervisor_mapping(u64 address)
{
    PageTableEntry *pte = find_pte(&kernel_pagetable,
                                  floor_virts(virt_addr_from_size_t(address)));
    return pte && (pte->bits & (PTE_V | PTE_R | PTE_W)) ==
                          (PTE_V | PTE_R | PTE_W) &&
           !(pte->bits & PTE_U) ? 0 : -1;
}

int tu_test_stage02(void)
{
    u64 a = ~0ULL, b = ~0ULL, reused = ~0ULL;
    u64 large = ~0ULL, tail = ~0ULL;

    if (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT)
        return -1;
    frame_alloctor_init();
    kvminit();
    if (tu_mmio_map(tu_devices, tu_device_count) != 0)
        return -1;
    for (u32 i = 0; i < tu_device_count; ++i) {
        if (tu_check_supervisor_mapping(tu_devices[i].bar[0].addr) != 0 ||
            tu_check_supervisor_mapping(tu_devices[i].bar[2].addr) != 0 ||
            tu_check_supervisor_mapping(tu_devices[i].bar[4].addr) != 0)
            return -1;
    }
    kvminithart();

    if (tu_test_device_stage02() != 0)
        return -1;

    if (tu_vram_init(&tu_test_allocator, TU_VRAM_SIZE) != 0 ||
        tu_vram_alloc(&tu_test_allocator, 4096, 4096, &a) != 0 ||
        tu_vram_alloc(&tu_test_allocator, 8192, 4096, &b) != 0 ||
        a != 0 || b != 4096 ||
        tu_vram_free(&tu_test_allocator, a, 8192) == 0 ||
        tu_vram_free(&tu_test_allocator, a, 4096) != 0 ||
        tu_vram_alloc(&tu_test_allocator, 4096, 4096, &reused) != 0 ||
        reused != a ||
        tu_vram_free(&tu_test_allocator, reused, 4096) != 0 ||
        tu_vram_free(&tu_test_allocator, reused, 4096) == 0 ||
        tu_vram_free(&tu_test_allocator, b, 8192) != 0 ||
        tu_vram_alloc(&tu_test_allocator, TU_VRAM_SIZE - 4096,
                      4096, &large) != 0 ||
        tu_vram_alloc(&tu_test_allocator, 4096, 4096, &tail) != 0 ||
        large != 0 || tail != TU_VRAM_SIZE - 4096 ||
        tu_vram_alloc(&tu_test_allocator, 4096, 4096, &a) == 0 ||
        tu_vram_free(&tu_test_allocator, tail, 4096) != 0 ||
        tu_vram_free(&tu_test_allocator, large,
                     TU_VRAM_SIZE - 4096) != 0 ||
        tu_test_allocator.free_count != 1 ||
        tu_test_allocator.free_extents[0].size != TU_VRAM_SIZE)
        return -1;

    tu_puts("TU S02 CHECK cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" MMIO mappings and VRAM reuse\n");
    return 0;
}
