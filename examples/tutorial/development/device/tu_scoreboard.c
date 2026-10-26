#include "qemu/osdep.h"
#include "tu_scoreboard.h"

TuScoreboardBlock tu_scoreboard_block(const TuPendingLoad *pending,
                                     uint32_t issue_mask,
                                     const TuInstructionUse *use)
{
    (void)pending;
    (void)issue_mask;
    (void)use;
    /* TODO U09: no dependency can be declared ready before implementation. */
    return TU_SCOREBOARD_DEPENDENCY;
}

bool tu_scoreboard_complete(TuPendingLoad *pending,
                            uint32_t regs[TU_SCOREBOARD_LANES]
                                         [TU_SCOREBOARD_REGS],
                            uint32_t cycle, uint32_t *responses)
{
    (void)pending;
    (void)regs;
    (void)cycle;
    (void)responses;
    /* TODO U09: no synthetic response may complete a fixed-program load. */
    return false;
}

void tu_scoreboard_issue(TuPendingLoad *pending, uint32_t issue_mask,
                         uint32_t rd, const uint32_t values[TU_SCOREBOARD_LANES],
                         uint32_t cycle)
{
    (void)issue_mask;
    (void)rd;
    (void)values;
    (void)cycle;
    /* TODO U09: remain visibly unavailable until a real pending issue exists. */
    pending->valid = true;
}
