#include "tu_test_support.h"

int tu_test_unit53(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card))
            return -1;
    if (tu_run_user_unit(53U))
        return -1;
    tu_puts("TU U53 CHECK module=1 arena=1 layers=1 positions=2 intermediates=all kv-poison=1 recovery=1\n");
    return 0;
}
