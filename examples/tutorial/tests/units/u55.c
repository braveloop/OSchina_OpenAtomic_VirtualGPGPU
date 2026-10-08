#include "tu_test_support.h"
#include "tu_device_abi.h"
#include "bo.h"

static u32 counter(u32 card, u32 offset)
{
    volatile u32 *base = (volatile u32 *)tu_devices[card].bar[0].addr;
    return base[offset / 4U];
}

int tu_test_unit55(void)
{
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (counter(card, TU_REG_FAST_CACHE_SELFTEST) !=
            TU_FAST_CACHE_SELFTEST_ALL)
            return -1;
        u32 hits = counter(card, TU_REG_FAST_CACHE_HITS);
        u32 misses = counter(card, TU_REG_FAST_CACHE_MISSES);
        u32 invalidations = counter(card, TU_REG_FAST_CACHE_INVALIDATIONS);
        u32 entries = counter(card, TU_REG_FAST_CACHE_ENTRIES);

        /* U54's two identical queued GEMVs use one held VM map.  Its
         * teardown then invalidates only this context's cached spans. */
        if (!hits || !misses || !invalidations || entries) {
            tu_puts("TU U55 CACHE FAIL card="); tu_print_dec(card);
            tu_puts(" hit/miss/invalidate/entry="); tu_print_dec(hits);
            tu_puts("/"); tu_print_dec(misses);
            tu_puts("/"); tu_print_dec(invalidations);
            tu_puts("/"); tu_print_dec(entries); tu_puts("\n");
            return -1;
        }
        if (tu_ring_init(tu_bo_device_ring(card), &tu_devices[card],
                         TU_RING_OFFSET, TU_RING_ENTRIES) != 0 ||
            counter(card, TU_REG_FAST_CACHE_HITS) ||
            counter(card, TU_REG_FAST_CACHE_MISSES) ||
            counter(card, TU_REG_FAST_CACHE_INVALIDATIONS) ||
            counter(card, TU_REG_FAST_CACHE_ENTRIES))
            return -1;
    }
    if (tu_run_user_unit(54U))
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card)
        if (!counter(card, TU_REG_FAST_CACHE_HITS) ||
            !counter(card, TU_REG_FAST_CACHE_MISSES) ||
            counter(card, TU_REG_FAST_CACHE_ENTRIES))
            return -1;
    tu_puts("TU U55 CHECK cache=per-worker hit-miss=observed invalidation=observed reset=clear replay=pass\n");
    return 0;
}
