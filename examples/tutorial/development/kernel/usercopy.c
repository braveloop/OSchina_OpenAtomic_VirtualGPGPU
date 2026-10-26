#include "usercopy.h"

#if TU_UNIT >= 33
int tu_user_resolve_page(PageTable *table, u64 address, u8 flags,
                         u64 *physical_page)
{
    (void)table; (void)address; (void)flags; (void)physical_page;
    return -1;
}
#endif

/* U12 must replace these with whole-range PTE_U permission checks and
 * physical-page copies owned by the current Task. */
int tu_user_access(PageTable *table, u64 address, size_t bytes, u8 flags)
{
    (void)table;
    (void)address;
    (void)bytes;
    (void)flags;
    return -1;
}

int tu_copy_from_user(PageTable *table, void *destination,
                      u64 source, size_t bytes)
{
    (void)table;
    (void)destination;
    (void)source;
    (void)bytes;
    return -1;
}

int tu_copy_to_user(PageTable *table, u64 destination,
                    const void *source, size_t bytes)
{
    (void)table;
    (void)destination;
    (void)source;
    (void)bytes;
    return -1;
}
