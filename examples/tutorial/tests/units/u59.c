#include "tu_contract.h"
#include "bo.h"

int tu_test_unit59(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card))
            return -1;
    if (tu_run_user_unit(59U))
        return -1;
    tu_puts("TU U59 PRIVATE CHECK inputs=2 logits=8 tokens=2 recovery=reopen cards=");
    tu_print_dec(tu_device_count);
    tu_puts("\n");
    return 0;
}
