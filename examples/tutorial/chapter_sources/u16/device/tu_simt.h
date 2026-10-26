#ifndef TU_SIMT_H
#define TU_SIMT_H

#include <stdbool.h>
#include <stdint.h>
#include "../../../shared/gpgpu_abi.h"
#include "tu_vm.h"

typedef struct TuSimtStats {
    uint32_t splits;
    uint32_t full_mask_after_split;
    uint32_t issues;
    uint32_t load_completions;
    uint32_t scoreboard_waits;
    uint32_t other_warp_progress;
    uint32_t model_cycles;
    uint32_t fp_flags;
} TuSimtStats;

/* U06 uses a uniform PC, U07 groups lanes by PC, and U08 schedules up to
 * four independent warps with CTA-local shared state. Stores before a fault
 * may be visible, but a failed dispatch has no success fence. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats,
                     uint32_t cta_id, const uint32_t *work_generation,
                     uint32_t expected_generation, bool *cancelled_inside,
                     TuVmRun *vm);

#endif
