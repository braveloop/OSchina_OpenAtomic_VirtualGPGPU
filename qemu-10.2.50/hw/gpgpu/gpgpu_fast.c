#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/memalign.h"
#include "qemu/timer.h"
#include "gpgpu.h"
#include <math.h>
#include <stdint.h>
#if (defined(__x86_64__) || defined(__i386__)) && \
    (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define GPGPU_FAST_X86_AVX2 1
#else
#define GPGPU_FAST_X86_AVX2 0
#endif
#define FAST_GEMV_TILE_COLUMNS 64U
#define FAST_GEMV_K_BLOCK 128U
#define FAST_GATED_MLP_TILE_COLUMNS 32U
#define FAST_GEMV_BLOCK_COLUMNS 4096U
#define FAST_GATED_MLP_BLOCK_COLUMNS 1024U
#define FAST_GEMV_MIN_COLUMNS_PER_JOB 256U
typedef void (*GPGPUFastRangeFn)(void *opaque, uint32_t begin,
                                 uint32_t end);
typedef struct GPGPUFastBatch {
    GMutex lock;
    GCond done;
    GPGPUFastRangeFn fn;
    void *opaque;
    uint32_t pending;
} GPGPUFastBatch;
typedef struct GPGPUFastJob {
    GPGPUFastBatch *batch;
    uint32_t begin;
    uint32_t end;
} GPGPUFastJob;
static void fast_pool_worker(gpointer data, gpointer user_data)
{
    GPGPUFastJob *job = data;
    GPGPUFastBatch *batch = job->batch;
    (void)user_data;
    batch->fn(batch->opaque, job->begin, job->end);
    g_mutex_lock(&batch->lock);
    batch->pending--;
    if (!batch->pending) {
        g_cond_signal(&batch->done);
    }
    g_mutex_unlock(&batch->lock);
}

static gpointer fast_async_worker(gpointer opaque)
{
    GPGPUFastAsync *async = opaque;

    g_mutex_lock(&async->lock);
    while (!async->stopping) {
        GPGPUState *shadow;
        int result;

        while (!async->pending && !async->stopping) {
            g_cond_wait(&async->work_cond, &async->lock);
        }
        if (async->stopping) {
            break;
        }
        shadow = async->shadow;
        async->pending = false;
        async->running = true;
        g_mutex_unlock(&async->lock);

        result = gpgpu_fast_exec_kernel(shadow);

        g_mutex_lock(&async->lock);
        async->result = result;
        async->running = false;
        async->done = true;
        g_cond_broadcast(&async->idle_cond);
        qemu_bh_schedule(async->device->ring_bh);
    }
    g_mutex_unlock(&async->lock);
    return NULL;
}

bool gpgpu_fast_init(GPGPUState *s)
{
    g_autoptr(GError) error = NULL;
    s->fast_active_op = GPGPU_FAST_OP_NONE;
    s->fast_scratch = NULL;
    s->fast_scratch_floats = 0;
    gpgpu_fast_mapping_reset(s);
    s->fast_threads = 8;
    s->fast_pool = g_thread_pool_new(fast_pool_worker, NULL,
                                     s->fast_threads, TRUE, &error);
    if (!s->fast_pool) {
        error_report("gpgpu: cannot create fixed 8-thread fast pool: %s",
                    error ? error->message : "unknown error");
        return false;
    }
    g_mutex_init(&s->fast_async.lock);
    g_cond_init(&s->fast_async.work_cond);
    g_cond_init(&s->fast_async.idle_cond);
    s->fast_async.device = s;
    s->fast_async.shadow = g_try_malloc0(sizeof(*s));
    if (!s->fast_async.shadow) {
        g_cond_clear(&s->fast_async.idle_cond);
        g_cond_clear(&s->fast_async.work_cond);
        g_mutex_clear(&s->fast_async.lock);
        g_thread_pool_free(s->fast_pool, FALSE, TRUE);
        s->fast_pool = NULL;
        error_report("gpgpu: cannot allocate Fast execution view");
        return false;
    }
    s->fast_async.initialized = true;
    s->fast_async.thread = g_thread_new("gpgpu-fast-command",
                                        fast_async_worker,
                                        &s->fast_async);
    if (!s->fast_async.thread) {
        s->fast_async.initialized = false;
        g_free(s->fast_async.shadow);
        s->fast_async.shadow = NULL;
        g_cond_clear(&s->fast_async.idle_cond);
        g_cond_clear(&s->fast_async.work_cond);
        g_mutex_clear(&s->fast_async.lock);
        g_thread_pool_free(s->fast_pool, FALSE, TRUE);
        s->fast_pool = NULL;
        error_report("gpgpu: cannot create Fast command worker");
        return false;
    }
    return true;
}

void gpgpu_fast_async_reset(GPGPUState *s)
{
    GPGPUFastAsync *async = &s->fast_async;

    if (!async->initialized) {
        return;
    }
    g_mutex_lock(&async->lock);
    while (async->pending || async->running) {
        g_cond_wait(&async->idle_cond, &async->lock);
    }
    async->done = false;
    async->result = 0;
    async->range_count = 0;
    async->consecutive_inline = 0;
    g_mutex_unlock(&async->lock);
}

void gpgpu_fast_cleanup(GPGPUState *s)
{
    GPGPUFastAsync *async = &s->fast_async;

    gpgpu_fast_async_reset(s);
    if (async->initialized) {
        g_mutex_lock(&async->lock);
        async->stopping = true;
        g_cond_signal(&async->work_cond);
        g_mutex_unlock(&async->lock);
        g_thread_join(async->thread);
        async->thread = NULL;
        async->initialized = false;
        g_cond_clear(&async->idle_cond);
        g_cond_clear(&async->work_cond);
        g_mutex_clear(&async->lock);
    }
    if (async->shadow) {
        qemu_vfree(async->shadow->fast_scratch);
        g_free(async->shadow);
        async->shadow = NULL;
    }
    if (s->fast_pool) {
        g_thread_pool_free(s->fast_pool, FALSE, TRUE);
        s->fast_pool = NULL;
    }
    qemu_vfree(s->fast_scratch);
    s->fast_scratch = NULL;
    s->fast_scratch_floats = 0;
    gpgpu_fast_mapping_reset(s);
}

static float *fast_scratch_reserve(GPGPUState *s, uint64_t floats)
{
    float *scratch;

    if (floats <= s->fast_scratch_floats) {
        return s->fast_scratch;
    }
    if (floats > SIZE_MAX / sizeof(float)) {
        return NULL;
    }
    scratch = qemu_try_memalign(64, (size_t)floats * sizeof(float));
    if (!scratch) {
        return NULL;
    }
    qemu_vfree(s->fast_scratch);
    s->fast_scratch = scratch;
    s->fast_scratch_floats = floats;
    return scratch;
}
void gpgpu_fast_mapping_reset(GPGPUState *s)
{
    s->perf.fast_mapping_invalidates += s->fast_mapping_entries;
    memset(s->fast_mappings, 0, sizeof(s->fast_mappings));
    s->fast_mapping_clock = 0;
    s->fast_mapping_entries = 0;
}
void gpgpu_fast_mapping_invalidate_context(GPGPUState *s,
                                           uint32_t context_id)
{
    for (uint32_t index = 0; index < GPGPU_FAST_MAPPING_ENTRIES; index++) {
        GPGPUFastMapping *mapping = &s->fast_mappings[index];
        if (mapping->valid && mapping->context_id == context_id) {
            mapping->valid = false;
            s->fast_mapping_entries--;
            s->perf.fast_mapping_invalidates++;
        }
    }
}
void gpgpu_fast_mapping_invalidate_range(GPGPUState *s,
                                         uint32_t context_id,
                                         uint32_t va_start,
                                         uint32_t page_count)
{
    uint64_t invalid_start = va_start;
    uint64_t invalid_end = invalid_start +
        (uint64_t)page_count * GPGPU_VM_PAGE_SIZE;
    for (uint32_t index = 0; index < GPGPU_FAST_MAPPING_ENTRIES; index++) {
        GPGPUFastMapping *mapping = &s->fast_mappings[index];
        uint64_t mapping_end;
        if (!mapping->valid || mapping->context_id != context_id) {
            continue;
        }
        mapping_end = mapping->gpu_va + mapping->length;
        if (mapping->gpu_va < invalid_end && invalid_start < mapping_end) {
            mapping->valid = false;
            s->fast_mapping_entries--;
            s->perf.fast_mapping_invalidates++;
        }
    }
}
static GPGPUFastOpPerf *fast_active_perf(GPGPUState *s)
{
    return s->fast_active_op < GPGPU_FAST_OP_COUNT
         ? &s->perf.fast_ops[s->fast_active_op] : NULL;
}
/* Split independent output columns only.  Each column still accumulates the
 * inner dimension in its original order, so parallel execution does not
 * change the FP32 reduction order or the generated token stream. */
static uint32_t fast_parallel_worker_target(uint32_t columns, uint64_t work)
{
    /* The pool width is an ABI-fixed eight workers.  Tiny projections stay
     * synchronous because queueing eight jobs costs more than their work. */
    if (work < 262144 || columns < FAST_GEMV_MIN_COLUMNS_PER_JOB * 2) {
        return 1;
    }
    return 8;
}
static void fast_run_jobs(GPGPUState *s, GPGPUFastJob *jobs,
                          uint32_t job_count, GPGPUFastRangeFn fn,
                          void *opaque, bool abort_on_push_failure)
{
    GPGPUFastBatch batch;
    int64_t wait_started_ns;

    g_mutex_init(&batch.lock);
    g_cond_init(&batch.done);
    batch.fn = fn;
    batch.opaque = opaque;
    batch.pending = job_count;
    wait_started_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    for (uint32_t index = 0; index < job_count; index++) {
        g_autoptr(GError) error = NULL;
        jobs[index].batch = &batch;
        if (!g_thread_pool_push(s->fast_pool, &jobs[index], &error)) {
            if (abort_on_push_failure) {
                error_report("gpgpu: fixed Fast batch enqueue failed: %s",
                             error ? error->message : "unknown error");
                abort();
            }
            warn_report("gpgpu: cannot queue fast-kernel work: %s; "
                        "executing this range synchronously",
                        error ? error->message : "unknown error");
            fast_pool_worker(&jobs[index], NULL);
        }
    }
    g_mutex_lock(&batch.lock);
    while (batch.pending) {
        g_cond_wait(&batch.done, &batch.lock);
    }
    g_mutex_unlock(&batch.lock);
    GPGPUFastOpPerf *perf = fast_active_perf(s);
    if (perf) {
        perf->pool_wait_ns +=
            qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - wait_started_ns;
    }
    g_cond_clear(&batch.done);
    g_mutex_clear(&batch.lock);
}
static void fast_parallel_columns(GPGPUState *s, uint32_t columns,
                                  uint64_t work, GPGPUFastRangeFn fn,
                                  void *opaque)
{
    enum { FAST_MAX_JOBS = 8 };
    GPGPUFastJob jobs[FAST_MAX_JOBS];
    uint32_t worker_target;
    uint32_t job_count;
    uint32_t chunk;
    worker_target = fast_parallel_worker_target(columns, work);
    if (!s->fast_pool || worker_target == 1) {
        fn(opaque, 0, columns);
        return;
    }
    job_count = MIN(s->fast_threads, worker_target);
    job_count = MIN(job_count,
                    DIV_ROUND_UP(columns, FAST_GEMV_MIN_COLUMNS_PER_JOB));
    job_count = MIN(job_count, (uint32_t)FAST_MAX_JOBS);
    chunk = ROUND_UP(DIV_ROUND_UP(columns, job_count),
                     FAST_GEMV_TILE_COLUMNS);
    job_count = DIV_ROUND_UP(columns, chunk);
    for (uint32_t index = 0; index < job_count; index++) {
        jobs[index].begin = index * chunk;
        jobs[index].end = MIN(columns, jobs[index].begin + chunk);
    }
    fast_run_jobs(s, jobs, job_count, fn, opaque, false);
}

/* Submit a fixed set of logical workers as one pool batch.  Fused operators
 * use this when every worker executes multiple dependent phases and performs
 * its own column-range calculation. */
static void fast_parallel_indexed(GPGPUState *s, uint32_t job_count,
                                  GPGPUFastRangeFn fn, void *opaque)
{
    GPGPUFastJob jobs[8];

    if (!s->fast_pool || job_count <= 1) {
        fn(opaque, 0, 1);
        return;
    }
    for (uint32_t index = 0; index < job_count; index++) {
        jobs[index] = (GPGPUFastJob) {
            .begin = index,
            .end = index + 1,
        };
    }
    fast_run_jobs(s, jobs, job_count, fn, opaque, true);
}
static inline float bits_to_float(uint32_t bits)
{
    union {
        uint32_t bits;
        float value;
    } converted = { .bits = bits };
    return converted.value;
}

static bool fast_record_range(GPGPUState *s, const void *pointer,
                              uint64_t bytes)
{
    GPGPUFastAsync *async = &s->fast_async;
    uintptr_t base = (uintptr_t)s->vram_ptr;
    uintptr_t address = (uintptr_t)pointer;
    uint64_t offset;

    if (!s->fast_prepare_active) {
        return true;
    }
    if (address < base || address - base > s->vram_size ||
        bytes > s->vram_size - (address - base)) {
        return false;
    }
    offset = address - base;
    for (uint32_t index = 0; index < async->range_count; index++) {
        GPGPUFastRange *range = &async->ranges[index];
        uint64_t range_end = range->offset + range->length;
        uint64_t end = offset + bytes;

        if (offset <= range_end && range->offset <= end) {
            uint64_t start = MIN(offset, range->offset);
            range->offset = start;
            range->length = MAX(end, range_end) - start;
            return true;
        }
    }
    if (async->range_count == GPGPU_FAST_ASYNC_RANGES) {
        return false;
    }
    async->ranges[async->range_count++] = (GPGPUFastRange) {
        .offset = offset,
        .length = bytes,
    };
    return true;
}

static void *fast_map(GPGPUState *s, uint64_t offset, uint64_t bytes,
                      uint32_t access)
{
    uint32_t context_id = s->kernel.context_id;
    GPGPUVMContext *context;
    GPGPUFastMapping *free_mapping = NULL;
    GPGPUFastMapping *oldest_mapping = NULL;
    GPGPUFastMapping *victim;
    void *host_pointer;
    int64_t check_started_ns;
    if (!bytes || offset > UINT32_MAX ||
        bytes > (1ULL << 32) - offset ||
        context_id >= GPGPU_VM_MAX_CONTEXTS) {
        return NULL;
    }
    context = &s->vm_contexts[context_id];
    for (uint32_t index = 0; index < GPGPU_FAST_MAPPING_ENTRIES; index++) {
        GPGPUFastMapping *mapping = &s->fast_mappings[index];
        if (mapping->valid && mapping->context_id == context_id &&
            mapping->vm_generation == context->generation &&
            mapping->reset_generation == s->reset_generation &&
            (mapping->permissions & access) == access &&
            offset >= mapping->gpu_va &&
            offset - mapping->gpu_va <= mapping->length &&
            bytes <= mapping->length - (offset - mapping->gpu_va)) {
            mapping->age = ++s->fast_mapping_clock;
            s->perf.fast_mapping_hits++;
            host_pointer = mapping->host_pointer +
                           (offset - mapping->gpu_va);
            return fast_record_range(s, host_pointer, bytes)
                 ? host_pointer : NULL;
        }
        if (!mapping->valid) {
            if (!free_mapping) {
                free_mapping = mapping;
            }
            continue;
        }
        if (!oldest_mapping || mapping->age < oldest_mapping->age) {
            oldest_mapping = mapping;
        }
    }
    s->perf.fast_mapping_misses++;
    if (s->fast_worker_only) {
        return NULL;
    }
    check_started_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    host_pointer = gpgpu_vm_span(s, offset, bytes, access);
    GPGPUFastOpPerf *perf = fast_active_perf(s);
    if (perf) {
        int64_t elapsed_ns =
            qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - check_started_ns;
        /* A qtest translation can complete inside one host-clock tick.  The
         * operation still happened, so retain it as the smallest observable
         * duration instead of making an executed check indistinguishable
         * from a cache hit. */
        perf->vm_check_ns += MAX(elapsed_ns, 1);
    } else {
        int64_t elapsed_ns =
            qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - check_started_ns;
        s->fast_pending_vm_check_ns += MAX(elapsed_ns, 1);
    }
    if (!host_pointer) {
        return NULL;
    }
    victim = free_mapping ? free_mapping : oldest_mapping;
    g_assert(victim);
    if (!victim->valid) {
        s->fast_mapping_entries++;
    }
    *victim = (GPGPUFastMapping) {
        .valid = true,
        .context_id = context_id,
        .gpu_va = offset,
        .length = bytes,
        .permissions = access,
        .vm_generation = context->generation,
        .reset_generation = s->reset_generation,
        .host_pointer = host_pointer,
        .age = ++s->fast_mapping_clock,
    };
    return fast_record_range(s, host_pointer, bytes) ? host_pointer : NULL;
}
static float *fast_f32_map(GPGPUState *s, uint32_t offset, uint64_t count,
                           uint32_t access)
{
    return count <= UINT64_MAX / sizeof(float)
         ? fast_map(s, offset, count * sizeof(float), access) : NULL;
}
static bool fast_resolve_position(GPGPUState *s, uint32_t inline_position,
                                  uint32_t position_address,
                                  uint32_t *position)
{
    const uint32_t *mapped;
    if (!position_address) {
        *position = inline_position;
        return true;
    }
    mapped = fast_map(s, position_address, sizeof(*mapped),
                      GPGPU_VM_ACCESS_READ);
    if (!mapped) {
        return false;
    }
    *position = *mapped;
    return true;
}
/* Non-Qwen compatibility operators still consume system-context identity
 * offsets.  Their validation nevertheless goes through the mapping cache;
 * Qwen hot operators are progressively pointer-based below. */
static bool fast_range(GPGPUState *s, uint64_t offset, uint64_t bytes)
{
    return fast_map(s, offset, bytes,
                    GPGPU_VM_ACCESS_READ | GPGPU_VM_ACCESS_WRITE) != NULL;
}
static bool fast_f32_range(GPGPUState *s, uint32_t offset, uint64_t count)
{
    return fast_f32_map(s, offset, count,
                        GPGPU_VM_ACCESS_READ |
                        GPGPU_VM_ACCESS_WRITE) != NULL;
}
typedef struct GPGPUFastMetadata {
    uint32_t op;
    uint8_t arg_words;
    bool user_context_safe;
} GPGPUFastMetadata;

#define FAST_META(id, operation, words, safe) \
    [id] = { operation, words, safe }
static const GPGPUFastMetadata fast_metadata[
    GPGPU_FAST_MLP_DOWN_RESIDUAL + 1] = {
    FAST_META(GPGPU_FAST_RMSNORM, GPGPU_FAST_OP_RMSNORM, 8, true),
    FAST_META(GPGPU_FAST_GEMM, GPGPU_FAST_OP_NONE, 8, true),
    FAST_META(GPGPU_FAST_BROADCAST_ADD, GPGPU_FAST_OP_NONE, 8, false),
    FAST_META(GPGPU_FAST_SILU, GPGPU_FAST_OP_NONE, 8, false),
    FAST_META(GPGPU_FAST_VMUL, GPGPU_FAST_OP_NONE, 8, false),
    FAST_META(GPGPU_FAST_ROPE, GPGPU_FAST_OP_ROPE, 8, true),
    FAST_META(GPGPU_FAST_EMBEDDING, GPGPU_FAST_OP_NONE, 8, true),
    FAST_META(GPGPU_FAST_ARGMAX, GPGPU_FAST_OP_ARGMAX, 8, true),
    FAST_META(GPGPU_FAST_QKT_DECODE, GPGPU_FAST_OP_NONE, 8, true),
    FAST_META(GPGPU_FAST_SOFTMAX_DECODE, GPGPU_FAST_OP_NONE, 8, true),
    FAST_META(GPGPU_FAST_PV_DECODE, GPGPU_FAST_OP_NONE, 8, true),
    FAST_META(GPGPU_FAST_MEMCPY, GPGPU_FAST_OP_NONE, 8, false),
    FAST_META(GPGPU_FAST_SWIGLU, GPGPU_FAST_OP_NONE, 8, false),
    FAST_META(GPGPU_FAST_GEMM_BIAS, GPGPU_FAST_OP_NONE, 8, true),
    FAST_META(GPGPU_FAST_QKV_PROJ, GPGPU_FAST_OP_QKV, 16, true),
    FAST_META(GPGPU_FAST_ATTN_DECODE, GPGPU_FAST_OP_ATTENTION, 16, true),
    FAST_META(GPGPU_FAST_KV_APPEND, GPGPU_FAST_OP_NONE, 16, true),
    FAST_META(GPGPU_FAST_GATED_MLP, GPGPU_FAST_OP_GATED_MLP, 16, true),
    FAST_META(GPGPU_FAST_LM_HEAD_ARGMAX, GPGPU_FAST_OP_LM_HEAD, 16, true),
    FAST_META(GPGPU_FAST_MLP_DOWN_RESIDUAL,
              GPGPU_FAST_OP_GATED_MLP, 16, true),
};
#undef FAST_META

static const GPGPUFastMetadata *fast_metadata_for_id(uint32_t id)
{
    return id < ARRAY_SIZE(fast_metadata) && fast_metadata[id].arg_words
         ? &fast_metadata[id] : NULL;
}

static uint32_t fast_op_from_id(uint32_t id)
{
    const GPGPUFastMetadata *metadata = fast_metadata_for_id(id);

    return metadata ? metadata->op : GPGPU_FAST_OP_NONE;
}
/* The original compatibility operators below still interpret their embedded
 * tensor addresses as context-0 physical VRAM offsets.  Do not let a user
 * context turn a valid GPUVA into an unchecked BAR2 host pointer.  All Qwen
 * operators in this allow-list resolve every embedded address through
 * fast_map(), so they are safe with context-tagged GPU virtual addresses and
 * read-only imported BOs. */
static bool fast_user_context_safe(uint32_t id)
{
    const GPGPUFastMetadata *metadata = fast_metadata_for_id(id);

    return metadata && metadata->user_context_safe;
}
static uint32_t fast_op_classify(uint32_t id, const uint32_t *args)
{
    uint32_t op = fast_op_from_id(id);
    if (op != GPGPU_FAST_OP_NONE) {
        return op;
    }
    if (id != GPGPU_FAST_GEMM && id != GPGPU_FAST_GEMM_BIAS) {
        return GPGPU_FAST_OP_NONE;
    }
    switch (args[7]) {
    case GPGPU_FAST_ROLE_O_PROJ:
        return id == GPGPU_FAST_GEMM_BIAS
             ? GPGPU_FAST_OP_O_PROJ : GPGPU_FAST_OP_NONE;
    case GPGPU_FAST_ROLE_DOWN_PROJ:
        return id == GPGPU_FAST_GEMM_BIAS
             ? GPGPU_FAST_OP_DOWN_PROJ : GPGPU_FAST_OP_NONE;
    case GPGPU_FAST_ROLE_LM_HEAD:
        return id == GPGPU_FAST_GEMM
             ? GPGPU_FAST_OP_LM_HEAD : GPGPU_FAST_OP_NONE;
    default:
        return GPGPU_FAST_OP_NONE;
    }
}
static void fast_account_traffic(GPGPUState *s, uint32_t op, uint32_t id,
                                 const uint32_t *args)
{
    GPGPUFastOpPerf *perf;
    uint64_t weight_bytes = 0;
    uint64_t write_bytes = 0;
    if (op >= GPGPU_FAST_OP_COUNT) {
        return;
    }
    perf = &s->perf.fast_ops[op];
    switch (op) {
    case GPGPU_FAST_OP_RMSNORM:
        weight_bytes = (uint64_t)args[3] * sizeof(float);
        write_bytes = (uint64_t)args[3] * sizeof(float);
        break;
    case GPGPU_FAST_OP_QKV: {
        const GPGPUQKVArgs *qkv = (const GPGPUQKVArgs *)args;
        uint64_t output_columns =
            (uint64_t)qkv->q_columns + 2ULL * qkv->kv_columns;
        weight_bytes =
            ((uint64_t)qkv->inner_size * output_columns + output_columns) *
            sizeof(float);
        write_bytes = output_columns * sizeof(float);
        break;
    }
    case GPGPU_FAST_OP_ROPE:
        write_bytes = (uint64_t)args[2] * args[3] * sizeof(float);
        break;
    case GPGPU_FAST_OP_ATTENTION: {
        const GPGPUAttentionArgs *attention =
            (const GPGPUAttentionArgs *)args;
        uint64_t q_heads = s->kernel.grid_dim[0];
        uint64_t live_scores = q_heads *
            ((uint64_t)attention->current_position + 1);
        /* QK writes scores once; softmax overwrites them twice; PV writes
         * one head_dimension vector per Q head. */
        write_bytes = (3ULL * live_scores +
                       q_heads * attention->head_dimension) * sizeof(float);
        break;
    }
    case GPGPU_FAST_OP_O_PROJ:
    case GPGPU_FAST_OP_DOWN_PROJ:
    case GPGPU_FAST_OP_LM_HEAD:
        if (id == GPGPU_FAST_LM_HEAD_ARGMAX) {
            const GPGPULMHeadArgmaxArgs *fused =
                (const GPGPULMHeadArgmaxArgs *)args;
            weight_bytes = (uint64_t)fused->inner_size * fused->columns *
                           sizeof(float);
            write_bytes = sizeof(uint32_t);
        } else {
            weight_bytes = (uint64_t)args[4] * args[5] * sizeof(float);
            write_bytes = (uint64_t)args[3] * args[5] * sizeof(float);
        }
        break;
    case GPGPU_FAST_OP_GATED_MLP: {
        if (id == GPGPU_FAST_MLP_DOWN_RESIDUAL) {
            const GPGPUMLPDownResidualArgs *fused =
                (const GPGPUMLPDownResidualArgs *)args;
            weight_bytes = (2ULL * fused->inner_size *
                            fused->intermediate_size +
                            (uint64_t)fused->intermediate_size *
                            fused->output_size) * sizeof(float);
            write_bytes = (uint64_t)fused->output_size * sizeof(float);
        } else {
            const GPGPUGatedMLPArgs *mlp =
                (const GPGPUGatedMLPArgs *)args;
            weight_bytes = 2ULL * mlp->inner_size * mlp->columns *
                           sizeof(float);
            write_bytes = (uint64_t)mlp->rows * mlp->columns *
                          sizeof(float);
        }
        break;
    }
    case GPGPU_FAST_OP_ARGMAX:
        write_bytes = sizeof(uint32_t);
        break;
    default:
        break;
    }
    perf->weight_read_bytes += weight_bytes;
    perf->intermediate_write_bytes += write_bytes;
}
static int fast_error(GPGPUState *s, uint32_t id)
{
    qemu_log_mask(LOG_GUEST_ERROR,
                  "gpgpu: invalid fast-kernel request id=%u args=0x%lx\n",
                  id, s->kernel.kernel_args);
    s->error_status |= GPGPU_ERR_INVALID_CMD;
    return -1;
}
static int fast_rmsnorm(GPGPUState *s, const uint32_t *args)
{
    uint32_t input_offset = args[0];
    uint32_t output_offset = args[1];
    uint32_t weight_offset = args[2];
    uint32_t dimension = args[3];
    float inverse_dimension = bits_to_float(args[4]);
    float epsilon = bits_to_float(args[5]);
    const float *input;
    float *output;
    const float *weight;
    if (!dimension ||
        !(input = fast_f32_map(s, input_offset, dimension,
                               GPGPU_VM_ACCESS_READ)) ||
        !(output = fast_f32_map(s, output_offset, dimension,
                                GPGPU_VM_ACCESS_WRITE)) ||
        !(weight = fast_f32_map(s, weight_offset, dimension,
                                GPGPU_VM_ACCESS_READ))) {
        return -1;
    }
    float sum = 0.0f;
    for (uint32_t index = 0; index < dimension; index++) {
        sum += input[index] * input[index];
    }
    float scale = 1.0f / sqrtf(sum * inverse_dimension + epsilon);
    for (uint32_t index = 0; index < dimension; index++) {
        output[index] = input[index] * scale * weight[index];
    }
    return 0;
}
typedef struct GPGPUFastGemmWork {
    const float *a_row;
    const float *b;
    float *c_row;
    const float *bias;
    uint32_t inner_size;
    uint32_t columns;
    bool aligned_64;
} GPGPUFastGemmWork;
static bool fast_host_ranges_overlap(const void *first, uint64_t first_bytes,
                                     const void *second,
                                     uint64_t second_bytes)
{
    uintptr_t first_start = (uintptr_t)first;
    uintptr_t second_start = (uintptr_t)second;
    return first_start < second_start + second_bytes &&
           second_start < first_start + first_bytes;
}
static void fast_gemv_tile_scalar(const float *restrict a_row,
                                  const float *restrict b,
                                  float *restrict c_row,
                                  const float *restrict bias,
                                  uint32_t inner_size, uint32_t columns,
                                  uint32_t begin, uint32_t end)
{
    _Alignas(64) float accumulators[FAST_GEMV_TILE_COLUMNS] = { 0 };
    uint32_t count = end - begin;
    for (uint32_t inner = 0; inner < inner_size; inner++) {
        float value = a_row[inner];
        const float *weight = b + (uint64_t)inner * columns + begin;
        for (uint32_t tile = 0; tile < count;
             tile += FAST_GEMV_TILE_COLUMNS) {
            uint32_t tile_end = MIN(count,
                                    tile + FAST_GEMV_TILE_COLUMNS);
            for (uint32_t lane = tile; lane < tile_end; lane++) {
                accumulators[lane] += value * weight[lane];
            }
        }
    }
    for (uint32_t lane = 0; lane < count; lane++) {
        float value = accumulators[lane];
        c_row[begin + lane] = bias ? value + bias[begin + lane] : value;
    }
}
#if GPGPU_FAST_X86_AVX2
static gsize fast_avx2_state;
static bool fast_compact_tiles;
static bool fast_host_has_avx2(void)
{
    if (g_once_init_enter(&fast_avx2_state)) {
        gsize result;
        __builtin_cpu_init();
        result = __builtin_cpu_supports("avx2") ? 2 : 1;
        fast_compact_tiles = g_strcmp0(getenv("TGPU_FAST_TILING"), "compact") == 0;
        g_once_init_leave(&fast_avx2_state, result);
    }
    return fast_avx2_state == 2;
}
/* Called after fast_host_has_avx2() publishes the immutable host option.
 * On some hosts, revisiting adjacent columns earlier helps strided weight
 * reads, especially for vocabulary matrices with rows of at least 64 KiB. */
static uint32_t fast_gemv_k_block(uint32_t columns)
{
    if (!fast_compact_tiles) {
        return FAST_GEMV_K_BLOCK;
    }
    return columns >= 16384 ? 4 : 32;
}

/* Keep 64 output accumulators in eight YMM registers for one K block.
 * Reloading an FP32 partial sum between blocks preserves the addition order
 * of each output. The bias is applied only after all blocks have run. */
__attribute__((target("avx2")))
static void fast_gemv_tile_avx2_64_kblock(
    const float *restrict a_row, const float *restrict b,
    float *restrict c_row, uint32_t columns, uint32_t begin,
    uint32_t k_begin, uint32_t k_end, bool aligned_64)
{
    __m256 acc0;
    __m256 acc1;
    __m256 acc2;
    __m256 acc3;
    __m256 acc4;
    __m256 acc5;
    __m256 acc6;
    __m256 acc7;
    float *partial = c_row + begin;

    if (k_begin == 0) {
        acc0 = acc1 = acc2 = acc3 = _mm256_setzero_ps();
        acc4 = acc5 = acc6 = acc7 = _mm256_setzero_ps();
    } else if (aligned_64) {
        acc0 = _mm256_load_ps(partial);
        acc1 = _mm256_load_ps(partial + 8);
        acc2 = _mm256_load_ps(partial + 16);
        acc3 = _mm256_load_ps(partial + 24);
        acc4 = _mm256_load_ps(partial + 32);
        acc5 = _mm256_load_ps(partial + 40);
        acc6 = _mm256_load_ps(partial + 48);
        acc7 = _mm256_load_ps(partial + 56);
    } else {
        acc0 = _mm256_loadu_ps(partial);
        acc1 = _mm256_loadu_ps(partial + 8);
        acc2 = _mm256_loadu_ps(partial + 16);
        acc3 = _mm256_loadu_ps(partial + 24);
        acc4 = _mm256_loadu_ps(partial + 32);
        acc5 = _mm256_loadu_ps(partial + 40);
        acc6 = _mm256_loadu_ps(partial + 48);
        acc7 = _mm256_loadu_ps(partial + 56);
    }
    for (uint32_t inner = k_begin; inner < k_end; inner++) {
        __m256 input = _mm256_set1_ps(a_row[inner]);
        const float *weight = b + (uint64_t)inner * columns + begin;
#define FAST_ACCUMULATE(slot, offset) \
        slot = _mm256_add_ps(slot, _mm256_mul_ps( \
            input, aligned_64 ? _mm256_load_ps(weight + offset) \
                              : _mm256_loadu_ps(weight + offset)))
        FAST_ACCUMULATE(acc0, 0);
        FAST_ACCUMULATE(acc1, 8);
        FAST_ACCUMULATE(acc2, 16);
        FAST_ACCUMULATE(acc3, 24);
        FAST_ACCUMULATE(acc4, 32);
        FAST_ACCUMULATE(acc5, 40);
        FAST_ACCUMULATE(acc6, 48);
        FAST_ACCUMULATE(acc7, 56);
#undef FAST_ACCUMULATE
    }
    if (aligned_64) {
        _mm256_store_ps(partial, acc0);
        _mm256_store_ps(partial + 8, acc1);
        _mm256_store_ps(partial + 16, acc2);
        _mm256_store_ps(partial + 24, acc3);
        _mm256_store_ps(partial + 32, acc4);
        _mm256_store_ps(partial + 40, acc5);
        _mm256_store_ps(partial + 48, acc6);
        _mm256_store_ps(partial + 56, acc7);
    } else {
        _mm256_storeu_ps(partial, acc0);
        _mm256_storeu_ps(partial + 8, acc1);
        _mm256_storeu_ps(partial + 16, acc2);
        _mm256_storeu_ps(partial + 24, acc3);
        _mm256_storeu_ps(partial + 32, acc4);
        _mm256_storeu_ps(partial + 40, acc5);
        _mm256_storeu_ps(partial + 48, acc6);
        _mm256_storeu_ps(partial + 56, acc7);
    }
}

__attribute__((target("avx2")))
static void fast_gemv_add_bias_avx2(float *restrict output,
                                    const float *restrict bias,
                                    uint32_t begin, uint32_t end,
                                    bool aligned_64)
{
    for (uint32_t column = begin; column < end; column += 8) {
        __m256 value = aligned_64 ? _mm256_load_ps(output + column)
                                  : _mm256_loadu_ps(output + column);
        __m256 addend = aligned_64 ? _mm256_load_ps(bias + column)
                                   : _mm256_loadu_ps(bias + column);
        if (aligned_64) {
            _mm256_store_ps(output + column, _mm256_add_ps(value, addend));
        } else {
            _mm256_storeu_ps(output + column, _mm256_add_ps(value, addend));
        }
    }
}
__attribute__((target("avx2")))
static void fast_gemv_tile_avx2(const float *restrict a_row,
                                const float *restrict b,
                                float *restrict c_row,
                                const float *restrict bias,
                                uint32_t inner_size, uint32_t columns,
                                uint32_t begin, uint32_t end,
                                bool aligned_64)
{
    __m256 accumulators[FAST_GEMV_TILE_COLUMNS / 8];
    _Alignas(64) float tail[8] = { 0 };
    uint32_t count = end - begin;
    uint32_t vectors = count / 8;
    uint32_t vector_columns = vectors * 8;
    for (uint32_t vector = 0; vector < vectors; vector++) {
        accumulators[vector] = _mm256_setzero_ps();
    }
    for (uint32_t inner = 0; inner < inner_size; inner++) {
        __m256 input = _mm256_set1_ps(a_row[inner]);
        const float *weight = b + (uint64_t)inner * columns + begin;
        for (uint32_t vector = 0; vector < vectors; vector++) {
            const float *source = weight + vector * 8;
            __m256 values = aligned_64 ? _mm256_load_ps(source)
                                       : _mm256_loadu_ps(source);
            accumulators[vector] = _mm256_add_ps(
                accumulators[vector], _mm256_mul_ps(input, values));
        }
        for (uint32_t lane = vector_columns; lane < count; lane++) {
            tail[lane - vector_columns] += a_row[inner] * weight[lane];
        }
    }
    for (uint32_t vector = 0; vector < vectors; vector++) {
        float *destination = c_row + begin + vector * 8;
        __m256 value = accumulators[vector];
        if (bias) {
            const float *source = bias + begin + vector * 8;
            __m256 bias_value = aligned_64 ? _mm256_load_ps(source)
                                           : _mm256_loadu_ps(source);
            value = _mm256_add_ps(value, bias_value);
        }
        if (aligned_64) {
            _mm256_store_ps(destination, value);
        } else {
            _mm256_storeu_ps(destination, value);
        }
    }
    for (uint32_t lane = vector_columns; lane < count; lane++) {
        float value = tail[lane - vector_columns];
        c_row[begin + lane] = bias ? value + bias[begin + lane] : value;
    }
}
#else
static bool fast_host_has_avx2(void)
{
    return false;
}
#endif
static void fast_gemm_columns(void *opaque, uint32_t begin, uint32_t end)
{
    GPGPUFastGemmWork *work = opaque;
#if GPGPU_FAST_X86_AVX2
    if (fast_host_has_avx2()) {
        uint32_t full_end = begin +
            ((end - begin) / FAST_GEMV_TILE_COLUMNS) *
            FAST_GEMV_TILE_COLUMNS;
        uint32_t k_block = fast_gemv_k_block(work->columns);

        for (uint32_t k_begin = 0; k_begin < work->inner_size;
             k_begin += k_block) {
            uint32_t k_end = MIN(work->inner_size, k_begin + k_block);
            for (uint32_t tile = begin; tile < full_end;
                 tile += FAST_GEMV_TILE_COLUMNS) {
                fast_gemv_tile_avx2_64_kblock(
                    work->a_row, work->b, work->c_row, work->columns,
                    tile, k_begin, k_end, work->aligned_64);
            }
        }
        if (work->bias && full_end > begin) {
            fast_gemv_add_bias_avx2(work->c_row, work->bias,
                                    begin, full_end, work->aligned_64);
        }
        if (full_end < end) {
            fast_gemv_tile_avx2(
                work->a_row, work->b, work->c_row, work->bias,
                work->inner_size, work->columns, full_end, end,
                work->aligned_64);
        }
        return;
    }
#endif
    for (uint32_t tile_begin = begin; tile_begin < end;
         tile_begin += FAST_GEMV_TILE_COLUMNS) {
        uint32_t tile_end = MIN(end, tile_begin + FAST_GEMV_TILE_COLUMNS);
        fast_gemv_tile_scalar(work->a_row, work->b, work->c_row,
                              work->bias, work->inner_size, work->columns,
                              tile_begin, tile_end);
    }
}
static int fast_gemm_impl(GPGPUState *s, const uint32_t *args,
                          bool add_bias)
{
    uint32_t a_offset = args[0];
    uint32_t b_offset = args[1];
    uint32_t c_offset = args[2];
    uint32_t rows = args[3];
    uint32_t inner_size = args[4];
    uint32_t columns = args[5];
    uint64_t a_count = (uint64_t)rows * inner_size;
    uint64_t b_count = (uint64_t)inner_size * columns;
    uint64_t c_count = (uint64_t)rows * columns;
    uint32_t bias_offset = args[6];
    const float *a;
    const float *b;
    float *c;
    const float *bias = NULL;
    uint64_t a_bytes = a_count * sizeof(float);
    uint64_t b_bytes = b_count * sizeof(float);
    uint64_t c_bytes = c_count * sizeof(float);
    uint64_t bias_bytes = (uint64_t)columns * sizeof(float);
    if (!rows || !inner_size || !columns ||
        !(a = fast_f32_map(s, a_offset, a_count,
                           GPGPU_VM_ACCESS_READ)) ||
        !(b = fast_f32_map(s, b_offset, b_count,
                           GPGPU_VM_ACCESS_READ)) ||
        !(c = fast_f32_map(s, c_offset, c_count,
                           GPGPU_VM_ACCESS_WRITE)) ||
        (add_bias &&
         !(bias = fast_f32_map(s, bias_offset, columns,
                               GPGPU_VM_ACCESS_READ)))) {
        return -1;
    }
    /* The tiled helpers expose a restrict contract to the compiler.  Reject
     * overlapping tensors instead of entering C undefined behaviour or
     * overwriting weights that a later output tile still needs. */
    if (fast_host_ranges_overlap(a, a_bytes, b, b_bytes) ||
        fast_host_ranges_overlap(a, a_bytes, c, c_bytes) ||
        fast_host_ranges_overlap(b, b_bytes, c, c_bytes) ||
        (bias && (fast_host_ranges_overlap(a, a_bytes, bias, bias_bytes) ||
                  fast_host_ranges_overlap(b, b_bytes, bias, bias_bytes) ||
                  fast_host_ranges_overlap(c, c_bytes, bias, bias_bytes)))) {
        return -1;
    }
    for (uint32_t row = 0; row < rows; row++) {
        GPGPUFastGemmWork work = {
            .a_row = a + (uint64_t)row * inner_size,
            .b = b,
            .c_row = c + (uint64_t)row * columns,
            .bias = bias,
            .inner_size = inner_size,
            .columns = columns,
            .aligned_64 = QEMU_IS_ALIGNED((uintptr_t)b, 64) &&
                          QEMU_IS_ALIGNED((uintptr_t)(c +
                              (uint64_t)row * columns), 64) &&
                          (!bias || QEMU_IS_ALIGNED((uintptr_t)bias, 64)) &&
                          QEMU_IS_ALIGNED((uint64_t)columns * sizeof(float),
                                          64),
        };
        fast_parallel_columns(s, columns,
                              (uint64_t)inner_size * columns,
                              fast_gemm_columns, &work);
    }
    return 0;
}
static int fast_gemm(GPGPUState *s, const uint32_t *args)
{
    return fast_gemm_impl(s, args, false);
}
static int fast_gemm_bias(GPGPUState *s, const uint32_t *args)
{
    return fast_gemm_impl(s, args, true);
}
typedef struct GPGPUFastQKVWork {
    GPGPUFastGemmWork projection[3];
    uint32_t q_columns;
    uint32_t kv_columns;
} GPGPUFastQKVWork;

static void fast_qkv_columns(void *opaque, uint32_t begin, uint32_t end)
{
    GPGPUFastQKVWork *work = opaque;
    uint32_t boundaries[4] = {
        0,
        work->q_columns,
        work->q_columns + work->kv_columns,
        work->q_columns + 2U * work->kv_columns,
    };

    for (uint32_t projection = 0; projection < 3; projection++) {
        uint32_t part_begin = MAX(begin, boundaries[projection]);
        uint32_t part_end = MIN(end, boundaries[projection + 1]);

        if (part_begin < part_end) {
            fast_gemm_columns(&work->projection[projection],
                              part_begin - boundaries[projection],
                              part_end - boundaries[projection]);
        }
    }
}

static int fast_qkv_projection(GPGPUState *s, const uint32_t *raw_args)
{
    const GPGPUQKVArgs *args = (const GPGPUQKVArgs *)raw_args;
    const float *input;
    const float *weight[3];
    const float *bias[3];
    float *output[3];
    uint32_t columns[3] = {
        args->q_columns, args->kv_columns, args->kv_columns,
    };
    uint32_t weight_address[3] = {
        args->q_weight, args->k_weight, args->v_weight,
    };
    uint32_t bias_address[3] = {
        args->q_bias, args->k_bias, args->v_bias,
    };
    uint32_t output_address[3] = {
        args->q_output, args->k_output, args->v_output,
    };
    GPGPUFastQKVWork work = {
        .q_columns = args->q_columns,
        .kv_columns = args->kv_columns,
    };

    if (!args->inner_size || !args->q_columns || !args->kv_columns ||
        !(input = fast_f32_map(s, args->input, args->inner_size,
                               GPGPU_VM_ACCESS_READ))) {
        return -1;
    }
    for (uint32_t projection = 0; projection < 3; projection++) {
        weight[projection] = fast_f32_map(
            s, weight_address[projection],
            (uint64_t)args->inner_size * columns[projection],
            GPGPU_VM_ACCESS_READ);
        bias[projection] = fast_f32_map(
            s, bias_address[projection], columns[projection],
            GPGPU_VM_ACCESS_READ);
        output[projection] = fast_f32_map(
            s, output_address[projection], columns[projection],
            GPGPU_VM_ACCESS_WRITE);
        if (!weight[projection] || !bias[projection] ||
            !output[projection]) {
            return -1;
        }
        work.projection[projection] = (GPGPUFastGemmWork) {
            .a_row = input,
            .b = weight[projection],
            .c_row = output[projection],
            .bias = bias[projection],
            .inner_size = args->inner_size,
            .columns = columns[projection],
            .aligned_64 =
                QEMU_IS_ALIGNED((uintptr_t)weight[projection], 64) &&
                QEMU_IS_ALIGNED((uintptr_t)bias[projection], 64) &&
                QEMU_IS_ALIGNED((uintptr_t)output[projection], 64) &&
                QEMU_IS_ALIGNED((uint64_t)columns[projection] *
                                sizeof(float), 64),
        };
    }
    uint32_t total_columns = args->q_columns + 2U * args->kv_columns;
    fast_parallel_columns(s, total_columns,
                          (uint64_t)args->inner_size * total_columns,
                          fast_qkv_columns, &work);
    return 0;
}
static int fast_broadcast_add(GPGPUState *s, const uint32_t *args)
{
    uint32_t x_offset = args[0];
    uint32_t output_offset = args[1];
    uint32_t bias_offset = args[2];
    uint32_t rows = args[3];
    uint32_t columns = args[4];
    uint64_t count = (uint64_t)rows * columns;
    if (!rows || !columns || !fast_f32_range(s, x_offset, count) ||
        !fast_f32_range(s, output_offset, count) ||
        !fast_f32_range(s, bias_offset, columns)) {
        return -1;
    }
    float *x = (float *)(s->vram_ptr + x_offset);
    float *output = (float *)(s->vram_ptr + output_offset);
    float *bias = (float *)(s->vram_ptr + bias_offset);
    for (uint64_t index = 0; index < count; index++) {
        output[index] = x[index] + bias[index % columns];
    }
    return 0;
}
static int fast_silu(GPGPUState *s, const uint32_t *args)
{
    uint32_t input_offset = args[0];
    uint32_t output_offset = args[1];
    uint32_t count = args[2];
    if (!count || !fast_f32_range(s, input_offset, count) ||
        !fast_f32_range(s, output_offset, count)) {
        return -1;
    }
    float *input = (float *)(s->vram_ptr + input_offset);
    float *output = (float *)(s->vram_ptr + output_offset);
    for (uint32_t index = 0; index < count; index++) {
        float value = input[index];
        output[index] = value / (1.0f + expf(-value));
    }
    return 0;
}
static int fast_vmul(GPGPUState *s, const uint32_t *args)
{
    uint32_t a_offset = args[0];
    uint32_t b_offset = args[1];
    uint32_t c_offset = args[2];
    uint32_t count = args[3];
    if (!count || !fast_f32_range(s, a_offset, count) ||
        !fast_f32_range(s, b_offset, count) ||
        !fast_f32_range(s, c_offset, count)) {
        return -1;
    }
    float *a = (float *)(s->vram_ptr + a_offset);
    float *b = (float *)(s->vram_ptr + b_offset);
    float *c = (float *)(s->vram_ptr + c_offset);
    for (uint32_t index = 0; index < count; index++) {
        c[index] = a[index] * b[index];
    }
    return 0;
}
static int fast_swiglu(GPGPUState *s, const uint32_t *args)
{
    uint32_t gate_offset = args[0];
    uint32_t up_offset = args[1];
    uint32_t output_offset = args[2];
    uint32_t count = args[3];
    if (!count || !fast_f32_range(s, gate_offset, count) ||
        !fast_f32_range(s, up_offset, count) ||
        !fast_f32_range(s, output_offset, count)) {
        return -1;
    }
    const float *gate = (const float *)(s->vram_ptr + gate_offset);
    const float *up = (const float *)(s->vram_ptr + up_offset);
    float *output = (float *)(s->vram_ptr + output_offset);
    for (uint32_t index = 0; index < count; index++) {
        float value = gate[index];
        float activated = value / (1.0f + expf(-value));
        output[index] = activated * up[index];
    }
    return 0;
}
/* Fuses gate projection, up projection and SwiGLU while preserving the
 * accumulation order of the three original operators.  Gate/up temporaries
 * live in host scratch memory, so only the final tensor is written to VRAM. */
typedef struct GPGPUFastGatedMLPWork {
    const float *input;
    const float *gate_weight;
    const float *up_weight;
    float *output;
    uint32_t inner_size;
    uint32_t columns;
    bool aligned_64;
} GPGPUFastGatedMLPWork;
static void fast_gated_mlp_tile_scalar(
    const float *restrict input, const float *restrict gate_weight,
    const float *restrict up_weight, float *restrict output,
    uint32_t inner_size, uint32_t columns, uint32_t begin, uint32_t end)
{
    _Alignas(64) float gate[FAST_GEMV_TILE_COLUMNS] = { 0 };
    _Alignas(64) float up[FAST_GEMV_TILE_COLUMNS] = { 0 };
    uint32_t count = end - begin;
    for (uint32_t inner = 0; inner < inner_size; inner++) {
        float value = input[inner];
        const float *gate_row = gate_weight +
                                (uint64_t)inner * columns + begin;
        const float *up_row = up_weight +
                              (uint64_t)inner * columns + begin;
        for (uint32_t tile = 0; tile < count;
             tile += FAST_GATED_MLP_TILE_COLUMNS) {
            uint32_t tile_end = MIN(
                count, tile + FAST_GATED_MLP_TILE_COLUMNS);
            for (uint32_t lane = tile; lane < tile_end; lane++) {
                gate[lane] += value * gate_row[lane];
                up[lane] += value * up_row[lane];
            }
        }
    }
    for (uint32_t lane = 0; lane < count; lane++) {
        float value = gate[lane];
        float activated = value / (1.0f + expf(-value));
        output[begin + lane] = activated * up[lane];
    }
}
static void fast_gated_mlp_block_scalar(
    const float *restrict input, const float *restrict gate_weight,
    const float *restrict up_weight, float *restrict output,
    uint32_t inner_size, uint32_t columns, uint32_t begin, uint32_t end)
{
    _Alignas(64) float gate[FAST_GATED_MLP_BLOCK_COLUMNS] = { 0 };
    _Alignas(64) float up[FAST_GATED_MLP_BLOCK_COLUMNS] = { 0 };
    uint32_t count = end - begin;
    for (uint32_t inner = 0; inner < inner_size; inner++) {
        float value = input[inner];
        const float *gate_row = gate_weight +
                                (uint64_t)inner * columns + begin;
        const float *up_row = up_weight +
                              (uint64_t)inner * columns + begin;
        for (uint32_t lane = 0; lane < count; lane++) {
            gate[lane] += value * gate_row[lane];
            up[lane] += value * up_row[lane];
        }
    }
    for (uint32_t lane = 0; lane < count; lane++) {
        float activated = gate[lane] / (1.0f + expf(-gate[lane]));
        output[begin + lane] = activated * up[lane];
    }
}
#if GPGPU_FAST_X86_AVX2
__attribute__((target("avx2")))
static void fast_gated_mlp_block_avx2(
    const float *restrict input, const float *restrict gate_weight,
    const float *restrict up_weight, float *restrict output,
    uint32_t inner_size, uint32_t columns, uint32_t begin, uint32_t end,
    bool aligned_64)
{
    _Alignas(64) float gate[FAST_GATED_MLP_BLOCK_COLUMNS] = { 0 };
    _Alignas(64) float up[FAST_GATED_MLP_BLOCK_COLUMNS] = { 0 };
    uint32_t count = end - begin;
    uint32_t vectors = count / 8;
    uint32_t vector_columns = vectors * 8;
    for (uint32_t inner = 0; inner < inner_size; inner++) {
        __m256 input_vector = _mm256_set1_ps(input[inner]);
        const float *gate_row = gate_weight +
                                (uint64_t)inner * columns + begin;
        const float *up_row = up_weight +
                              (uint64_t)inner * columns + begin;
        for (uint32_t lane = 0; lane < vector_columns; lane += 8) {
            __m256 gate_value = _mm256_load_ps(gate + lane);
            __m256 up_value = _mm256_load_ps(up + lane);
            __m256 gate_weights = aligned_64
                ? _mm256_load_ps(gate_row + lane)
                : _mm256_loadu_ps(gate_row + lane);
            __m256 up_weights = aligned_64
                ? _mm256_load_ps(up_row + lane)
                : _mm256_loadu_ps(up_row + lane);
            _mm256_store_ps(gate + lane, _mm256_add_ps(
                gate_value, _mm256_mul_ps(input_vector, gate_weights)));
            _mm256_store_ps(up + lane, _mm256_add_ps(
                up_value, _mm256_mul_ps(input_vector, up_weights)));
        }
        for (uint32_t lane = vector_columns; lane < count; lane++) {
            gate[lane] += input[inner] * gate_row[lane];
            up[lane] += input[inner] * up_row[lane];
        }
    }
    for (uint32_t lane = 0; lane < count; lane++) {
        float activated = gate[lane] / (1.0f + expf(-gate[lane]));
        output[begin + lane] = activated * up[lane];
    }
}
__attribute__((target("avx2")))
static void fast_gated_mlp_tile_avx2_32(
    const float *restrict input, const float *restrict gate_weight,
    const float *restrict up_weight, float *restrict output,
    uint32_t inner_size, uint32_t columns, uint32_t begin)
{
    __m256 gate0 = _mm256_setzero_ps();
    __m256 gate1 = _mm256_setzero_ps();
    __m256 gate2 = _mm256_setzero_ps();
    __m256 gate3 = _mm256_setzero_ps();
    __m256 up0 = _mm256_setzero_ps();
    __m256 up1 = _mm256_setzero_ps();
    __m256 up2 = _mm256_setzero_ps();
    __m256 up3 = _mm256_setzero_ps();
    _Alignas(64) float gate[FAST_GATED_MLP_TILE_COLUMNS];
    _Alignas(64) float up[FAST_GATED_MLP_TILE_COLUMNS];
    for (uint32_t inner = 0; inner < inner_size; inner++) {
        __m256 input_vector = _mm256_set1_ps(input[inner]);
        const float *gate_row = gate_weight +
                                (uint64_t)inner * columns + begin;
        const float *up_row = up_weight +
                              (uint64_t)inner * columns + begin;
        gate0 = _mm256_add_ps(gate0, _mm256_mul_ps(
            input_vector, _mm256_load_ps(gate_row)));
        gate1 = _mm256_add_ps(gate1, _mm256_mul_ps(
            input_vector, _mm256_load_ps(gate_row + 8)));
        gate2 = _mm256_add_ps(gate2, _mm256_mul_ps(
            input_vector, _mm256_load_ps(gate_row + 16)));
        gate3 = _mm256_add_ps(gate3, _mm256_mul_ps(
            input_vector, _mm256_load_ps(gate_row + 24)));
        up0 = _mm256_add_ps(up0, _mm256_mul_ps(
            input_vector, _mm256_load_ps(up_row)));
        up1 = _mm256_add_ps(up1, _mm256_mul_ps(
            input_vector, _mm256_load_ps(up_row + 8)));
        up2 = _mm256_add_ps(up2, _mm256_mul_ps(
            input_vector, _mm256_load_ps(up_row + 16)));
        up3 = _mm256_add_ps(up3, _mm256_mul_ps(
            input_vector, _mm256_load_ps(up_row + 24)));
    }
    _mm256_store_ps(gate, gate0);
    _mm256_store_ps(gate + 8, gate1);
    _mm256_store_ps(gate + 16, gate2);
    _mm256_store_ps(gate + 24, gate3);
    _mm256_store_ps(up, up0);
    _mm256_store_ps(up + 8, up1);
    _mm256_store_ps(up + 16, up2);
    _mm256_store_ps(up + 24, up3);
    for (uint32_t lane = 0; lane < FAST_GATED_MLP_TILE_COLUMNS; lane++) {
        float activated = gate[lane] / (1.0f + expf(-gate[lane]));
        output[begin + lane] = activated * up[lane];
    }
}
__attribute__((target("avx2")))
static void fast_gated_mlp_tile_avx2(
    const float *restrict input, const float *restrict gate_weight,
    const float *restrict up_weight, float *restrict output,
    uint32_t inner_size, uint32_t columns, uint32_t begin, uint32_t end,
    bool aligned_64)
{
    __m256 gate_accumulators[FAST_GEMV_TILE_COLUMNS / 8];
    __m256 up_accumulators[FAST_GEMV_TILE_COLUMNS / 8];
    _Alignas(64) float gate[FAST_GEMV_TILE_COLUMNS] = { 0 };
    _Alignas(64) float up[FAST_GEMV_TILE_COLUMNS] = { 0 };
    uint32_t count = end - begin;
    uint32_t vectors = count / 8;
    uint32_t vector_columns = vectors * 8;
    for (uint32_t vector = 0; vector < vectors; vector++) {
        gate_accumulators[vector] = _mm256_setzero_ps();
        up_accumulators[vector] = _mm256_setzero_ps();
    }
    for (uint32_t inner = 0; inner < inner_size; inner++) {
        __m256 input_vector = _mm256_set1_ps(input[inner]);
        const float *gate_row = gate_weight +
                                (uint64_t)inner * columns + begin;
        const float *up_row = up_weight +
                              (uint64_t)inner * columns + begin;
        for (uint32_t vector = 0; vector < vectors; vector++) {
            const float *gate_source = gate_row + vector * 8;
            const float *up_source = up_row + vector * 8;
            __m256 gate_values = aligned_64
                ? _mm256_load_ps(gate_source) : _mm256_loadu_ps(gate_source);
            __m256 up_values = aligned_64
                ? _mm256_load_ps(up_source) : _mm256_loadu_ps(up_source);
            gate_accumulators[vector] = _mm256_add_ps(
                gate_accumulators[vector],
                _mm256_mul_ps(input_vector, gate_values));
            up_accumulators[vector] = _mm256_add_ps(
                up_accumulators[vector],
                _mm256_mul_ps(input_vector, up_values));
        }
        for (uint32_t lane = vector_columns; lane < count; lane++) {
            gate[lane] += input[inner] * gate_row[lane];
            up[lane] += input[inner] * up_row[lane];
        }
    }
    for (uint32_t vector = 0; vector < vectors; vector++) {
        _mm256_store_ps(gate + vector * 8, gate_accumulators[vector]);
        _mm256_store_ps(up + vector * 8, up_accumulators[vector]);
    }
    for (uint32_t lane = 0; lane < count; lane++) {
        float activated = gate[lane] / (1.0f + expf(-gate[lane]));
        output[begin + lane] = activated * up[lane];
    }
}
#endif
static void fast_gated_mlp_columns(void *opaque, uint32_t begin,
                                   uint32_t end)
{
    GPGPUFastGatedMLPWork *work = opaque;
    for (uint32_t tile_begin = begin; tile_begin < end;
         tile_begin += FAST_GATED_MLP_BLOCK_COLUMNS) {
        uint32_t tile_end = MIN(
            end, tile_begin + FAST_GATED_MLP_BLOCK_COLUMNS);
        uint32_t tile_columns = tile_end - tile_begin;
#if GPGPU_FAST_X86_AVX2
        if (fast_host_has_avx2() && tile_columns >= 8) {
            if (tile_columns > FAST_GATED_MLP_TILE_COLUMNS) {
                fast_gated_mlp_block_avx2(
                    work->input, work->gate_weight, work->up_weight,
                    work->output, work->inner_size, work->columns,
                    tile_begin, tile_end, work->aligned_64);
                continue;
            }
            if (work->aligned_64 &&
                tile_columns == FAST_GATED_MLP_TILE_COLUMNS) {
                fast_gated_mlp_tile_avx2_32(
                    work->input, work->gate_weight, work->up_weight,
                    work->output, work->inner_size, work->columns,
                    tile_begin);
                continue;
            }
            fast_gated_mlp_tile_avx2(
                work->input, work->gate_weight, work->up_weight,
                work->output, work->inner_size, work->columns,
                tile_begin, tile_end, work->aligned_64);
            continue;
        }
#endif
        if (tile_columns > FAST_GATED_MLP_TILE_COLUMNS) {
            fast_gated_mlp_block_scalar(
                work->input, work->gate_weight, work->up_weight,
                work->output, work->inner_size, work->columns,
                tile_begin, tile_end);
        } else {
            fast_gated_mlp_tile_scalar(
                work->input, work->gate_weight, work->up_weight,
                work->output, work->inner_size, work->columns,
                tile_begin, tile_end);
        }
    }
}
static int fast_gated_mlp(GPGPUState *s, const uint32_t *raw_args)
{
    const GPGPUGatedMLPArgs *args =
        (const GPGPUGatedMLPArgs *)raw_args;
    uint64_t input_count = (uint64_t)args->rows * args->inner_size;
    uint64_t weight_count = (uint64_t)args->inner_size * args->columns;
    uint64_t output_count = (uint64_t)args->rows * args->columns;
    const float *input;
    const float *gate_weight;
    const float *up_weight;
    float *output;
    if (!args->rows || !args->inner_size || !args->columns ||
        !(input = fast_f32_map(s, args->input, input_count,
                               GPGPU_VM_ACCESS_READ)) ||
        !(gate_weight = fast_f32_map(s, args->gate_weight, weight_count,
                                     GPGPU_VM_ACCESS_READ)) ||
        !(up_weight = fast_f32_map(s, args->up_weight, weight_count,
                                   GPGPU_VM_ACCESS_READ)) ||
        !(output = fast_f32_map(s, args->output, output_count,
                                GPGPU_VM_ACCESS_WRITE))) {
        return -1;
    }
    uint64_t input_bytes = input_count * sizeof(float);
    uint64_t weight_bytes = weight_count * sizeof(float);
    uint64_t output_bytes = output_count * sizeof(float);
    if (fast_host_ranges_overlap(input, input_bytes,
                                 gate_weight, weight_bytes) ||
        fast_host_ranges_overlap(input, input_bytes,
                                 up_weight, weight_bytes) ||
        fast_host_ranges_overlap(input, input_bytes, output, output_bytes) ||
        fast_host_ranges_overlap(gate_weight, weight_bytes,
                                 up_weight, weight_bytes) ||
        fast_host_ranges_overlap(gate_weight, weight_bytes,
                                 output, output_bytes) ||
        fast_host_ranges_overlap(up_weight, weight_bytes,
                                 output, output_bytes)) {
        return -1;
    }
    for (uint32_t row = 0; row < args->rows; row++) {
        GPGPUFastGatedMLPWork work = {
            .input = input + (uint64_t)row * args->inner_size,
            .gate_weight = gate_weight,
            .up_weight = up_weight,
            .output = output + (uint64_t)row * args->columns,
            .inner_size = args->inner_size,
            .columns = args->columns,
            .aligned_64 = QEMU_IS_ALIGNED((uintptr_t)gate_weight, 64) &&
                          QEMU_IS_ALIGNED((uintptr_t)up_weight, 64) &&
                          QEMU_IS_ALIGNED((uintptr_t)(output +
                              (uint64_t)row * args->columns), 64) &&
                          QEMU_IS_ALIGNED((uint64_t)args->columns *
                                          sizeof(float), 64),
        };
        fast_parallel_columns(s, args->columns,
                              (uint64_t)args->inner_size * args->columns * 2,
                              fast_gated_mlp_columns, &work);
    }
    return 0;
}

typedef struct GPGPUFastMLPDownWork {
    GPGPUFastGatedMLPWork gate;
    GPGPUFastGemmWork down;
    float *gate_partial;
    float *up_partial;
    GMutex phase_lock;
    GCond phase_ready;
    uint32_t phase_arrived;
    uint32_t workers;
} GPGPUFastMLPDownWork;

#if GPGPU_FAST_X86_AVX2
/* AVX2 exposes sixteen YMM registers.  A 32-column Gate+Up tile consumes
 * eight accumulators and leaves registers for the broadcast input and loaded
 * weights. Visit a bounded group of rows before moving along the adjacent
 * gate and up columns. */
__attribute__((target("avx2")))
static void fast_gated_pair_tile_avx2_kblock(
    const float *restrict input, const float *restrict gate_weight,
    const float *restrict up_weight, float *restrict gate_partial,
    float *restrict up_partial, uint32_t columns, uint32_t begin,
    uint32_t k_begin, uint32_t k_end, bool aligned_64)
{
    __m256 gate0, gate1, gate2, gate3;
    __m256 up0, up1, up2, up3;

    if (k_begin == 0) {
        gate0 = gate1 = gate2 = gate3 = _mm256_setzero_ps();
        up0 = up1 = up2 = up3 = _mm256_setzero_ps();
    } else {
        gate0 = _mm256_load_ps(gate_partial + begin);
        gate1 = _mm256_load_ps(gate_partial + begin + 8);
        gate2 = _mm256_load_ps(gate_partial + begin + 16);
        gate3 = _mm256_load_ps(gate_partial + begin + 24);
        up0 = _mm256_load_ps(up_partial + begin);
        up1 = _mm256_load_ps(up_partial + begin + 8);
        up2 = _mm256_load_ps(up_partial + begin + 16);
        up3 = _mm256_load_ps(up_partial + begin + 24);
    }
    for (uint32_t inner = k_begin; inner < k_end; inner++) {
        __m256 x = _mm256_set1_ps(input[inner]);
        const float *gate = gate_weight + (uint64_t)inner * columns + begin;
        const float *up = up_weight + (uint64_t)inner * columns + begin;
#define FAST_PAIR_LOAD(base, offset) \
        (aligned_64 ? _mm256_load_ps((base) + (offset)) \
                    : _mm256_loadu_ps((base) + (offset)))
        gate0 = _mm256_add_ps(gate0, _mm256_mul_ps(x, FAST_PAIR_LOAD(gate, 0)));
        gate1 = _mm256_add_ps(gate1, _mm256_mul_ps(x, FAST_PAIR_LOAD(gate, 8)));
        gate2 = _mm256_add_ps(gate2, _mm256_mul_ps(x, FAST_PAIR_LOAD(gate, 16)));
        gate3 = _mm256_add_ps(gate3, _mm256_mul_ps(x, FAST_PAIR_LOAD(gate, 24)));
        up0 = _mm256_add_ps(up0, _mm256_mul_ps(x, FAST_PAIR_LOAD(up, 0)));
        up1 = _mm256_add_ps(up1, _mm256_mul_ps(x, FAST_PAIR_LOAD(up, 8)));
        up2 = _mm256_add_ps(up2, _mm256_mul_ps(x, FAST_PAIR_LOAD(up, 16)));
        up3 = _mm256_add_ps(up3, _mm256_mul_ps(x, FAST_PAIR_LOAD(up, 24)));
#undef FAST_PAIR_LOAD
    }
    _mm256_store_ps(gate_partial + begin, gate0);
    _mm256_store_ps(gate_partial + begin + 8, gate1);
    _mm256_store_ps(gate_partial + begin + 16, gate2);
    _mm256_store_ps(gate_partial + begin + 24, gate3);
    _mm256_store_ps(up_partial + begin, up0);
    _mm256_store_ps(up_partial + begin + 8, up1);
    _mm256_store_ps(up_partial + begin + 16, up2);
    _mm256_store_ps(up_partial + begin + 24, up3);
}
#endif

static void fast_mlp_down_worker(void *opaque, uint32_t begin,
                                 uint32_t end)
{
    GPGPUFastMLPDownWork *work = opaque;
    uint32_t worker = begin;
    uint32_t gate_chunk = ROUND_UP(
        DIV_ROUND_UP(work->gate.columns, work->workers),
        FAST_GEMV_TILE_COLUMNS);
    uint32_t down_chunk = ROUND_UP(
        DIV_ROUND_UP(work->down.columns, work->workers),
        FAST_GEMV_TILE_COLUMNS);
    uint32_t gate_begin = MIN(work->gate.columns, worker * gate_chunk);
    uint32_t gate_end = MIN(work->gate.columns, gate_begin + gate_chunk);
    uint32_t down_begin = MIN(work->down.columns, worker * down_chunk);
    uint32_t down_end = MIN(work->down.columns, down_begin + down_chunk);
    (void)end;

    if (gate_begin < gate_end) {
#if GPGPU_FAST_X86_AVX2
        if (fast_host_has_avx2()) {
            uint32_t full_end = gate_begin +
                ((gate_end - gate_begin) / FAST_GATED_MLP_TILE_COLUMNS) *
                FAST_GATED_MLP_TILE_COLUMNS;
            uint32_t k_block = fast_gemv_k_block(work->gate.columns);

            for (uint32_t k_begin = 0; k_begin < work->gate.inner_size;
                 k_begin += k_block) {
                uint32_t k_end = MIN(work->gate.inner_size, k_begin + k_block);

                for (uint32_t tile = gate_begin; tile < full_end;
                     tile += FAST_GATED_MLP_TILE_COLUMNS) {
                    fast_gated_pair_tile_avx2_kblock(
                        work->gate.input, work->gate.gate_weight,
                        work->gate.up_weight, work->gate_partial,
                        work->up_partial, work->gate.columns, tile,
                        k_begin, k_end, work->gate.aligned_64);
                }
            }
            for (uint32_t column = gate_begin; column < full_end; column++) {
                float gate = work->gate_partial[column];
                work->gate.output[column] =
                    gate / (1.0f + expf(-gate)) * work->up_partial[column];
            }
            if (full_end < gate_end) {
                fast_gated_mlp_tile_scalar(
                    work->gate.input, work->gate.gate_weight,
                    work->gate.up_weight, work->gate.output,
                    work->gate.inner_size, work->gate.columns,
                    full_end, gate_end);
            }
        } else
#endif
        {
            fast_gated_mlp_columns(&work->gate, gate_begin, gate_end);
        }
    }
    g_mutex_lock(&work->phase_lock);
    work->phase_arrived++;
    if (work->phase_arrived == work->workers) {
        g_cond_broadcast(&work->phase_ready);
    } else {
        while (work->phase_arrived != work->workers) {
            g_cond_wait(&work->phase_ready, &work->phase_lock);
        }
    }
    g_mutex_unlock(&work->phase_lock);

    if (down_begin < down_end) {
        fast_gemm_columns(&work->down, down_begin, down_end);
    }
}

static int fast_mlp_down_residual(GPGPUState *s, const uint32_t *raw_args)
{
    const GPGPUMLPDownResidualArgs *args =
        (const GPGPUMLPDownResidualArgs *)raw_args;
    const float *input;
    const float *gate_weight;
    const float *up_weight;
    const float *down_weight;
    const float *residual;
    float *output;
    float *hidden;

    if (!args->inner_size || !args->intermediate_size ||
        !args->output_size ||
        !(input = fast_f32_map(s, args->input, args->inner_size,
                               GPGPU_VM_ACCESS_READ)) ||
        !(gate_weight = fast_f32_map(
            s, args->gate_weight,
            (uint64_t)args->inner_size * args->intermediate_size,
            GPGPU_VM_ACCESS_READ)) ||
        !(up_weight = fast_f32_map(
            s, args->up_weight,
            (uint64_t)args->inner_size * args->intermediate_size,
            GPGPU_VM_ACCESS_READ)) ||
        !(down_weight = fast_f32_map(
            s, args->down_weight,
            (uint64_t)args->intermediate_size * args->output_size,
            GPGPU_VM_ACCESS_READ)) ||
        !(residual = fast_f32_map(s, args->residual, args->output_size,
                                  GPGPU_VM_ACCESS_READ)) ||
        !(output = fast_f32_map(s, args->output, args->output_size,
                                GPGPU_VM_ACCESS_WRITE))) {
        return -1;
    }
    hidden = fast_scratch_reserve(s, 3ULL * args->intermediate_size);
    if (!hidden) {
        return -1;
    }
    GPGPUFastMLPDownWork work = {
        .gate = {
            .input = input,
            .gate_weight = gate_weight,
            .up_weight = up_weight,
            .output = hidden + 2ULL * args->intermediate_size,
            .inner_size = args->inner_size,
            .columns = args->intermediate_size,
            .aligned_64 = QEMU_IS_ALIGNED((uintptr_t)gate_weight, 64) &&
                          QEMU_IS_ALIGNED((uintptr_t)up_weight, 64) &&
                          QEMU_IS_ALIGNED(
                              (uint64_t)args->intermediate_size *
                              sizeof(float), 64),
        },
        .gate_partial = hidden,
        .up_partial = hidden + args->intermediate_size,
        .down = {
            .a_row = hidden + 2ULL * args->intermediate_size,
            .b = down_weight,
            .c_row = output,
            .bias = residual,
            .inner_size = args->intermediate_size,
            .columns = args->output_size,
            .aligned_64 = QEMU_IS_ALIGNED((uintptr_t)down_weight, 64) &&
                          QEMU_IS_ALIGNED((uintptr_t)output, 64) &&
                          QEMU_IS_ALIGNED((uintptr_t)residual, 64) &&
                          QEMU_IS_ALIGNED((uint64_t)args->output_size *
                                          sizeof(float), 64),
        },
        .workers = s->fast_threads,
    };
    g_mutex_init(&work.phase_lock);
    g_cond_init(&work.phase_ready);
    fast_parallel_indexed(s, work.workers, fast_mlp_down_worker, &work);
    g_cond_clear(&work.phase_ready);
    g_mutex_clear(&work.phase_lock);
    return 0;
}
static int fast_rope(GPGPUState *s, const uint32_t *args)
{
    uint32_t vector_offset = args[0];
    uint32_t sincos_offset = args[1];
    uint32_t num_heads = args[2];
    uint32_t head_dimension = args[3];
    uint32_t token_position;
    uint64_t vector_count = (uint64_t)num_heads * head_dimension;
    uint64_t table_count;
    float *vectors;
    const float *table;
    if (!fast_resolve_position(s, args[4], args[5], &token_position) ||
        !num_heads || !head_dimension || (head_dimension & 1) ||
        !(vectors = fast_f32_map(s, vector_offset, vector_count,
                                 GPGPU_VM_ACCESS_READ |
                                 GPGPU_VM_ACCESS_WRITE))) {
        return -1;
    }
    table_count = ((uint64_t)token_position + 1) * head_dimension;
    table = fast_f32_map(s, sincos_offset, table_count,
                         GPGPU_VM_ACCESS_READ);
    if (!table) {
        return -1;
    }
    const float *position =
        table + (uint64_t)token_position * head_dimension;
    uint32_t half = head_dimension / 2;
    for (uint32_t head = 0; head < num_heads; head++) {
        float *vector = vectors + (uint64_t)head * head_dimension;
        for (uint32_t index = 0; index < half; index++) {
            float first = vector[index];
            float second = vector[index + half];
            float cosine = position[index * 2];
            float sine = position[index * 2 + 1];
            vector[index] = first * cosine - second * sine;
            vector[index + half] = first * sine + second * cosine;
        }
    }
    return 0;
}
static int fast_embedding(GPGPUState *s, const uint32_t *args)
{
    uint32_t table_offset = args[0];
    uint32_t token_offset = args[1];
    uint32_t output_offset = args[2];
    uint32_t dimension = args[3];
    const uint32_t *token;
    float *output;
    if (!dimension ||
        !(token = fast_map(s, token_offset, sizeof(*token),
                           GPGPU_VM_ACCESS_READ)) ||
        !(output = fast_f32_map(s, output_offset, dimension,
                                GPGPU_VM_ACCESS_WRITE))) {
        return -1;
    }
    uint32_t token_value = *token;
    uint64_t row_offset = (uint64_t)table_offset +
                          (uint64_t)token_value * dimension * sizeof(float);
    const float *row = fast_f32_map(s, row_offset, dimension,
                                    GPGPU_VM_ACCESS_READ);
    if (!row) {
        return -1;
    }
    memcpy(output, row, (size_t)dimension * sizeof(float));
    return 0;
}
static int fast_argmax(GPGPUState *s, const uint32_t *args)
{
    uint32_t logits_offset = args[0];
    uint32_t count = args[1];
    uint32_t output_offset = args[2];
    const float *logits;
    uint32_t *output;
    if (!count ||
        !(logits = fast_f32_map(s, logits_offset, count,
                                GPGPU_VM_ACCESS_READ)) ||
        !(output = fast_map(s, output_offset, sizeof(*output),
                            GPGPU_VM_ACCESS_WRITE))) {
        return -1;
    }
    float maximum = -INFINITY;
    uint32_t result = UINT32_MAX;
    for (uint32_t index = 0; index < count; index++) {
        if (logits[index] > maximum) {
            maximum = logits[index];
            result = index;
        }
    }
    *output = result;
    return 0;
}
static int fast_lm_head_argmax(GPGPUState *s, const uint32_t *raw_args)
{
    const GPGPULMHeadArgmaxArgs *args =
        (const GPGPULMHeadArgmaxArgs *)raw_args;
    const float *input;
    const float *weight;
    float *logits;
    uint32_t *output;

    if (!args->inner_size || !args->columns ||
        !(input = fast_f32_map(s, args->input, args->inner_size,
                               GPGPU_VM_ACCESS_READ)) ||
        !(weight = fast_f32_map(s, args->weight,
                                (uint64_t)args->inner_size * args->columns,
                                GPGPU_VM_ACCESS_READ)) ||
        !(logits = fast_scratch_reserve(s, args->columns)) ||
        !(output = fast_map(s, args->token_output, sizeof(*output),
                            GPGPU_VM_ACCESS_WRITE))) {
        return -1;
    }
    GPGPUFastGemmWork work = {
        .a_row = input,
        .b = weight,
        .c_row = logits,
        .bias = NULL,
        .inner_size = args->inner_size,
        .columns = args->columns,
        .aligned_64 = QEMU_IS_ALIGNED((uintptr_t)weight, 64) &&
                      QEMU_IS_ALIGNED((uintptr_t)logits, 64) &&
                      QEMU_IS_ALIGNED((uint64_t)args->columns *
                                      sizeof(float), 64),
    };
    fast_parallel_columns(s, args->columns,
                          (uint64_t)args->inner_size * args->columns,
                          fast_gemm_columns, &work);
    float maximum = -INFINITY;
    uint32_t token = UINT32_MAX;
    for (uint32_t column = 0; column < args->columns; column++) {
        if (logits[column] > maximum) {
            maximum = logits[column];
            token = column;
        }
    }
    *output = token;
    return 0;
}
static int fast_qkt_decode(GPGPUState *s, const uint32_t *args)
{
    uint32_t q_offset = args[0];
    uint32_t cache_offset = args[1];
    uint32_t scores_offset = args[2];
    uint32_t current_position = args[3];
    uint32_t max_sequence = args[4];
    uint32_t head_dimension = args[5];
    uint32_t q_per_kv = args[6];
    float scale = bits_to_float(args[7]);
    uint32_t q_heads = s->kernel.grid_dim[0];
    uint32_t kv_heads = q_per_kv ? (q_heads + q_per_kv - 1) / q_per_kv : 0;
    const float *q;
    const float *cache;
    float *scores;
    if (!q_heads || !q_per_kv || !head_dimension ||
        current_position >= max_sequence ||
        !(q = fast_f32_map(s, q_offset,
                           (uint64_t)q_heads * head_dimension,
                           GPGPU_VM_ACCESS_READ)) ||
        !(cache = fast_f32_map(
              s, cache_offset,
              (uint64_t)kv_heads * max_sequence * head_dimension,
              GPGPU_VM_ACCESS_READ)) ||
        !(scores = fast_f32_map(s, scores_offset,
                                (uint64_t)q_heads * max_sequence,
                                GPGPU_VM_ACCESS_WRITE))) {
        return -1;
    }
    for (uint32_t q_head = 0; q_head < q_heads; q_head++) {
        uint32_t kv_head = q_head / q_per_kv;
        const float *q_row = q + (uint64_t)q_head * head_dimension;
        const float *cache_head = cache +
            (uint64_t)kv_head * max_sequence * head_dimension;
        float *score_row = scores + (uint64_t)q_head * max_sequence;
        for (uint32_t position = 0; position <= current_position; position++) {
            const float *cache_row =
                cache_head + (uint64_t)position * head_dimension;
            float sum = 0.0f;
            for (uint32_t index = 0; index < head_dimension; index++) {
                sum += q_row[index] * cache_row[index];
            }
            score_row[position] = sum * scale;
        }
    }
    return 0;
}
static int fast_softmax_decode(GPGPUState *s, const uint32_t *args)
{
    uint32_t scores_offset = args[0];
    uint32_t current_position = args[1];
    uint32_t max_sequence = args[2];
    uint32_t q_heads = s->kernel.grid_dim[0];
    float *scores;
    if (!q_heads || current_position >= max_sequence ||
        !(scores = fast_f32_map(s, scores_offset,
                                (uint64_t)q_heads * max_sequence,
                                GPGPU_VM_ACCESS_READ |
                                GPGPU_VM_ACCESS_WRITE))) {
        return -1;
    }
    for (uint32_t head = 0; head < q_heads; head++) {
        float *row = scores + (uint64_t)head * max_sequence;
        float maximum = -INFINITY;
        float sum = 0.0f;
        for (uint32_t position = 0; position <= current_position; position++) {
            if (row[position] > maximum) {
                maximum = row[position];
            }
        }
        for (uint32_t position = 0; position <= current_position; position++) {
            row[position] = expf(row[position] - maximum);
            sum += row[position];
        }
        for (uint32_t position = 0; position <= current_position; position++) {
            row[position] /= sum;
        }
    }
    return 0;
}
static int fast_pv_decode(GPGPUState *s, const uint32_t *args)
{
    uint32_t probability_offset = args[0];
    uint32_t cache_offset = args[1];
    uint32_t output_offset = args[2];
    uint32_t current_position = args[3];
    uint32_t max_sequence = args[4];
    uint32_t head_dimension = args[5];
    uint32_t q_per_kv = args[6];
    uint32_t q_heads = s->kernel.grid_dim[0];
    uint32_t kv_heads = q_per_kv ? (q_heads + q_per_kv - 1) / q_per_kv : 0;
    const float *probability;
    const float *cache;
    float *output;
    if (!q_heads || !q_per_kv || !head_dimension ||
        current_position >= max_sequence ||
        !(probability = fast_f32_map(
              s, probability_offset, (uint64_t)q_heads * max_sequence,
              GPGPU_VM_ACCESS_READ)) ||
        !(cache = fast_f32_map(
              s, cache_offset,
              (uint64_t)kv_heads * max_sequence * head_dimension,
              GPGPU_VM_ACCESS_READ)) ||
        !(output = fast_f32_map(s, output_offset,
                                (uint64_t)q_heads * head_dimension,
                                GPGPU_VM_ACCESS_WRITE))) {
        return -1;
    }
    for (uint32_t q_head = 0; q_head < q_heads; q_head++) {
        uint32_t kv_head = q_head / q_per_kv;
        const float *probability_row = probability +
            (uint64_t)q_head * max_sequence;
        const float *cache_head = cache +
            (uint64_t)kv_head * max_sequence * head_dimension;
        float *output_row = output + (uint64_t)q_head * head_dimension;
        for (uint32_t index = 0; index < head_dimension; index++) {
            float sum = 0.0f;
            for (uint32_t position = 0; position <= current_position;
                 position++) {
                sum += probability_row[position] *
                       cache_head[(uint64_t)position * head_dimension + index];
            }
            output_row[index] = sum;
        }
    }
    return 0;
}
static int fast_attention_decode(GPGPUState *s, const uint32_t *raw_args)
{
    const GPGPUAttentionArgs *args =
        (const GPGPUAttentionArgs *)raw_args;
    uint32_t current_position;
    if (!fast_resolve_position(s, args->current_position,
                               args->position_address,
                               &current_position)) {
        return -1;
    }
    uint32_t qkt_args[8] = {
        args->q, args->key_cache, args->scores,
        current_position, args->max_sequence,
        args->head_dimension, args->q_per_kv, args->scale_bits,
    };
    uint32_t softmax_args[8] = {
        args->scores, current_position, args->max_sequence,
        0, 0, 0, 0, 0,
    };
    uint32_t pv_args[8] = {
        args->scores, args->value_cache, args->output,
        current_position, args->max_sequence,
        args->head_dimension, args->q_per_kv, 0,
    };
    if (fast_qkt_decode(s, qkt_args) < 0 ||
        fast_softmax_decode(s, softmax_args) < 0 ||
        fast_pv_decode(s, pv_args) < 0) {
        return -1;
    }
    return 0;
}
static int fast_kv_append(GPGPUState *s, const uint32_t *raw_args)
{
    const GPGPUKVAppendArgs *args =
        (const GPGPUKVAppendArgs *)raw_args;
    uint64_t input_count = (uint64_t)args->kv_heads *
                           args->head_dimension;
    uint64_t cache_count = input_count * args->max_sequence;
    const float *key_input;
    const float *value_input;
    float *key_cache;
    float *value_cache;
    uint32_t current_position;
    if (!fast_resolve_position(s, args->current_position,
                               args->position_address,
                               &current_position) ||
        !args->kv_heads || !args->head_dimension ||
        !args->max_sequence ||
        current_position >= args->max_sequence ||
        !(key_input = fast_f32_map(s, args->key_input, input_count,
                                   GPGPU_VM_ACCESS_READ)) ||
        !(value_input = fast_f32_map(s, args->value_input, input_count,
                                     GPGPU_VM_ACCESS_READ)) ||
        !(key_cache = fast_f32_map(s, args->key_cache, cache_count,
                                   GPGPU_VM_ACCESS_WRITE)) ||
        !(value_cache = fast_f32_map(s, args->value_cache, cache_count,
                                     GPGPU_VM_ACCESS_WRITE))) {
        return -1;
    }
    size_t row_bytes = (size_t)args->head_dimension * sizeof(float);
    for (uint32_t head = 0; head < args->kv_heads; head++) {
        uint64_t input_row = (uint64_t)head * args->head_dimension;
        uint64_t cache_row =
            ((uint64_t)head * args->max_sequence +
             current_position) * args->head_dimension;
        memmove(key_cache + cache_row, key_input + input_row, row_bytes);
        memmove(value_cache + cache_row, value_input + input_row, row_bytes);
    }
    return 0;
}
static int fast_memcpy(GPGPUState *s, const uint32_t *args)
{
    uint32_t source_offset = args[0];
    uint32_t destination_offset = args[1];
    uint32_t count = args[2];
    uint64_t bytes = (uint64_t)count * sizeof(uint32_t);
    if (!count || !fast_range(s, source_offset, bytes) ||
        !fast_range(s, destination_offset, bytes)) {
        return -1;
    }
    memmove(s->vram_ptr + destination_offset, s->vram_ptr + source_offset,
            (size_t)bytes);
    return 0;
}

static bool fast_prepare_position(GPGPUState *s, uint32_t inline_position,
                                  uint32_t position_address,
                                  uint32_t *position)
{
    return fast_resolve_position(s, inline_position, position_address,
                                 position);
}

static bool fast_prepare_kernel(GPGPUState *s, bool *inline_eligible)
{
    uint32_t request = s->kernel.shared_mem_size;
    uint32_t id = request & ~GPGPU_FAST_KERNEL_MASK;
    const GPGPUFastMetadata *metadata = fast_metadata_for_id(id);
    uint32_t args[16] = { 0 };
    const uint32_t *mapped_args;
    bool valid = false;

    *inline_eligible = false;

    if (!metadata || !fast_user_context_safe(id)) {
        return false;
    }
    s->fast_async.range_count = 0;
    s->fast_prepare_active = true;
    mapped_args = fast_map(s, s->kernel.kernel_args,
                           metadata->arg_words * sizeof(uint32_t),
                           GPGPU_VM_ACCESS_READ);
    if (!mapped_args) {
        goto out;
    }
    memcpy(args, mapped_args, metadata->arg_words * sizeof(uint32_t));

    switch (id) {
    case GPGPU_FAST_RMSNORM:
        valid = args[3] &&
            fast_f32_map(s, args[0], args[3], GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, args[1], args[3], GPGPU_VM_ACCESS_WRITE) &&
            fast_f32_map(s, args[2], args[3], GPGPU_VM_ACCESS_READ);
        *inline_eligible = valid && args[3] <= 1024;
        break;
    case GPGPU_FAST_GEMM_BIAS: {
        uint64_t a_count = (uint64_t)args[3] * args[4];
        uint64_t b_count = (uint64_t)args[4] * args[5];
        uint64_t c_count = (uint64_t)args[3] * args[5];
        valid = args[3] && args[4] && args[5] &&
            fast_f32_map(s, args[0], a_count, GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, args[1], b_count, GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, args[2], c_count, GPGPU_VM_ACCESS_WRITE) &&
            fast_f32_map(s, args[6], args[5], GPGPU_VM_ACCESS_READ);
        break;
    }
    case GPGPU_FAST_QKV_PROJ: {
        const GPGPUQKVArgs *qkv = (const GPGPUQKVArgs *)args;
        uint32_t columns[3] = {
            qkv->q_columns, qkv->kv_columns, qkv->kv_columns,
        };
        uint32_t weights[3] = {
            qkv->q_weight, qkv->k_weight, qkv->v_weight,
        };
        uint32_t biases[3] = {
            qkv->q_bias, qkv->k_bias, qkv->v_bias,
        };
        uint32_t outputs[3] = {
            qkv->q_output, qkv->k_output, qkv->v_output,
        };
        valid = qkv->inner_size && qkv->q_columns && qkv->kv_columns &&
            fast_f32_map(s, qkv->input, qkv->inner_size,
                         GPGPU_VM_ACCESS_READ);
        for (uint32_t index = 0; valid && index < 3; index++) {
            valid = fast_f32_map(
                        s, weights[index],
                        (uint64_t)qkv->inner_size * columns[index],
                        GPGPU_VM_ACCESS_READ) &&
                    fast_f32_map(s, biases[index], columns[index],
                                 GPGPU_VM_ACCESS_READ) &&
                    fast_f32_map(s, outputs[index], columns[index],
                                 GPGPU_VM_ACCESS_WRITE);
        }
        break;
    }
    case GPGPU_FAST_ROPE: {
        uint32_t position;
        uint64_t vectors = (uint64_t)args[2] * args[3];
        uint64_t table_count;
        valid = args[2] && args[3] && !(args[3] & 1) &&
            fast_prepare_position(s, args[4], args[5], &position);
        table_count = valid ? ((uint64_t)position + 1) * args[3] : 0;
        valid = valid &&
            fast_f32_map(s, args[0], vectors,
                         GPGPU_VM_ACCESS_READ | GPGPU_VM_ACCESS_WRITE) &&
            fast_f32_map(s, args[1], table_count,
                         GPGPU_VM_ACCESS_READ);
        *inline_eligible = valid && vectors <= 1024 &&
            table_count <= (256 * 1024) / sizeof(float);
        break;
    }
    case GPGPU_FAST_EMBEDDING: {
        const uint32_t *token;
        uint64_t row;
        token = fast_map(s, args[1], sizeof(*token), GPGPU_VM_ACCESS_READ);
        row = token ? (uint64_t)args[0] +
                      (uint64_t)*token * args[3] * sizeof(float) : 0;
        valid = args[3] && token &&
            fast_f32_map(s, args[2], args[3], GPGPU_VM_ACCESS_WRITE) &&
            fast_map(s, row, (uint64_t)args[3] * sizeof(float),
                     GPGPU_VM_ACCESS_READ);
        *inline_eligible = valid && args[3] <= 1024;
        break;
    }
    case GPGPU_FAST_ATTN_DECODE: {
        const GPGPUAttentionArgs *attention =
            (const GPGPUAttentionArgs *)args;
        uint32_t position;
        uint32_t q_heads = s->kernel.grid_dim[0];
        uint32_t kv_heads = attention->q_per_kv
                          ? DIV_ROUND_UP(q_heads, attention->q_per_kv) : 0;
        uint64_t cache_count = (uint64_t)kv_heads *
            attention->max_sequence * attention->head_dimension;
        valid = q_heads && kv_heads && attention->head_dimension &&
            fast_prepare_position(s, attention->current_position,
                                  attention->position_address, &position) &&
            position < attention->max_sequence &&
            fast_f32_map(s, attention->q,
                         (uint64_t)q_heads * attention->head_dimension,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, attention->key_cache, cache_count,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, attention->value_cache, cache_count,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, attention->scores,
                         (uint64_t)q_heads * attention->max_sequence,
                         GPGPU_VM_ACCESS_READ | GPGPU_VM_ACCESS_WRITE) &&
            fast_f32_map(s, attention->output,
                         (uint64_t)q_heads * attention->head_dimension,
                         GPGPU_VM_ACCESS_WRITE);
        break;
    }
    case GPGPU_FAST_KV_APPEND: {
        const GPGPUKVAppendArgs *kv = (const GPGPUKVAppendArgs *)args;
        uint32_t position;
        uint64_t input_count = (uint64_t)kv->kv_heads * kv->head_dimension;
        uint64_t cache_count = input_count * kv->max_sequence;
        valid = input_count && kv->max_sequence &&
            fast_prepare_position(s, kv->current_position,
                                  kv->position_address, &position) &&
            position < kv->max_sequence &&
            fast_f32_map(s, kv->key_input, input_count,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, kv->value_input, input_count,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, kv->key_cache, cache_count,
                         GPGPU_VM_ACCESS_WRITE) &&
            fast_f32_map(s, kv->value_cache, cache_count,
                         GPGPU_VM_ACCESS_WRITE);
        *inline_eligible = valid && input_count <= 1024 &&
            cache_count <= (256 * 1024) / sizeof(float);
        break;
    }
    case GPGPU_FAST_LM_HEAD_ARGMAX: {
        const GPGPULMHeadArgmaxArgs *lm =
            (const GPGPULMHeadArgmaxArgs *)args;
        valid = lm->inner_size && lm->columns &&
            fast_f32_map(s, lm->input, lm->inner_size,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, lm->weight,
                         (uint64_t)lm->inner_size * lm->columns,
                         GPGPU_VM_ACCESS_READ) &&
            fast_map(s, lm->token_output, sizeof(uint32_t),
                     GPGPU_VM_ACCESS_WRITE) &&
            fast_scratch_reserve(s->fast_async.shadow, lm->columns);
        break;
    }
    case GPGPU_FAST_MLP_DOWN_RESIDUAL: {
        const GPGPUMLPDownResidualArgs *mlp =
            (const GPGPUMLPDownResidualArgs *)args;
        valid = mlp->inner_size && mlp->intermediate_size &&
            mlp->output_size &&
            fast_f32_map(s, mlp->input, mlp->inner_size,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, mlp->gate_weight,
                         (uint64_t)mlp->inner_size * mlp->intermediate_size,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, mlp->up_weight,
                         (uint64_t)mlp->inner_size * mlp->intermediate_size,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, mlp->down_weight,
                         (uint64_t)mlp->intermediate_size * mlp->output_size,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, mlp->residual, mlp->output_size,
                         GPGPU_VM_ACCESS_READ) &&
            fast_f32_map(s, mlp->output, mlp->output_size,
                         GPGPU_VM_ACCESS_WRITE) &&
            fast_scratch_reserve(s->fast_async.shadow,
                                 3ULL * mlp->intermediate_size);
        break;
    }
    default:
        break;
    }

out:
    s->fast_prepare_active = false;
    if (valid) {
        uint32_t op = fast_op_classify(id, args);
        if (op < GPGPU_FAST_OP_COUNT) {
            s->perf.fast_ops[op].vm_check_ns +=
                s->fast_pending_vm_check_ns;
        }
        s->fast_pending_vm_check_ns = 0;
    } else {
        s->fast_async.range_count = 0;
    }
    return valid;
}

int gpgpu_fast_start_kernel(GPGPUState *s)
{
    GPGPUFastAsync *async = &s->fast_async;
    GPGPUState *shadow;
    uint32_t context_id;
    uint32_t mapping_count = 0;
    bool inline_eligible;

    g_mutex_lock(&async->lock);
    if (async->pending || async->running || async->done) {
        g_mutex_unlock(&async->lock);
        return GPGPU_EXEC_FAILED;
    }
    g_mutex_unlock(&async->lock);
    if (!fast_prepare_kernel(s, &inline_eligible)) {
        int result;

        async->consecutive_inline = 0;
        result = gpgpu_fast_exec_kernel(s);
        return result > 0 ? GPGPU_EXEC_DONE : GPGPU_EXEC_FAILED;
    }
    g_mutex_lock(&async->lock);
    if (async->pending || async->running || async->done) {
        g_mutex_unlock(&async->lock);
        async->range_count = 0;
        return GPGPU_EXEC_FAILED;
    }
    if (inline_eligible && async->consecutive_inline < 8) {
        int result;

        async->consecutive_inline++;
        g_mutex_unlock(&async->lock);
        result = gpgpu_fast_exec_kernel(s);
        async->range_count = 0;
        if (result <= 0) {
            async->consecutive_inline = 0;
        }
        return result > 0 ? GPGPU_EXEC_DONE : GPGPU_EXEC_FAILED;
    }
    async->consecutive_inline = 0;
    shadow = async->shadow;
    context_id = s->kernel.context_id;
    /* The worker may only hit mappings validated by prepare.  Its cache is
     * private, so VM invalidation on the device thread cannot race it. */
    for (uint32_t index = 0; index < shadow->fast_mapping_entries; index++) {
        shadow->fast_mappings[index].valid = false;
    }
    for (uint32_t index = 0; index < GPGPU_FAST_MAPPING_ENTRIES; index++) {
        const GPGPUFastMapping *mapping = &s->fast_mappings[index];

        if (mapping->valid && mapping->context_id == context_id &&
            mapping->vm_generation ==
                s->vm_contexts[context_id].generation &&
            mapping->reset_generation == s->reset_generation) {
            shadow->fast_mappings[mapping_count++] = *mapping;
        }
    }
    shadow->fast_mapping_entries = mapping_count;
    shadow->fast_mapping_clock = s->fast_mapping_clock;
    shadow->kernel = s->kernel;
    shadow->vm_contexts[context_id] = s->vm_contexts[context_id];
    shadow->vram_ptr = s->vram_ptr;
    shadow->vram_size = s->vram_size;
    shadow->reset_generation = s->reset_generation;
    shadow->fast_pool = s->fast_pool;
    shadow->fast_threads = s->fast_threads;
    shadow->fast_active_op = GPGPU_FAST_OP_NONE;
    shadow->fast_prepare_active = false;
    shadow->fast_worker_only = true;
    shadow->fast_pending_vm_check_ns = 0;
    shadow->error_status = 0;
    memset(&shadow->perf, 0, sizeof(shadow->perf));
    async->reset_generation = s->reset_generation;
    async->pending = true;
    g_cond_signal(&async->work_cond);
    g_mutex_unlock(&async->lock);
    return GPGPU_EXEC_RUNNING;
}

int gpgpu_fast_poll_kernel(GPGPUState *s)
{
    GPGPUFastAsync *async = &s->fast_async;
    GPGPUState *shadow;
    int result;

    g_mutex_lock(&async->lock);
    if (async->pending || async->running) {
        g_mutex_unlock(&async->lock);
        return GPGPU_EXEC_RUNNING;
    }
    if (!async->done) {
        g_mutex_unlock(&async->lock);
        return GPGPU_EXEC_FAILED;
    }
    shadow = async->shadow;
    result = async->result;
    async->done = false;
    async->range_count = 0;
    g_mutex_unlock(&async->lock);

    if (async->reset_generation != s->reset_generation) {
        result = -1;
    }
    for (uint32_t op = 0; op < GPGPU_FAST_OP_COUNT; op++) {
        GPGPUFastOpPerf *target = &s->perf.fast_ops[op];
        GPGPUFastOpPerf *source = &shadow->perf.fast_ops[op];
        target->calls += source->calls;
        target->exec_ns += source->exec_ns;
        target->vm_check_ns += source->vm_check_ns;
        target->pool_wait_ns += source->pool_wait_ns;
        target->weight_read_bytes += source->weight_read_bytes;
        target->intermediate_write_bytes +=
            source->intermediate_write_bytes;
    }
    s->perf.fast_mapping_hits += shadow->perf.fast_mapping_hits;
    s->perf.fast_mapping_misses += shadow->perf.fast_mapping_misses;
    s->perf.mlp_fused += shadow->perf.mlp_fused;
    s->perf.vram_bytes_saved += shadow->perf.vram_bytes_saved;
    s->error_status |= shadow->error_status;
    if (s->copy_continuation.active ||
        ((s->copy_ring.ctrl & GPGPU_RING_ENABLE) &&
         s->copy_ring.head != s->copy_ring.tail)) {
        qemu_bh_schedule(s->copy_ring_bh);
    }
    return result > 0 ? GPGPU_EXEC_DONE : GPGPU_EXEC_FAILED;
}

bool gpgpu_fast_copy_conflict(GPGPUState *s, uint64_t offset,
                              uint64_t length)
{
    GPGPUFastAsync *async = &s->fast_async;
    bool conflict = false;

    if (!length || offset > s->vram_size ||
        length > s->vram_size - offset || !async->initialized) {
        return false;
    }
    g_mutex_lock(&async->lock);
    if (async->pending || async->running) {
        uint64_t end = offset + length;
        for (uint32_t index = 0; index < async->range_count; index++) {
            GPGPUFastRange *range = &async->ranges[index];
            if (offset < range->offset + range->length &&
                range->offset < end) {
                conflict = true;
                break;
            }
        }
    }
    g_mutex_unlock(&async->lock);
    return conflict;
}

int gpgpu_fast_exec_kernel(GPGPUState *s)
{
    uint32_t request = s->kernel.shared_mem_size;
    const GPGPUFastMetadata *metadata;
    int64_t started_ns;
    uint32_t op;
    uint32_t id;
    if ((request & GPGPU_FAST_KERNEL_MASK) != GPGPU_FAST_KERNEL_MAGIC) {
        return 0;
    }
    id = request & ~GPGPU_FAST_KERNEL_MASK;
    metadata = fast_metadata_for_id(id);
    if (s->kernel.context_id != 0 && !fast_user_context_safe(id)) {
        return fast_error(s, id);
    }
    op = fast_op_from_id(id);
    s->fast_active_op = op;
    s->fast_pending_vm_check_ns = 0;
    started_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    uint32_t arg_words = metadata ? metadata->arg_words : 8;
    const uint32_t *mapped_args = fast_map(
        s, s->kernel.kernel_args, arg_words * sizeof(uint32_t),
        GPGPU_VM_ACCESS_READ);
    if (!mapped_args) {
        if (op < GPGPU_FAST_OP_COUNT) {
            s->perf.fast_ops[op].calls++;
            s->perf.fast_ops[op].exec_ns +=
                qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - started_ns;
        }
        s->fast_active_op = GPGPU_FAST_OP_NONE;
        return fast_error(s, id);
    }
    uint32_t args_copy[16];
    memcpy(args_copy, mapped_args, arg_words * sizeof(uint32_t));
    const uint32_t *args = args_copy;
    int result;
    op = fast_op_classify(id, args);
    s->fast_active_op = op;
    if (op < GPGPU_FAST_OP_COUNT) {
        s->perf.fast_ops[op].calls++;
        s->perf.fast_ops[op].vm_check_ns +=
            s->fast_pending_vm_check_ns;
    }
    s->fast_pending_vm_check_ns = 0;
    switch (id) {
    case GPGPU_FAST_RMSNORM:
        result = fast_rmsnorm(s, args);
        break;
    case GPGPU_FAST_GEMM:
        result = fast_gemm(s, args);
        break;
    case GPGPU_FAST_BROADCAST_ADD:
        result = fast_broadcast_add(s, args);
        break;
    case GPGPU_FAST_SILU:
        result = fast_silu(s, args);
        break;
    case GPGPU_FAST_VMUL:
        result = fast_vmul(s, args);
        break;
    case GPGPU_FAST_ROPE:
        result = fast_rope(s, args);
        break;
    case GPGPU_FAST_EMBEDDING:
        result = fast_embedding(s, args);
        break;
    case GPGPU_FAST_ARGMAX:
        result = fast_argmax(s, args);
        break;
    case GPGPU_FAST_QKT_DECODE:
        result = fast_qkt_decode(s, args);
        break;
    case GPGPU_FAST_SOFTMAX_DECODE:
        result = fast_softmax_decode(s, args);
        break;
    case GPGPU_FAST_PV_DECODE:
        result = fast_pv_decode(s, args);
        break;
    case GPGPU_FAST_MEMCPY:
        result = fast_memcpy(s, args);
        break;
    case GPGPU_FAST_SWIGLU:
        result = fast_swiglu(s, args);
        break;
    case GPGPU_FAST_GEMM_BIAS:
        result = fast_gemm_bias(s, args);
        break;
    case GPGPU_FAST_QKV_PROJ:
        result = fast_qkv_projection(s, args);
        break;
    case GPGPU_FAST_ATTN_DECODE:
        result = fast_attention_decode(s, args);
        break;
    case GPGPU_FAST_KV_APPEND:
        result = fast_kv_append(s, args);
        break;
    case GPGPU_FAST_GATED_MLP:
        result = fast_gated_mlp(s, args);
        break;
    case GPGPU_FAST_LM_HEAD_ARGMAX:
        result = fast_lm_head_argmax(s, args);
        break;
    case GPGPU_FAST_MLP_DOWN_RESIDUAL:
        result = fast_mlp_down_residual(s, args);
        break;
    default:
        s->fast_active_op = GPGPU_FAST_OP_NONE;
        s->fast_pending_vm_check_ns = 0;
        return fast_error(s, id);
    }
    if (op < GPGPU_FAST_OP_COUNT) {
        s->perf.fast_ops[op].exec_ns +=
            qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - started_ns;
    }
    s->fast_active_op = GPGPU_FAST_OP_NONE;
    s->fast_pending_vm_check_ns = 0;
    if (result < 0) {
        return fast_error(s, id);
    }
    fast_account_traffic(s, op, id, args);
    if (id == GPGPU_FAST_GATED_MLP) {
        const GPGPUGatedMLPArgs *mlp =
            (const GPGPUGatedMLPArgs *)args;
        s->perf.mlp_fused++;
        s->perf.vram_bytes_saved +=
            (uint64_t)mlp->rows * mlp->columns * 16;
    } else if (id == GPGPU_FAST_MLP_DOWN_RESIDUAL) {
        const GPGPUMLPDownResidualArgs *mlp =
            (const GPGPUMLPDownResidualArgs *)args;
        s->perf.mlp_fused++;
        s->perf.vram_bytes_saved +=
            (uint64_t)mlp->intermediate_size * sizeof(float) * 2;
    }
    return 1;
}
