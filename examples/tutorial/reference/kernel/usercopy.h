#ifndef RVOS_TUTORIAL_USERCOPY_H
#define RVOS_TUTORIAL_USERCOPY_H

#include <rvos/os.h>

/* The caller supplies the current Task's page table, never a user-provided
 * owner or page-table token. A whole range is validated before any copyout. */
int tu_user_access(PageTable *table, u64 address, size_t bytes, u8 flags);
int tu_copy_from_user(PageTable *table, void *destination,
                      u64 source, size_t bytes);
int tu_copy_to_user(PageTable *table, u64 destination,
                    const void *source, size_t bytes);
#if TU_HAS_UNIT_33
int tu_user_resolve_page(PageTable *table, u64 address, u8 flags,
                         u64 *physical_page);
#endif

#endif
