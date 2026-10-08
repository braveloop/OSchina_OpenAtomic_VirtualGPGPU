#include "tu_contract.h"

/* Provided in S00: the development profile has a usable CPU/SBI boot path. */
int tu_boot_check(u64 hart, u64 next_arg1)
{
    unsigned long satp;

    asm volatile("csrr %0, satp" : "=r"(satp));
    if (hart != 0 || next_arg1 != TU_BOOT_NEXT_ARG1 || satp != 0)
        return -1;
    tu_puts("TU BOOT SBI hart=");
    tu_print_dec(hart);
    tu_puts(" next_arg1=");
    tu_print_hex(next_arg1);
    tu_puts(" satp=");
    tu_print_hex(satp);
    tu_puts("\n");
    return 0;
}
