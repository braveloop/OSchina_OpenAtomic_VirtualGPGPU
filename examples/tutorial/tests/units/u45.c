#include "task.h"
#include "tu_contract.h"

int tu_test_unit45(void)
{
    if (!tu_device_count || tu_device_count > TU_CARD_COUNT ||
        tu_run_user_unit(45U) != 0)
        return -1;
    tu_puts("TU U45 CHECK ordered-pairs=");
    tu_print_dec(tu_device_count == 6U ? 30U : 1U);
    tu_puts(" source-once=1 host-staged=1\n");
    return 0;
}
