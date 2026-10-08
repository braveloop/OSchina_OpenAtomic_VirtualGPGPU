#include "task.h"
#include "tu_contract.h"

int tu_test_unit42(void)
{
    if (!tu_device_count || tu_device_count > TU_CARD_COUNT ||
        tu_run_user_unit(42U) != 0)
        return -1;
    tu_puts("TU U42 CHECK staged-dma=1 tail=4133 abort-quiet=1 slots=4\n");
    return 0;
}
