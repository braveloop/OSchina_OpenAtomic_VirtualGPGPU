#include "tu_contract.h"

/* TODO S02: implement aligned first-fit allocation, exact-owner free and
 * coalescing of freed VRAM extents.  These failures are intentional. */
int tu_vram_init(TuVram *vram, u64 capacity)
{
    (void)vram;
    (void)capacity;
    tu_puts("TU TODO S02 VRAM allocator initialization\n");
    return -1;
}

int tu_vram_alloc(TuVram *vram, u64 size, u64 alignment, u64 *offset)
{
    (void)vram;
    (void)size;
    (void)alignment;
    (void)offset;
    return -1;
}

int tu_vram_free(TuVram *vram, u64 offset, u64 size)
{
    (void)vram;
    (void)offset;
    (void)size;
    return -1;
}
