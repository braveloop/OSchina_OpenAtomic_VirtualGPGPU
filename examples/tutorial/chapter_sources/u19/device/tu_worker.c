#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "tu_worker.h"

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
        command = pool->command;
        snapshot = pool->vm_snapshot;
        vm = (TuVmRun) {
            .vram = pool->vram,
            .vram_size = pool->vram_size,
            .memory = pool->memory,
            .snapshot = &snapshot,
            .tlb = NULL,
            .fault = &vm_fault,
            .counts = &vm_counts,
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
                      const TuVmSnapshot *snapshot)
{
    bool accepted = false;

    qemu_mutex_lock(&pool->lock);
    if (!pool->active && command && snapshot &&
        command->grid_dim[0] >= 1U &&
        command->grid_dim[0] <= 16U) {
        pool->command = *command;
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
