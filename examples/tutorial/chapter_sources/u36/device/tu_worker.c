#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/timer.h"
#include "tu_worker.h"

/* Trace mutation and MMIO snapshot both hold the worker lock. */
static void tu_worker_trace_publish(TuWorkerPool *pool,
                                    const TuEngineTrace *next)
{
    uint64_t stamp = pool->trace.stamp;

    pool->trace.stamp = stamp + 1U;
    pool->trace.reset_generation = next->reset_generation;
    pool->trace.engine = TU_ENGINE_COMPUTE;
    pool->trace.engine_seq = next->engine_seq;
    pool->trace.global_seq = next->global_seq;
    pool->trace.begin_ns = next->begin_ns;
    pool->trace.end_ns = next->end_ns;
    pool->trace.status = next->status;
    memset(pool->trace.reserved, 0, sizeof(pool->trace.reserved));
    pool->trace.stamp = stamp + 2U;
}

void tu_worker_trace_read(TuWorkerPool *pool, TuEngineTrace *out)
{
    qemu_mutex_lock(&pool->lock);
    *out = pool->trace;
    qemu_mutex_unlock(&pool->lock);
}

void tu_worker_trace_invalidate(TuWorkerPool *pool,
                                uint32_t reset_generation)
{
    TuEngineTrace next = {.reset_generation = reset_generation,
                          .engine = TU_ENGINE_COMPUTE,
                          .status = TU_ENGINE_TRACE_INVALID};

    qemu_mutex_lock(&pool->lock);
    tu_worker_trace_publish(pool, &next);
    qemu_mutex_unlock(&pool->lock);
}

void tu_worker_fault_stop(TuWorkerPool *pool)
{
    qemu_mutex_lock(&pool->lock);
    if (pool->active && !pool->faulted) {
        pool->faulted = true;
        pool->next_cta[0] = pool->next_cta[1] =
            pool->command.grid_dim[0];
        qatomic_inc(&pool->work_generation);
        qemu_cond_broadcast(&pool->wake);
        if (!pool->running && !pool->completed) {
            TuEngineTrace next = pool->trace;

            next.end_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            next.status = TU_ENGINE_TRACE_FAILED;
            tu_worker_trace_publish(pool, &next);
            pool->completed = true;
            qemu_bh_schedule(pool->done_bh);
        }
    }
    qemu_mutex_unlock(&pool->lock);
}

static void tu_worker_merge(TuSimtStats *total, const TuSimtStats *part)
{
    total->splits += part->splits;
    total->full_mask_after_split += part->full_mask_after_split;
    total->issues += part->issues;
    total->load_completions += part->load_completions;
    total->scoreboard_waits += part->scoreboard_waits;
    total->other_warp_progress += part->other_warp_progress;
    total->model_cycles += part->model_cycles;
    total->fp_flags |= part->fp_flags;
}

static bool tu_worker_all_issued(const TuWorkerPool *pool)
{
    return pool->next_cta[0] >= pool->command.grid_dim[0] &&
           pool->next_cta[1] >= pool->command.grid_dim[0];
}

typedef struct TuWorkerWaitContext {
    TuWorkerPool *pool;
    uint32_t worker;
} TuWorkerWaitContext;

/* The interpreter retains its CTA and Warp state on this worker's stack. */
static bool tu_worker_wait_fault(void *opaque, const TuVmFault *fault)
{
    TuWorkerWaitContext *context = opaque;
    TuWorkerPool *pool = context->pool;
    uint32_t dispatch = pool->dispatch_generation;
    uint32_t token;
    bool resumed;

    qemu_mutex_lock(&pool->lock);
    while (pool->active && !pool->reset_requested && !pool->faulted &&
           !pool->stopping &&
           dispatch == qatomic_read(&pool->work_generation) &&
           pool->wait_fault.valid)
        qemu_cond_wait(&pool->wake, &pool->lock);
    if (!pool->active || pool->reset_requested || pool->faulted ||
        pool->stopping ||
        dispatch != qatomic_read(&pool->work_generation) ||
        pool->wait_token_serial == UINT32_MAX) {
        qemu_mutex_unlock(&pool->lock);
        return false;
    }
    token = ++pool->wait_token_serial;
    pool->wait_fault = (TuWorkerWaitFault){
        .seqno = pool->command.seqno,
        .reset_generation = pool->reset_generation,
        .token = token,
        .fault = *fault,
        .valid = true,
    };
    pool->wait_resumed = false;
    pool->wait_invalidated = false;
    while (pool->active && !pool->reset_requested && !pool->faulted &&
           !pool->stopping &&
           dispatch == qatomic_read(&pool->work_generation) &&
           !pool->wait_resumed)
        qemu_cond_wait(&pool->wake, &pool->lock);
    resumed = pool->wait_resumed && !pool->reset_requested &&
              !pool->faulted && !pool->stopping &&
              dispatch == qatomic_read(&pool->work_generation);
    if (pool->wait_fault.valid && pool->wait_fault.token == token) {
        pool->wait_fault = (TuWorkerWaitFault){0};
        pool->wait_resumed = false;
        pool->wait_invalidated = false;
        qemu_cond_broadcast(&pool->wake);
    }
    qemu_mutex_unlock(&pool->lock);
    if (resumed)
        tu_vm_tlb_invalidate(&pool->tlb[context->worker], fault->context,
                             fault->va >> TU_VM_PAGE_SHIFT, 1U, false);
    return resumed;
}

void tu_worker_wait_read(TuWorkerPool *pool, TuWorkerWaitFault *out)
{
    qemu_mutex_lock(&pool->lock);
    *out = pool->wait_fault;
    qemu_mutex_unlock(&pool->lock);
}

bool tu_worker_wait_invalidate(TuWorkerPool *pool, uint32_t token)
{
    bool accepted = false;

    qemu_mutex_lock(&pool->lock);
    if (pool->active && !pool->reset_requested && !pool->faulted &&
        pool->wait_fault.valid && pool->wait_fault.token == token &&
        pool->wait_fault.reset_generation == pool->reset_generation) {
        pool->wait_invalidated = true;
        accepted = true;
    }
    qemu_mutex_unlock(&pool->lock);
    return accepted;
}

bool tu_worker_wait_resume(TuWorkerPool *pool, uint32_t token, bool abort)
{
    bool accepted = false;

    qemu_mutex_lock(&pool->lock);
    if (pool->active && !pool->reset_requested && !pool->faulted &&
        pool->wait_fault.valid && pool->wait_fault.token == token &&
        pool->wait_fault.reset_generation == pool->reset_generation &&
        (abort || pool->wait_invalidated)) {
        accepted = true;
        if (abort) {
            pool->faulted = true;
            pool->vm_fault = pool->wait_fault.fault;
            pool->next_cta[0] = pool->next_cta[1] =
                pool->command.grid_dim[0];
            qatomic_inc(&pool->work_generation);
        } else {
            TuVmRun probe = {.vram = pool->vram,
                             .vram_size = pool->vram_size,
                             .memory = pool->memory,
                             .snapshot = &pool->vm_snapshot};
            uint64_t physical;

            if (!tu_vm_translate(&probe, pool->wait_fault.fault.va, 4U,
                                 pool->wait_fault.fault.access, false,
                                 &physical))
                accepted = false;
            else
                pool->wait_resumed = true;
        }
        if (accepted)
            qemu_cond_broadcast(&pool->wake);
    }
    qemu_mutex_unlock(&pool->lock);
    return accepted;
}

static void *tu_worker_thread(void *opaque)
{
    TuWorkerThread *worker = opaque;
    TuWorkerPool *pool = worker->pool;
    uint32_t id = worker->index;

    for (;;) {
        GPGPUCommand command;
        TuSimtStats stats = {0};
        TuVmSnapshot snapshot;
        TuVmFault vm_fault = {0};
        TuVmCounts vm_counts = {0};
        TuVmRun vm;
        TuWorkerWaitContext wait_context = {.pool = pool, .worker = id};
        uint32_t cta, generation;
        bool cancelled_inside = false, passed;

        qemu_mutex_lock(&pool->lock);
        while (!pool->stopping &&
               (!pool->active || pool->reset_requested || pool->faulted ||
                pool->next_cta[id] >= pool->command.grid_dim[0]))
            qemu_cond_wait(&pool->wake, &pool->lock);
        if (pool->stopping) {
            qemu_mutex_unlock(&pool->lock);
            return NULL;
        }
        cta = pool->next_cta[id];
        pool->next_cta[id] += TU_WORKER_COUNT;
        ++pool->jobs_started[id];
        ++pool->running;
        if (pool->trace.status != TU_ENGINE_TRACE_RUNNING) {
            TuEngineTrace next = pool->trace;

            next.begin_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            next.status = TU_ENGINE_TRACE_RUNNING;
            tu_worker_trace_publish(pool, &next);
        }
        command = pool->command;
        snapshot = pool->vm_snapshot;
        vm = (TuVmRun) {
            .vram = pool->vram,
            .vram_size = pool->vram_size,
            .memory = pool->memory,
            .snapshot = &snapshot,
            .tlb = &pool->tlb[id],
            .fault = &vm_fault,
            .counts = &vm_counts,
            .wait_opaque = &wait_context,
            .wait_fault = tu_worker_wait_fault,
        };
        generation = pool->dispatch_generation;
        qemu_mutex_unlock(&pool->lock);

        passed = tu_simt_execute(pool->vram, pool->vram_size, &command,
                                 &stats, cta, &pool->work_generation,
                                 generation, &cancelled_inside, &vm);

        qemu_mutex_lock(&pool->lock);
        --pool->running;
        if (passed && !pool->reset_requested && !pool->faulted &&
            generation == qatomic_read(&pool->work_generation)) {
            ++pool->cta_completions;
            tu_worker_merge(&pool->stats, &stats);
            pool->vm_counts.hits += vm_counts.hits;
            pool->vm_counts.misses += vm_counts.misses;
        } else if (pool->reset_requested) {
            if (pool->reset_eligible && cancelled_inside)
                pool->reset_cancel_observed = true;
        } else if (!pool->faulted &&
                   generation == qatomic_read(&pool->work_generation)) {
            pool->faulted = true;
            if (vm_fault.valid && !pool->vm_fault.valid)
                pool->vm_fault = vm_fault;
            pool->vm_counts.hits += vm_counts.hits;
            pool->vm_counts.misses += vm_counts.misses;
            pool->next_cta[0] = pool->next_cta[1] =
                pool->command.grid_dim[0];
            qatomic_inc(&pool->work_generation);
        }
        if (pool->active && !pool->reset_requested && !pool->completed &&
            !pool->running && (pool->faulted || tu_worker_all_issued(pool))) {
            TuEngineTrace next = pool->trace;

            next.end_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            next.status = pool->faulted ? TU_ENGINE_TRACE_FAILED :
                                          TU_ENGINE_TRACE_DONE;
            tu_worker_trace_publish(pool, &next);
            pool->completed = true;
            qemu_bh_schedule(pool->done_bh);
        }
        qemu_cond_broadcast(&pool->quiet);
        qemu_mutex_unlock(&pool->lock);
    }
}

void tu_worker_init(TuWorkerPool *pool, uint8_t *vram, uint64_t vram_size,
                    QEMUBH *done_bh, TuMemory *memory)
{
    memset(pool, 0, sizeof(*pool));
    pool->vram = vram;
    pool->vram_size = vram_size;
    pool->memory = memory;
    pool->done_bh = done_bh;
    qemu_mutex_init(&pool->lock);
    qemu_cond_init(&pool->wake);
    qemu_cond_init(&pool->quiet);
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id) {
        TuWorkerThread *worker = &pool->workers[id];

        worker->pool = pool;
        worker->index = id;
        qemu_thread_create(&worker->thread, id ? "tu-cta1" : "tu-cta0",
                           tu_worker_thread, worker, QEMU_THREAD_JOINABLE);
    }
}

bool tu_worker_submit(TuWorkerPool *pool, const GPGPUCommand *command,
                      const TuVmSnapshot *snapshot,
                      uint32_t reset_generation, uint64_t engine_seq)
{
    bool accepted = false;

    qemu_mutex_lock(&pool->lock);
    if (!pool->active && command && snapshot &&
        command->grid_dim[0] >= 1U &&
        command->grid_dim[0] <= 16U) {
        pool->command = *command;
        TuEngineTrace next = {.reset_generation = reset_generation,
                              .engine = TU_ENGINE_COMPUTE,
                              .engine_seq = engine_seq,
                              .global_seq = command->seqno,
                              .status = TU_ENGINE_TRACE_INVALID};

        tu_worker_trace_publish(pool, &next);
        pool->vm_snapshot = *snapshot;
        memset(&pool->vm_fault, 0, sizeof(pool->vm_fault));
        memset(&pool->vm_counts, 0, sizeof(pool->vm_counts));
        pool->next_cta[0] = 0;
        pool->next_cta[1] = 1;
        pool->jobs_started[0] = pool->jobs_started[1] = 0;
        pool->cta_completions = 0;
        pool->running = 0;
        pool->faulted = false;
        pool->completed = false;
        pool->reset_requested = false;
        pool->reset_eligible = false;
        pool->reset_cancel_observed = false;
        memset(&pool->stats, 0, sizeof(pool->stats));
        pool->dispatch_generation = qatomic_read(&pool->work_generation);
        pool->reset_generation = reset_generation;
        pool->wait_fault = (TuWorkerWaitFault){0};
        pool->wait_resumed = false;
        pool->wait_invalidated = false;
        pool->active = true;
        accepted = true;
        qemu_cond_broadcast(&pool->wake);
    }
    qemu_mutex_unlock(&pool->lock);
    return accepted;
}

bool tu_worker_take_result(TuWorkerPool *pool, bool *faulted,
                           TuSimtStats *stats, TuVmFault *vm_fault,
                           TuVmCounts *vm_counts)
{
    bool ready = false;

    qemu_mutex_lock(&pool->lock);
    if (pool->active && pool->completed && !pool->reset_requested) {
        *faulted = pool->faulted;
        *stats = pool->stats;
        *vm_fault = pool->vm_fault;
        *vm_counts = pool->vm_counts;
        pool->active = false;
        pool->completed = false;
        ready = true;
    }
    qemu_mutex_unlock(&pool->lock);
    return ready;
}

void tu_worker_reset(TuWorkerPool *pool)
{
    qemu_mutex_lock(&pool->lock);
    if (pool->active) {
        pool->reset_requested = true;
        pool->reset_eligible = !pool->faulted;
        pool->next_cta[0] = pool->next_cta[1] =
            pool->command.grid_dim[0];
        qatomic_inc(&pool->work_generation);
        qemu_cond_broadcast(&pool->wake);
        while (pool->running)
            qemu_cond_wait(&pool->quiet, &pool->lock);
        if (pool->reset_eligible && pool->reset_cancel_observed)
            ++pool->reset_aborted_dispatches;
        pool->active = false;
        pool->completed = false;
        pool->reset_requested = false;
    }
    pool->jobs_started[0] = pool->jobs_started[1] = 0;
    pool->cta_completions = 0;
    memset(&pool->stats, 0, sizeof(pool->stats));
    memset(&pool->vm_fault, 0, sizeof(pool->vm_fault));
    memset(&pool->vm_counts, 0, sizeof(pool->vm_counts));
    pool->wait_fault = (TuWorkerWaitFault){0};
    pool->wait_resumed = false;
    pool->wait_invalidated = false;
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_vm_tlb_clear(&pool->tlb[id]);
    qemu_mutex_unlock(&pool->lock);
}

bool tu_worker_quiet(TuWorkerPool *pool)
{
    bool quiet;

    qemu_mutex_lock(&pool->lock);
    quiet = !pool->active && !pool->running;
    qemu_mutex_unlock(&pool->lock);
    return quiet;
}

void tu_worker_tlb_invalidate(TuWorkerPool *pool, uint32_t context,
                              uint32_t first_vpn, uint32_t pages, bool all)
{
    qemu_mutex_lock(&pool->lock);
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_vm_tlb_invalidate(&pool->tlb[id], context, first_vpn, pages, all);
    qemu_mutex_unlock(&pool->lock);
}

void tu_worker_tlb_clear(TuWorkerPool *pool)
{
    qemu_mutex_lock(&pool->lock);
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_vm_tlb_clear(&pool->tlb[id]);
    qemu_mutex_unlock(&pool->lock);
}

void tu_worker_shutdown(TuWorkerPool *pool)
{
    tu_worker_reset(pool);
    qemu_mutex_lock(&pool->lock);
    pool->stopping = true;
    qemu_cond_broadcast(&pool->wake);
    qemu_mutex_unlock(&pool->lock);
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        qemu_thread_join(&pool->workers[id].thread);
    qemu_cond_destroy(&pool->quiet);
    qemu_cond_destroy(&pool->wake);
    qemu_mutex_destroy(&pool->lock);
}

uint32_t tu_worker_jobs(TuWorkerPool *pool, uint32_t worker)
{
    uint32_t result;

    qemu_mutex_lock(&pool->lock);
    result = worker < TU_WORKER_COUNT ? pool->jobs_started[worker] : 0;
    qemu_mutex_unlock(&pool->lock);
    return result;
}

uint32_t tu_worker_completions(TuWorkerPool *pool)
{
    uint32_t result;

    qemu_mutex_lock(&pool->lock);
    result = pool->cta_completions;
    qemu_mutex_unlock(&pool->lock);
    return result;
}

uint32_t tu_worker_reset_aborted(TuWorkerPool *pool)
{
    uint32_t result;

    qemu_mutex_lock(&pool->lock);
    result = pool->reset_aborted_dispatches;
    qemu_mutex_unlock(&pool->lock);
    return result;
}
