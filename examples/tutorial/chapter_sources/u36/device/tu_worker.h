#ifndef TU_WORKER_H
#define TU_WORKER_H

#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "tu_simt.h"
#include "tu_vm.h"
#include "tu_engine_abi.h"

#define TU_WORKER_COUNT 2U

typedef struct TuWorkerPool TuWorkerPool;

typedef struct TuWorkerThread {
    TuWorkerPool *pool;
    QemuThread thread;
    uint32_t index;
} TuWorkerThread;

typedef struct TuWorkerWaitFault {
    uint64_t seqno;
    uint32_t reset_generation;
    uint32_t token;
    TuVmFault fault;
    bool valid;
} TuWorkerWaitFault;

struct TuWorkerPool {
    QemuMutex lock;
    QemuCond wake;
    QemuCond quiet;
    TuWorkerThread workers[TU_WORKER_COUNT];
    QEMUBH *done_bh;
    uint8_t *vram;
    uint64_t vram_size;
    TuMemory *memory;
    GPGPUCommand command;
    TuSimtStats stats;
    TuVmSnapshot vm_snapshot;
    TuVmTlb tlb[TU_WORKER_COUNT];
    TuVmFault vm_fault;
    TuVmCounts vm_counts;
    TuEngineTrace trace;
    uint32_t work_generation;
    uint32_t dispatch_generation;
    uint32_t next_cta[TU_WORKER_COUNT];
    uint32_t jobs_started[TU_WORKER_COUNT];
    uint32_t cta_completions;
    uint32_t reset_aborted_dispatches;
    uint32_t running;
    bool active;
    bool completed;
    bool faulted;
    bool reset_requested;
    bool reset_eligible;
    bool reset_cancel_observed;
    bool stopping;
    TuWorkerWaitFault wait_fault;
    uint32_t wait_token_serial;
    uint32_t reset_generation;
    bool wait_resumed;
    bool wait_invalidated;
};

void tu_worker_init(TuWorkerPool *pool, uint8_t *vram, uint64_t vram_size,
                    QEMUBH *done_bh, TuMemory *memory);
void tu_worker_shutdown(TuWorkerPool *pool);
bool tu_worker_submit(TuWorkerPool *pool, const GPGPUCommand *command,
                      const TuVmSnapshot *snapshot,
                      uint32_t reset_generation, uint64_t engine_seq);
bool tu_worker_take_result(TuWorkerPool *pool, bool *faulted,
                           TuSimtStats *stats, TuVmFault *vm_fault,
                           TuVmCounts *vm_counts);
void tu_worker_reset(TuWorkerPool *pool);
void tu_worker_fault_stop(TuWorkerPool *pool);
void tu_worker_trace_read(TuWorkerPool *pool, TuEngineTrace *out);
void tu_worker_trace_invalidate(TuWorkerPool *pool,
                                uint32_t reset_generation);
bool tu_worker_quiet(TuWorkerPool *pool);
void tu_worker_tlb_invalidate(TuWorkerPool *pool, uint32_t context,
                              uint32_t first_vpn, uint32_t pages, bool all);
void tu_worker_tlb_clear(TuWorkerPool *pool);
void tu_worker_wait_read(TuWorkerPool *pool, TuWorkerWaitFault *out);
bool tu_worker_wait_resume(TuWorkerPool *pool, uint32_t token, bool abort);
bool tu_worker_wait_invalidate(TuWorkerPool *pool, uint32_t token);
uint32_t tu_worker_jobs(TuWorkerPool *pool, uint32_t worker);
uint32_t tu_worker_completions(TuWorkerPool *pool);
uint32_t tu_worker_reset_aborted(TuWorkerPool *pool);

#endif
