#include "qemu/osdep.h"
#include "tu_worker.h"

/* U09 development scaffold: no queued work is ever reported complete.
 * TODO U45: bracket the single-CTA Cycle capture with worker/resident/retire
 * records and close after the worker has stopped producing records.
 * TODO U34: generation/dispatch/token-scoped WAIT mailbox, matching RESUME,
 * ABORT and reset wakeup. TODO U35: keep execution holds during fault DMA. */
void tu_worker_init(TuWorkerPool *pool, uint8_t *vram, uint64_t vram_size,
                    QEMUBH *done_bh
#if TU_STAGE >= 17
                    , TuMemory *memory
#endif
                    )
{
    (void)vram;
    (void)vram_size;
    (void)done_bh;
#if TU_STAGE >= 17
    (void)memory;
#endif
    memset(pool, 0, sizeof(*pool));
}

void tu_worker_shutdown(TuWorkerPool *pool)
{
    (void)pool;
}

bool tu_worker_submit(TuWorkerPool *pool, const GPGPUCommand *command
#if TU_STAGE >= 14
                      , const TuVmSnapshot *snapshot
#endif
#if TU_STAGE >= 17
                      , uint32_t reset_generation, uint64_t engine_seq
#endif
                      )
{
    (void)pool;
    (void)command;
#if TU_STAGE >= 14
    (void)snapshot;
#endif
#if TU_STAGE >= 17
    (void)reset_generation; (void)engine_seq;
#endif
    return false;
}

bool tu_worker_take_result(TuWorkerPool *pool, bool *faulted,
                           TuSimtStats *stats
#if TU_STAGE >= 14
                           , TuVmFault *vm_fault, TuVmCounts *vm_counts
#endif
                           )
{
    (void)pool;
    (void)faulted;
    (void)stats;
#if TU_STAGE >= 14
    (void)vm_fault;
    (void)vm_counts;
#endif
    return false;
}

void tu_worker_reset(TuWorkerPool *pool)
{
    (void)pool;
}

#if TU_STAGE >= 17
void tu_worker_fault_stop(TuWorkerPool *pool)
{ (void)pool; }
void tu_worker_trace_read(TuWorkerPool *pool, TuEngineTrace *out)
{ (void)pool; (void)out; }
void tu_worker_trace_invalidate(TuWorkerPool *pool,
                                uint32_t reset_generation)
{ (void)pool; (void)reset_generation; }
#endif

#if TU_STAGE >= 14
bool tu_worker_quiet(TuWorkerPool *pool)
{
    (void)pool;
    return false; /* No unfinished scaffold may authorize VM reconfiguration. */
}

void tu_worker_tlb_invalidate(TuWorkerPool *pool, uint32_t context,
                              uint32_t first_vpn, uint32_t pages, bool all)
{
    (void)pool;
    (void)context;
    (void)first_vpn;
    (void)pages;
    (void)all;
}

void tu_worker_tlb_clear(TuWorkerPool *pool)
{
    (void)pool;
}
#endif

uint32_t tu_worker_jobs(TuWorkerPool *pool, uint32_t worker)
{
    (void)pool;
    (void)worker;
    return 0;
}

uint32_t tu_worker_completions(TuWorkerPool *pool)
{
    (void)pool;
    return 0;
}

uint32_t tu_worker_reset_aborted(TuWorkerPool *pool)
{
    (void)pool;
    return 0;
}
