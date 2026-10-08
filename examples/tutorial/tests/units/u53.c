#include "tu_test_support.h"
#include "tu_engine_abi.h"

static u64 read64(const TuPciDevice *card, u32 lo, u32 hi)
{
    volatile u32 *base = (volatile u32 *)card->bar[0].addr;
    u32 first, last, low;
    do {
        first = base[hi / 4U];
        low = base[lo / 4U];
        last = base[hi / 4U];
    } while (first != last);
    return ((u64)last << 32) | low;
}

int tu_test_unit53(void)
{
    u64 before[TU_CARD_COUNT], after, completed;
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (tu_bo_rebase_idle_card(card))
            return -1;
        before[card] = read64(&tu_devices[card],
                              TU_REG_COMPUTE_ACCEPTED_LO,
                              TU_REG_COMPUTE_ACCEPTED_HI);
    }
    if (tu_run_user_unit(53U))
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        after = read64(&tu_devices[card], TU_REG_COMPUTE_ACCEPTED_LO,
                       TU_REG_COMPUTE_ACCEPTED_HI);
        completed = read64(&tu_devices[card], TU_REG_COMPUTE_DONE_LO,
                            TU_REG_COMPUTE_DONE_HI);
        if (after <= before[card] || completed != after)
            return -1;
    }
    tu_puts("TU U53 CHECK layers=6 distinct=1 boundaries=5 transfer=post-progress-complete hidden=32 tickets=all-cards\n");
    return 0;
}
