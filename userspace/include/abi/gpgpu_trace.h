/* Fixed Linux <-> QEMU trace mailbox ABI.  Keep this header freestanding. */
#ifndef SHARED_GPGPU_TRACE_H
#define SHARED_GPGPU_TRACE_H

#define GPGPU_TRACE_MAGIC 0x54504752U /* "RGPT" */
#define GPGPU_TRACE_VERSION 1U
#define GPGPU_TRACE_RECORD_SIZE 128U

#define GPGPU_REG_TRACE_GPA_LO 0x0a00
#define GPGPU_REG_TRACE_GPA_HI 0x0a04
#define GPGPU_REG_TRACE_COMMIT 0x0a08
#define GPGPU_REG_TRACE_STATUS 0x0a0c
#define GPGPU_REG_TRACE_DROPPED_LO 0x0a10
#define GPGPU_REG_TRACE_DROPPED_HI 0x0a14
#define GPGPU_REG_TRACE_ERRORS_LO  0x0a18
#define GPGPU_REG_TRACE_ERRORS_HI  0x0a1c
#define GPGPU_TRACE_STATUS_ENABLED (1U << 0)
#define GPGPU_TRACE_STATUS_ERROR   (1U << 1)

enum GPGPUTraceStage {
    GPGPU_TRACE_RUNTIME_SUBMIT = 1,
    GPGPU_TRACE_KMD_RECEIVE,
    GPGPU_TRACE_STREAM_ENQUEUE,
    GPGPU_TRACE_RING_PUBLISH,
    GPGPU_TRACE_ENGINE_BEGIN,
    GPGPU_TRACE_ENGINE_END,
    GPGPU_TRACE_FENCE_PUBLISH,
    GPGPU_TRACE_IRQ_ENTRY,
    GPGPU_TRACE_TASK_READY,
    GPGPU_TRACE_GPUVA_FAULT,
    GPGPU_TRACE_GPUVA_RESUME,
    GPGPU_TRACE_GPUVA_ABORT,
    GPGPU_TRACE_MIGRATION_BEGIN,
    GPGPU_TRACE_MIGRATION_END,
    GPGPU_TRACE_RESET_CANCEL,
    GPGPU_TRACE_API_RETURN,
    GPGPU_TRACE_FENCE_OBSERVED,
};

enum GPGPUTraceWorkKind {
    GPGPU_TRACE_WORK_NONE = 0,
    GPGPU_TRACE_WORK_COPY,
    GPGPU_TRACE_WORK_COMPUTE_RV32,
    GPGPU_TRACE_WORK_COMPUTE_HOST_FAST,
    GPGPU_TRACE_WORK_EVENT,
    GPGPU_TRACE_WORK_MIGRATION,
};

typedef struct GPGPUTraceRecord {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint16_t stage;
    uint16_t work_kind;
    uint32_t status;
    uint32_t device_id;
    uint32_t context_id;
    uint32_t stream_id;
    uint32_t engine_id;
    uint32_t reset_generation;
    uint32_t node_index;
    uint32_t opcode;
    uint32_t fault;
    uint32_t migration;
    uint32_t cycle_valid;
    uint64_t dispatch_id;
    uint64_t seqno;
    uint64_t task_id;
    uint64_t work_id;
    uint64_t guest_tick;
    uint64_t host_ns;
    uint64_t virtual_ns;
    uint64_t gpu_cycle;
    uint64_t payload;
} GPGPUTraceRecord;

#endif
