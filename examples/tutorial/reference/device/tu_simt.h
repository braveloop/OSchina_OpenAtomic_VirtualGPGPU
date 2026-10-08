#ifndef TU_SIMT_H
#define TU_SIMT_H

#include <stdbool.h>
#include <stdint.h>
#include "../../../shared/gpgpu_abi.h"
#if TU_STAGE >= 14
#include "tu_vm.h"
#endif
#if TU_STAGE >= 22
#include "tu_cycle.h"
#endif

typedef struct TuSimtStats {
    uint32_t splits;
    uint32_t full_mask_after_split;
    uint32_t issues;
#if TU_STAGE >= 7
    uint32_t load_completions;
    uint32_t scoreboard_waits;
    uint32_t other_warp_progress;
    uint32_t model_cycles;
#endif
#if TU_STAGE >= 8
    uint32_t fp_flags;
#endif
} TuSimtStats;

/* U04 uses a uniform PC, U05 groups lanes by PC, and U06 schedules up to
 * four independent warps with CTA-local shared state. Stores before a fault
 * may be visible, but a failed dispatch has no success fence. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats
#if TU_STAGE >= 9
                     , uint32_t cta_id, const uint32_t *work_generation,
                     uint32_t expected_generation, bool *cancelled_inside
#endif
#if TU_STAGE >= 14
                     , TuVmRun *vm
#endif
#if TU_STAGE >= 22
                     , TuCycleCapture *cycle, uint32_t worker_id
#endif
                     );

#endif
