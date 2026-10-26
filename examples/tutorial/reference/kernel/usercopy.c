#include "usercopy.h"

static int tu_user_page(PageTable *table, u64 address, u8 flags,
                        u64 *physical_page)
{
    PageTableEntry *entry = find_pte(
        table, floor_virts(virt_addr_from_size_t(address)));
    u64 required = PTE_V | PTE_U | flags;
    u64 physical;

    if (!entry || (entry->bits & required) != required ||
        !(entry->bits & (PTE_R | PTE_X)) ||
        ((entry->bits & PTE_W) && !(entry->bits & PTE_R)))
        return -1;
    physical = (entry->bits >> 10) << PAGE_SIZE_BITS;
    if (physical < KERNBASE || physical > PHYSTOP - PAGE_SIZE)
        return -1;
    *physical_page = physical;
    return 0;
}

#if TU_HAS_UNIT_33
int tu_user_resolve_page(PageTable *table, u64 address, u8 flags,
                         u64 *physical_page)
{
    if (!table || !physical_page || address >= MAXVA ||
        (flags & ~(PTE_R | PTE_W)))
        return -1;
    return tu_user_page(table, address, flags, physical_page);
}
#endif

int tu_user_access(PageTable *table, u64 address, size_t bytes, u8 flags)
{
    u64 end, unused;

    if (!table || (flags & ~(PTE_R | PTE_W)) || address >= MAXVA ||
        bytes > MAXVA - address)
        return -1;
    end = address + bytes;
    for (u64 page = PGROUNDDOWN(address); page < end;
         page += PAGE_SIZE) {
        if (tu_user_page(table, page, flags, &unused) != 0)
            return -1;
    }
    return 0;
}

/* User mappings stay owned by the selected Task for the whole syscall. */
static int tu_copy_validated(PageTable *table, void *kernel_buffer,
                             u64 user_address, size_t bytes, bool to_user)
{
    u8 *kernel_bytes = kernel_buffer;

    while (bytes) {
        u64 physical_page;
        size_t offset = user_address & (PAGE_SIZE - 1U);
        size_t chunk = PAGE_SIZE - offset;

        /* tu_user_access already validated every page and permission. */
        if (tu_user_page(table, user_address, 0, &physical_page) != 0)
            return -1;
        if (chunk > bytes)
            chunk = bytes;
        if (to_user)
            memcpy((void *)(physical_page + offset), kernel_bytes, chunk);
        else
            memcpy(kernel_bytes, (const void *)(physical_page + offset),
                   chunk);
        user_address += chunk;
        kernel_bytes += chunk;
        bytes -= chunk;
    }
    return 0;
}

int tu_copy_from_user(PageTable *table, void *destination,
                      u64 source, size_t bytes)
{
    if ((!destination && bytes) ||
        tu_user_access(table, source, bytes, PTE_R) != 0)
        return -1;
    return tu_copy_validated(table, destination, source, bytes, false);
}

int tu_copy_to_user(PageTable *table, u64 destination,
                    const void *source, size_t bytes)
{
    if ((!source && bytes) ||
        tu_user_access(table, destination, bytes, PTE_W) != 0)
        return -1;
    return tu_copy_validated(table, (void *)source, destination, bytes,
                             true);
}
