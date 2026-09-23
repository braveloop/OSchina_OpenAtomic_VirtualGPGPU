#ifndef HW_GPGPU_TRACE_H
#define HW_GPGPU_TRACE_H

#include "qemu/notify.h"
#include "../../../shared/gpgpu_trace.h"

#define GPGPU_TRACE_SIDEBAND_ENTRIES 4096U
#define GPGPU_TRACE_SIDEBAND_STRIDE 64U

typedef struct GPGPUTraceState {
    bool enabled;
    bool error;
    bool flushed;
    uint32_t device_id;
    uint64_t mailbox_gpa;
    uint64_t count;
    uint64_t capacity;
    uint64_t dropped;
    uint64_t errors;
    GPGPUTraceRecord *records;
    GPGPUTraceRecord outer[GPGPU_TRACE_SIDEBAND_ENTRIES];
    GPGPUTraceRecord sideband[GPGPU_TRACE_SIDEBAND_ENTRIES];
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

#endif
