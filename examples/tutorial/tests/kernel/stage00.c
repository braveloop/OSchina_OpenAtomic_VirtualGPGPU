#include "tu_contract.h"

int tu_test_stage00(u64 hart, u64 next_arg1)
{
    if (tu_boot_check(hart, next_arg1) != 0 ||
        tu_boot_check(1, next_arg1) == 0 ||
        tu_boot_check(hart, TU_BOOT_NEXT_ARG1 + 1U) == 0)
        return -1;
    tu_puts("TU S00 CHECK boot args, bare satp, rejection paths\n");
    return 0;
}
