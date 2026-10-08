#ifndef TU_CYCLE_H
#define TU_CYCLE_H

#include <stdbool.h>
#include <stdint.h>
#include "../../../shared/gpgpu_abi.h"

#define TU_CYCLE_PROBE_CODE 0xb0000U
#define TU_CYCLE_DEFAULT_CAPACITY 4096U

typedef enum TuCycleEvent {
    TU_CYCLE_KERNEL_BEGIN,
    TU_CYCLE_KERNEL_END,
    TU_CYCLE_KERNEL_CANCEL,
    TU_CYCLE_WORKER_BEGIN,
    TU_CYCLE_WORKER_END,
    TU_CYCLE_RESIDENT,
    TU_CYCLE_RETIRE,
    TU_CYCLE_ISSUE,
    TU_CYCLE_LOAD_ISSUE,
    TU_CYCLE_LOAD_COMPLETE,
    TU_CYCLE_SCOREBOARD_WAIT,
    TU_CYCLE_LOAD_FULL_WAIT,
    TU_CYCLE_IDLE,
} TuCycleEvent;

typedef struct TuCycleRecord {
    TuCycleEvent event;
    uint32_t worker, warp, slot, pc, insn, mask;
    uint64_t begin, end, host_ns;
} TuCycleRecord;

typedef struct TuCycleCapture {
    TuCycleRecord *records;
    char *directory;
    uint32_t device_id, reset_generation, context_id;
    uint32_t capacity, count;
    uint64_t dropped, seqno, epoch;
    bool armed, closed, cancelled, flushed;
} TuCycleCapture;

TuCycleCapture *tu_cycle_create(uint32_t device_id);
void tu_cycle_destroy(TuCycleCapture *capture);
void tu_cycle_arm(TuCycleCapture *capture, const GPGPUCommand *command,
                  uint32_t reset_generation);
void tu_cycle_emit(TuCycleCapture *capture, TuCycleEvent event,
                   uint32_t worker, uint32_t warp, uint32_t pc,
                   uint32_t insn, uint32_t mask, uint64_t begin,
                   uint64_t end);
void tu_cycle_close(TuCycleCapture *capture, bool passed, uint64_t cycle);
bool tu_cycle_flush(TuCycleCapture *capture);

#endif
