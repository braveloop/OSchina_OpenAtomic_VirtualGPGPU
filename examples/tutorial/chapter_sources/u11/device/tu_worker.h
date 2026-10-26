#ifndef TU_WORKER_H
#define TU_WORKER_H

#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "tu_simt.h"

#define TU_WORKER_COUNT 2U

typedef struct TuWorkerPool TuWorkerPool;

typedef struct TuWorkerThread {
    TuWorkerPool *pool;
    QemuThread thread;
    uint32_t index;
} TuWorkerThread;

struct TuWorkerPool {
    QemuMutex lock;
    QemuCond wake;
    QemuCond quiet;
    TuWorkerThread workers[TU_WORKER_COUNT];
    QEMUBH *done_bh;
    uint8_t *vram;
    uint64_t vram_size;
    GPGPUCommand command;
    TuSimtStats stats;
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
};

void tu_worker_init(TuWorkerPool *pool, uint8_t *vram, uint64_t vram_size,
                    QEMUBH *done_bh);
void tu_worker_shutdown(TuWorkerPool *pool);
bool tu_worker_submit(TuWorkerPool *pool, const GPGPUCommand *command);
bool tu_worker_take_result(TuWorkerPool *pool, bool *faulted,
                           TuSimtStats *stats);
void tu_worker_reset(TuWorkerPool *pool);
uint32_t tu_worker_jobs(TuWorkerPool *pool, uint32_t worker);
uint32_t tu_worker_completions(TuWorkerPool *pool);
uint32_t tu_worker_reset_aborted(TuWorkerPool *pool);

#endif
