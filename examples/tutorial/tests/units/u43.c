#include "task.h"
#include "tu_contract.h"

int tu_test_unit43(void)
{
    if (!tu_device_count || tu_device_count > TU_CARD_COUNT ||
        tu_run_user_unit(43U) != 0)
        return -1;
    tu_puts("TU U43 CHECK endpoint-context=1 window=1 cards=");
    tu_print_dec(tu_device_count);
    tu_puts("\n");
    return 0;
}
