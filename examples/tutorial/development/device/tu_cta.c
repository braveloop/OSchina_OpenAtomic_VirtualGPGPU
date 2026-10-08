#include "qemu/osdep.h"
#include "tu_cta.h"

void tu_cta_init(TuCta *cta, uint32_t shared_size, uint32_t warp_count)
{
    (void)cta;
    (void)shared_size;
    (void)warp_count;
    /* TODO U06: create a fresh CTA-local shared allocation and barrier state. */
}

bool tu_cta_load(const TuCta *cta, uint32_t at, uint32_t *value)
{
    (void)cta;
    (void)at;
    (void)value;
    /* TODO U06: validate a word address in this CTA's shared allocation. */
    return false;
}

bool tu_cta_store(TuCta *cta, uint32_t at, uint32_t value)
{
    (void)cta;
    (void)at;
    (void)value;
    return false;
}

bool tu_cta_arrive(TuCta *cta, uint32_t pc, uint32_t warp,
                   uint32_t issue_mask)
{
    (void)cta;
    (void)pc;
    (void)warp;
    (void)issue_mask;
    /* TODO U06: require original participants and one barrier site per generation. */
    return false;
}

bool tu_cta_release_if_complete(TuCta *cta)
{
    (void)cta;
    return false;
}

bool tu_cta_has_waiters(const TuCta *cta)
{
    (void)cta;
    return false;
}
