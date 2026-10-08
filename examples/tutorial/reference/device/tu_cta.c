#include "qemu/osdep.h"
#include "tu_cta.h"

void tu_cta_init(TuCta *cta, uint32_t shared_size, uint32_t warp_count)
{
    memset(cta, 0, sizeof(*cta));
    cta->shared_size = shared_size;
    cta->warp_count = warp_count;
}

static bool tu_cta_word_valid(const TuCta *cta, uint32_t at)
{
    return !(at & 3U) && cta->shared_size >= 4U &&
           at <= cta->shared_size - 4U;
}

bool tu_cta_load(const TuCta *cta, uint32_t at, uint32_t *value)
{
    if (!tu_cta_word_valid(cta, at))
        return false;
    *value = (uint32_t)cta->shared[at] |
             ((uint32_t)cta->shared[at + 1U] << 8) |
             ((uint32_t)cta->shared[at + 2U] << 16) |
             ((uint32_t)cta->shared[at + 3U] << 24);
    return true;
}

bool tu_cta_store(TuCta *cta, uint32_t at, uint32_t value)
{
    if (!tu_cta_word_valid(cta, at))
        return false;
    cta->shared[at] = (uint8_t)value;
    cta->shared[at + 1U] = (uint8_t)(value >> 8);
    cta->shared[at + 2U] = (uint8_t)(value >> 16);
    cta->shared[at + 3U] = (uint8_t)(value >> 24);
    return true;
}

bool tu_cta_arrive(TuCta *cta, uint32_t pc, uint32_t warp,
                   uint32_t issue_mask)
{
    if (warp >= cta->warp_count || !issue_mask ||
        (cta->arrived[warp] & issue_mask))
        return false;
    if (cta->barrier_active && cta->barrier_pc != pc)
        return false;
    if (!cta->barrier_active) {
        cta->barrier_active = true;
        cta->barrier_pc = pc;
    }
    cta->arrived[warp] |= issue_mask;
    return true;
}

bool tu_cta_release_if_complete(TuCta *cta)
{
    for (uint32_t warp = 0; warp < cta->warp_count; ++warp) {
        if (cta->arrived[warp] != UINT32_MAX)
            return false;
    }
    for (uint32_t warp = 0; warp < cta->warp_count; ++warp)
        cta->arrived[warp] = 0;
    cta->barrier_active = false;
    cta->generation++;
    return true;
}

bool tu_cta_has_waiters(const TuCta *cta)
{
    for (uint32_t warp = 0; warp < cta->warp_count; ++warp) {
        if (cta->arrived[warp])
            return true;
    }
    return false;
}
