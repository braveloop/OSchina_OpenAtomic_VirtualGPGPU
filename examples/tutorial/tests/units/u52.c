#include "tu_test_support.h"

int tu_test_unit52(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card))
            return -1;
    if (tu_run_user_unit(52U))
        return -1;
    tu_puts("TU U52 CHECK prompts=2 prefill=2 decode=2 eos=natural budget=1 capacity=8 argmax=gpu\n");
    return 0;
}
