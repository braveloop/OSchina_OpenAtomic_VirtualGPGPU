#ifndef TU_CTA_H
#define TU_CTA_H

#include <stdbool.h>
#include <stdint.h>

#define TU_CTA_MAX_WARPS 4U
#define TU_CTA_SHARED_BYTES 4096U

/* Per-dispatch CTA state: no shared backing is global to the PCI device. */
typedef struct TuCta {
    uint8_t shared[TU_CTA_SHARED_BYTES];
    uint32_t shared_size;
    uint32_t warp_count;
    uint32_t arrived[TU_CTA_MAX_WARPS];
    uint32_t generation;
    uint32_t barrier_pc;
    bool barrier_active;
} TuCta;

void tu_cta_init(TuCta *cta, uint32_t shared_size, uint32_t warp_count);
bool tu_cta_load(const TuCta *cta, uint32_t at, uint32_t *value);
bool tu_cta_store(TuCta *cta, uint32_t at, uint32_t value);
bool tu_cta_arrive(TuCta *cta, uint32_t pc, uint32_t warp,
                   uint32_t issue_mask);
bool tu_cta_release_if_complete(TuCta *cta);
bool tu_cta_has_waiters(const TuCta *cta);

#endif
