#ifndef HW_GPGPU_TRACE_H
#define HW_GPGPU_TRACE_H

#include "qemu/notify.h"
#include "../../../userspace/include/abi/gpgpu_trace.h"

#define GPGPU_TRACE_SIDEBAND_ENTRIES 4096U
#define GPGPU_TRACE_SIDEBAND_STRIDE 64U
#define GPGPU_CYCLE_WORKERS 8U
#define GPGPU_CYCLE_BUFFERS (GPGPU_CYCLE_WORKERS + 1U)

typedef enum GPGPUCycleEvent {
    GPGPU_CYCLE_KERNEL_BEGIN,
    GPGPU_CYCLE_KERNEL_END,
    GPGPU_CYCLE_KERNEL_CANCEL,
    GPGPU_CYCLE_WORKER_BEGIN,
    GPGPU_CYCLE_WORKER_END,
    GPGPU_CYCLE_RESIDENT,
    GPGPU_CYCLE_RETIRE,
    GPGPU_CYCLE_ISSUE,
    GPGPU_CYCLE_LOAD_ISSUE,
    GPGPU_CYCLE_LOAD_COMPLETE,
    GPGPU_CYCLE_SCOREBOARD_WAIT,
    GPGPU_CYCLE_LOAD_FULL_WAIT,
    GPGPU_CYCLE_IDLE,
    GPGPU_CYCLE_FAULT_WAIT,
    GPGPU_CYCLE_FAULT_RESUME,
    GPGPU_CYCLE_FAULT_RETRY,
    GPGPU_CYCLE_FAULT_ABORT,
    GPGPU_CYCLE_EVENT_COUNT,
} GPGPUCycleEvent;

/* Host-only v2 records never cross the Linux/QEMU mailbox ABI. */
typedef struct GPGPUCycleRecord {
    uint64_t dispatch_id, work_id, seqno, kernel_epoch;
    uint64_t slot_generation, cycle_begin, cycle_end, host_ns;
    uint32_t device_id, reset_generation, context_id, node_index;
    uint32_t worker_id, warp_id, slot_id, pc, insn, lane_mask;
    uint16_t event;
} GPGPUCycleRecord;

typedef struct GPGPUCycleWorkerBuffer {
    GPGPUCycleRecord *records;
    uint64_t count, capacity, dropped;
    GPGPUCycleRecord identity;
} GPGPUCycleWorkerBuffer;

typedef struct GPGPUTraceState {
    bool enabled;
    bool error;
    bool flushed;
    bool cycle_enabled;
    bool cycle_device_filter, cycle_context_filter, cycle_dispatch_filter;
    bool cycle_worker_filter;
    uint64_t cycle_device, cycle_context, cycle_dispatch, cycle_worker;
    uint32_t device_id;
    uint64_t mailbox_gpa;
    uint64_t count;
    uint64_t capacity;
    uint64_t dropped;
    uint64_t errors;
    GPGPUTraceRecord *records;
    GPGPUTraceRecord outer[GPGPU_TRACE_SIDEBAND_ENTRIES];
    GPGPUTraceRecord sideband[GPGPU_TRACE_SIDEBAND_ENTRIES];
    GPGPUCycleWorkerBuffer cycle[GPGPU_CYCLE_BUFFERS];
    Notifier exit_notifier;
} GPGPUTraceState;

struct GPGPUState;

void gpgpu_trace_init(struct GPGPUState *s);
void gpgpu_trace_cleanup(struct GPGPUState *s);
void gpgpu_trace_reset(struct GPGPUState *s);
void gpgpu_trace_mailbox_commit(struct GPGPUState *s, uint32_t commit);
void gpgpu_trace_emit_command(struct GPGPUState *s, uint16_t stage,
                              const GPGPUCommand *command, int32_t status,
                              uint32_t node_index);
bool gpgpu_trace_snapshot_outer(struct GPGPUState *s, uint64_t seqno,
                                GPGPUTraceRecord *record);
void gpgpu_trace_cycle_bind(struct GPGPUState *s, uint32_t worker_id,
                            uint64_t kernel_epoch);
void gpgpu_trace_cycle_emit(struct GPGPUState *s, uint32_t worker_id,
                            GPGPUCycleEvent event, uint32_t slot_id,
                            uint64_t slot_generation, uint32_t warp_id,
                            uint32_t pc, uint32_t insn, uint32_t lane_mask,
                            uint64_t cycle_begin, uint64_t cycle_end);

#endif
