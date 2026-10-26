#include "qemu/osdep.h"
#include "tu_simt.h"

bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats
#if TU_STAGE >= 17
                     , uint32_t cta_id, const uint32_t *work_generation,
                     uint32_t expected_generation, bool *cancelled_inside,
                     TuVmRun *vm
#endif
                     )
{
    (void)vram;
    (void)vram_size;
    (void)command;
    (void)stats;
#if TU_STAGE >= 17
    (void)cta_id; (void)work_generation; (void)expected_generation;
    (void)cancelled_inside; (void)vm;
#endif
    /* TODO U47: emit real issue/load/wait/idle records at these transitions;
     * never derive a PC distribution from aggregate counters.
     * TODO S04: decode and execute RV32I/Zicsr per lane with fault bounds.
     * TODO U22: retain per-CTA PC/register/scoreboard/shared/barrier state
     * while only the faulting Warp waits; preflight all active lanes before
     * committing SW/FSW/FLW/LW side effects and replay the original PC. */
    return false;
}
