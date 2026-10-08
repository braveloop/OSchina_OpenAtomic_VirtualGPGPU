#include "qemu/osdep.h"
#include "tu_scoreboard.h"

TuScoreboardBlock tu_scoreboard_block(const TuPendingLoad *pending,
                                     uint32_t issue_mask,
                                     const TuInstructionUse *use)
{
    if (!pending->valid)
        return TU_SCOREBOARD_READY;
    if ((pending->mask & issue_mask) && pending->rd &&
        ((use->reads_rs1 && use->rs1 == pending->rd) ||
         (use->reads_rs2 && use->rs2 == pending->rd) ||
         (use->writes_rd && use->rd == pending->rd)))
        return TU_SCOREBOARD_DEPENDENCY;
    if (use->starts_load)
        return TU_SCOREBOARD_CAPACITY;
    if (use->drains_load)
        return TU_SCOREBOARD_DRAIN;
    return TU_SCOREBOARD_READY;
}

bool tu_scoreboard_complete(TuPendingLoad *pending,
                            uint32_t regs[TU_SCOREBOARD_LANES]
                                         [TU_SCOREBOARD_REGS],
                            uint32_t cycle, uint32_t *responses)
{
    if (!pending->valid || pending->ready_cycle > cycle)
        return false;
    for (uint32_t lane = 0; lane < TU_SCOREBOARD_LANES; ++lane) {
        if (!(pending->mask & (1U << lane)))
            continue;
        if (pending->rd)
            regs[lane][pending->rd] = pending->values[lane];
        ++*responses;
    }
    pending->valid = false;
    return true;
}

void tu_scoreboard_issue(TuPendingLoad *pending, uint32_t issue_mask,
                         uint32_t rd, const uint32_t values[TU_SCOREBOARD_LANES],
                         uint32_t cycle)
{
    pending->valid = true;
    pending->mask = issue_mask;
    pending->rd = rd;
    pending->ready_cycle = cycle + TU_LOAD_LATENCY;
    memcpy(pending->values, values, sizeof(pending->values));
}
