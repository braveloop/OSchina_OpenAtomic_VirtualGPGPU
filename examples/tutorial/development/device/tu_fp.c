#include "qemu/osdep.h"
#include "tu_fp.h"

/* U08 development module: an operation must not produce a fake answer. */
bool tu_fp_binary(uint32_t funct7, uint32_t left, uint32_t right,
                  uint32_t *result, uint32_t *riscv_flags)
{
    (void)funct7;
    (void)left;
    (void)right;
    (void)result;
    (void)riscv_flags;
    return false;
}
