#ifndef TU_SCOREBOARD_H
#define TU_SCOREBOARD_H

#include <stdbool.h>
#include <stdint.h>

#define TU_SCOREBOARD_LANES 32U
#define TU_SCOREBOARD_REGS 32U
#define TU_LOAD_LATENCY 16U

typedef struct TuPendingLoad {
    bool valid;
    uint32_t mask;
    uint32_t rd;
    uint32_t ready_cycle;
    uint32_t values[TU_SCOREBOARD_LANES];
} TuPendingLoad;

typedef struct TuInstructionUse {
    bool reads_rs1;
    bool reads_rs2;
    bool writes_rd;
    bool starts_load;
    bool drains_load;
    uint32_t rs1;
    uint32_t rs2;
    uint32_t rd;
} TuInstructionUse;

typedef enum TuScoreboardBlock {
    TU_SCOREBOARD_READY,
    TU_SCOREBOARD_DEPENDENCY,
    TU_SCOREBOARD_CAPACITY,
    TU_SCOREBOARD_DRAIN,
} TuScoreboardBlock;

TuScoreboardBlock tu_scoreboard_block(const TuPendingLoad *pending,
                                     uint32_t issue_mask,
                                     const TuInstructionUse *use);
bool tu_scoreboard_complete(TuPendingLoad *pending,
                            uint32_t regs[TU_SCOREBOARD_LANES]
                                         [TU_SCOREBOARD_REGS],
                            uint32_t cycle, uint32_t *responses);
void tu_scoreboard_issue(TuPendingLoad *pending, uint32_t issue_mask,
                         uint32_t rd, const uint32_t values[TU_SCOREBOARD_LANES],
                         uint32_t cycle);

#endif
