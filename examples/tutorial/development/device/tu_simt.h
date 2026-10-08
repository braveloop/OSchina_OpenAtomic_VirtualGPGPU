#ifndef TU_SIMT_H
#define TU_SIMT_H

#include <stdbool.h>
#include <stdint.h>
#include "../../../shared/gpgpu_abi.h"
#if TU_STAGE >= 17
#include "tu_vm.h"
#endif

/* Implement one public PC and 32 private register files. */
typedef struct TuSimtStats {
    uint32_t splits;
    uint32_t full_mask_after_split;
    uint32_t issues;
} TuSimtStats;

bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats
#if TU_STAGE >= 17
                     , uint32_t cta_id, const uint32_t *work_generation,
                     uint32_t expected_generation, bool *cancelled_inside,
                     TuVmRun *vm
#endif
                     );

#endif
