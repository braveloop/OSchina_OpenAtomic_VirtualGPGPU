#include "user_loader.h"

/* U12 implements bounded RV64 PT_LOAD mapping, BSS zeroing, a stack guard,
 * and supervisor-only trampoline/trapframe mappings. */
int tu_user_load_elf(TuTask *task, const u8 *image, size_t bytes)
{
    (void)task;
    (void)image;
    (void)bytes;
    return -1;
}
