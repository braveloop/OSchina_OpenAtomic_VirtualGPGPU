#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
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

void gpgpu_fast_init(GPGPUState *s)
{
    g_autoptr(GError) error = NULL;

    s->fast_active_op = GPGPU_FAST_OP_NONE;
    gpgpu_fast_mapping_reset(s);
    if (s->fast_threads < 2) {
        return;
    }
    s->fast_threads = MIN(s->fast_threads, 32U);
    s->fast_pool = g_thread_pool_new(fast_pool_worker, NULL,
                                     s->fast_threads, TRUE, &error);
    if (!s->fast_pool) {
        warn_report("gpgpu: cannot create fast-kernel pool: %s; "
                    "falling back to one thread",
                    error ? error->message : "unknown error");
        s->fast_threads = 1;
    }
}

void gpgpu_fast_cleanup(GPGPUState *s)
{
    if (s->fast_pool) {
        g_thread_pool_free(s->fast_pool, FALSE, TRUE);
        s->fast_pool = NULL;
    }
    gpgpu_fast_mapping_reset(s);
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
    /* Keep small projections out of the pool.  The two higher tiers match
     * the Qwen decode hotspots: GatedMLP is large enough for eight jobs and
     * LM Head has enough independent columns to keep sixteen jobs useful. */
    if (work < 262144 || columns < FAST_GEMV_MIN_COLUMNS_PER_JOB * 2) {
        return 1;
    }
    if (work >= 32ULL * 1024 * 1024 && columns >= 4096) {
        return 16;
    }
    if (work >= 4ULL * 1024 * 1024 && columns >= 2048) {
        return 8;
    }
    return 4;
}

static void fast_parallel_columns(GPGPUState *s, uint32_t columns,
                                  uint64_t work, GPGPUFastRangeFn fn,
                                  void *opaque)
{
    enum { FAST_MAX_JOBS = 16 };
    GPGPUFastJob jobs[FAST_MAX_JOBS];
    GPGPUFastBatch batch;
    uint32_t worker_target;
    uint32_t job_count;
    uint32_t chunk;
    int64_t wait_started_ns;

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

    g_mutex_init(&batch.lock);
    g_cond_init(&batch.done);
    batch.fn = fn;
    batch.opaque = opaque;
    batch.pending = job_count;
    wait_started_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);

    for (uint32_t index = 0; index < job_count; index++) {
        g_autoptr(GError) error = NULL;

        jobs[index].batch = &batch;
        jobs[index].begin = index * chunk;
        jobs[index].end = MIN(columns, jobs[index].begin + chunk);
        if (!g_thread_pool_push(s->fast_pool, &jobs[index], &error)) {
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
            qemu_clock_get_ns(QEMU_CLOCK_HOST) - wait_started_ns;
    }
    g_cond_clear(&batch.done);
    g_mutex_clear(&batch.lock);
}

static inline float bits_to_float(uint32_t bits)
{
    union {
        uint32_t bits;
        float value;
    } converted = { .bits = bits };
    return converted.value;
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
            return mapping->host_pointer + (offset - mapping->gpu_va);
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
    check_started_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    host_pointer = gpgpu_vm_span(s, offset, bytes, access);
    GPGPUFastOpPerf *perf = fast_active_perf(s);
    if (perf) {
        int64_t elapsed_ns =
            qemu_clock_get_ns(QEMU_CLOCK_HOST) - check_started_ns;

        /* A qtest translation can complete inside one host-clock tick.  The
         * operation still happened, so retain it as the smallest observable
         * duration instead of making an executed check indistinguishable
         * from a cache hit. */
        perf->vm_check_ns += MAX(elapsed_ns, 1);
    } else {
        int64_t elapsed_ns =
            qemu_clock_get_ns(QEMU_CLOCK_HOST) - check_started_ns;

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
    return host_pointer;
}

static float *fast_f32_map(GPGPUState *s, uint32_t offset, uint64_t count,
                           uint32_t access)
{
    return count <= UINT64_MAX / sizeof(float)
         ? fast_map(s, offset, count * sizeof(float), access) : NULL;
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

static uint32_t fast_op_from_id(uint32_t id)
{
    switch (id) {
    case GPGPU_FAST_RMSNORM:
        return GPGPU_FAST_OP_RMSNORM;
    case GPGPU_FAST_QKV_PROJ:
        return GPGPU_FAST_OP_QKV;
    case GPGPU_FAST_ROPE:
        return GPGPU_FAST_OP_ROPE;
    case GPGPU_FAST_ATTN_DECODE:
        return GPGPU_FAST_OP_ATTENTION;
    case GPGPU_FAST_GATED_MLP:
        return GPGPU_FAST_OP_GATED_MLP;
    case GPGPU_FAST_ARGMAX:
        return GPGPU_FAST_OP_ARGMAX;
    default:
        return GPGPU_FAST_OP_NONE;
    }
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

static void fast_account_traffic(GPGPUState *s, uint32_t op,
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
        weight_bytes = (uint64_t)args[4] * args[5] * sizeof(float);
        write_bytes = (uint64_t)args[3] * args[5] * sizeof(float);
        break;
    case GPGPU_FAST_OP_GATED_MLP: {
        const GPGPUGatedMLPArgs *mlp =
            (const GPGPUGatedMLPArgs *)args;

        weight_bytes = 2ULL * mlp->inner_size * mlp->columns *
                       sizeof(float);
        write_bytes = (uint64_t)mlp->rows * mlp->columns * sizeof(float);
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

static void fast_gemv_block_scalar(const float *restrict a_row,
                                   const float *restrict b,
                                   float *restrict c_row,
                                   const float *restrict bias,
                                   uint32_t inner_size, uint32_t columns,
                                   uint32_t begin, uint32_t end)
{
    _Alignas(64) float accumulators[FAST_GEMV_BLOCK_COLUMNS] = { 0 };
    uint32_t count = end - begin;

    for (uint32_t inner = 0; inner < inner_size; inner++) {
        float value = a_row[inner];
        const float *weight = b + (uint64_t)inner * columns + begin;

        for (uint32_t lane = 0; lane < count; lane++) {
            accumulators[lane] += value * weight[lane];
        }
    }
    for (uint32_t lane = 0; lane < count; lane++) {
        float value = accumulators[lane];

        c_row[begin + lane] = bias ? value + bias[begin + lane] : value;
    }
}

#if GPGPU_FAST_X86_AVX2
static gsize fast_avx2_state;

static bool fast_host_has_avx2(void)
{
    if (g_once_init_enter(&fast_avx2_state)) {
        gsize result;

        __builtin_cpu_init();
        result = __builtin_cpu_supports("avx2") ? 2 : 1;
        g_once_init_leave(&fast_avx2_state, result);
    }
    return fast_avx2_state == 2;
}

/* Deliberately use separate multiply and add instructions.  The project is
 * built with -ffp-contract=off, and avoiding _mm256_fmadd_ps keeps the same
 * one-rounding-per-multiply plus one-rounding-per-add contract as the old
 * scalar inner loop while still processing eight adjacent outputs at once. */
__attribute__((target("avx2")))
static void fast_gemv_block_avx2(const float *restrict a_row,
                                 const float *restrict b,
                                 float *restrict c_row,
                                 const float *restrict bias,
                                 uint32_t inner_size, uint32_t columns,
                                 uint32_t begin, uint32_t end,
                                 bool aligned_64)
{
    _Alignas(64) float accumulators[FAST_GEMV_BLOCK_COLUMNS] = { 0 };
    uint32_t count = end - begin;
    uint32_t vectors = count / 8;
    uint32_t vector_columns = vectors * 8;

    for (uint32_t inner = 0; inner < inner_size; inner++) {
        __m256 input = _mm256_set1_ps(a_row[inner]);
        const float *weight = b + (uint64_t)inner * columns + begin;

        for (uint32_t tile = 0; tile < vector_columns;
             tile += FAST_GEMV_TILE_COLUMNS) {
            uint32_t tile_end = MIN(vector_columns,
                                    tile + FAST_GEMV_TILE_COLUMNS);

            for (uint32_t lane = tile; lane < tile_end; lane += 8) {
                float *accumulator = accumulators + lane;
                const float *source = weight + lane;
                __m256 previous = _mm256_load_ps(accumulator);
                __m256 values = aligned_64 ? _mm256_load_ps(source)
                                           : _mm256_loadu_ps(source);

                _mm256_store_ps(accumulator, _mm256_add_ps(
                    previous, _mm256_mul_ps(input, values)));
            }
        }
        for (uint32_t lane = vector_columns; lane < count; lane++) {
            accumulators[lane] += a_row[inner] * weight[lane];
        }
    }
    for (uint32_t vector = 0; vector < vectors; vector++) {
        float *destination = c_row + begin + vector * 8;
        __m256 value = _mm256_load_ps(accumulators + vector * 8);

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
        float value = accumulators[lane];

        c_row[begin + lane] = bias ? value + bias[begin + lane] : value;
    }
}

__attribute__((target("avx2")))
static void fast_gemv_tile_avx2_64(const float *restrict a_row,
                                   const float *restrict b,
                                   float *restrict c_row,
                                   const float *restrict bias,
                                   uint32_t inner_size, uint32_t columns,
                                   uint32_t begin)
{
    __m256 acc0 = _mm256_setzero_ps();
    __m256 acc1 = _mm256_setzero_ps();
    __m256 acc2 = _mm256_setzero_ps();
    __m256 acc3 = _mm256_setzero_ps();
    __m256 acc4 = _mm256_setzero_ps();
    __m256 acc5 = _mm256_setzero_ps();
    __m256 acc6 = _mm256_setzero_ps();
    __m256 acc7 = _mm256_setzero_ps();

    for (uint32_t inner = 0; inner < inner_size; inner++) {
        __m256 input = _mm256_set1_ps(a_row[inner]);
        const float *weight = b + (uint64_t)inner * columns + begin;

        acc0 = _mm256_add_ps(acc0,
                             _mm256_mul_ps(input, _mm256_load_ps(weight)));
        acc1 = _mm256_add_ps(acc1,
                             _mm256_mul_ps(input, _mm256_load_ps(weight + 8)));
        acc2 = _mm256_add_ps(acc2,
                             _mm256_mul_ps(input, _mm256_load_ps(weight + 16)));
        acc3 = _mm256_add_ps(acc3,
                             _mm256_mul_ps(input, _mm256_load_ps(weight + 24)));
        acc4 = _mm256_add_ps(acc4,
                             _mm256_mul_ps(input, _mm256_load_ps(weight + 32)));
        acc5 = _mm256_add_ps(acc5,
                             _mm256_mul_ps(input, _mm256_load_ps(weight + 40)));
        acc6 = _mm256_add_ps(acc6,
                             _mm256_mul_ps(input, _mm256_load_ps(weight + 48)));
        acc7 = _mm256_add_ps(acc7,
                             _mm256_mul_ps(input, _mm256_load_ps(weight + 56)));
    }
    if (bias) {
        const float *bias_tile = bias + begin;

        acc0 = _mm256_add_ps(acc0, _mm256_load_ps(bias_tile));
        acc1 = _mm256_add_ps(acc1, _mm256_load_ps(bias_tile + 8));
        acc2 = _mm256_add_ps(acc2, _mm256_load_ps(bias_tile + 16));
        acc3 = _mm256_add_ps(acc3, _mm256_load_ps(bias_tile + 24));
        acc4 = _mm256_add_ps(acc4, _mm256_load_ps(bias_tile + 32));
        acc5 = _mm256_add_ps(acc5, _mm256_load_ps(bias_tile + 40));
        acc6 = _mm256_add_ps(acc6, _mm256_load_ps(bias_tile + 48));
        acc7 = _mm256_add_ps(acc7, _mm256_load_ps(bias_tile + 56));
    }
    _mm256_store_ps(c_row + begin, acc0);
    _mm256_store_ps(c_row + begin + 8, acc1);
    _mm256_store_ps(c_row + begin + 16, acc2);
    _mm256_store_ps(c_row + begin + 24, acc3);
    _mm256_store_ps(c_row + begin + 32, acc4);
    _mm256_store_ps(c_row + begin + 40, acc5);
    _mm256_store_ps(c_row + begin + 48, acc6);
    _mm256_store_ps(c_row + begin + 56, acc7);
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

    for (uint32_t block_begin = begin; block_begin < end;
         block_begin += FAST_GEMV_BLOCK_COLUMNS) {
        uint32_t block_end = MIN(end,
                                 block_begin + FAST_GEMV_BLOCK_COLUMNS);
        uint32_t block_columns = block_end - block_begin;

#if GPGPU_FAST_X86_AVX2
        if (fast_host_has_avx2() && block_columns >= 8) {
            if (block_columns > FAST_GEMV_TILE_COLUMNS) {
                fast_gemv_block_avx2(
                    work->a_row, work->b, work->c_row, work->bias,
                    work->inner_size, work->columns, block_begin, block_end,
                    work->aligned_64);
                continue;
            }
            if (work->aligned_64 &&
                block_columns == FAST_GEMV_TILE_COLUMNS) {
                fast_gemv_tile_avx2_64(
                    work->a_row, work->b, work->c_row, work->bias,
                    work->inner_size, work->columns, block_begin);
                continue;
            }
            fast_gemv_tile_avx2(work->a_row, work->b, work->c_row,
                                 work->bias, work->inner_size,
                                 work->columns, block_begin, block_end,
                                 work->aligned_64);
            continue;
        }
#endif
        if (block_columns > FAST_GEMV_TILE_COLUMNS) {
            fast_gemv_block_scalar(
                work->a_row, work->b, work->c_row, work->bias,
                work->inner_size, work->columns, block_begin, block_end);
        } else {
            fast_gemv_tile_scalar(
                work->a_row, work->b, work->c_row, work->bias,
                work->inner_size, work->columns, block_begin, block_end);
        }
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

static int fast_qkv_projection(GPGPUState *s, const uint32_t *raw_args)
{
    const GPGPUQKVArgs *args = (const GPGPUQKVArgs *)raw_args;
    uint32_t q_args[8] = {
        args->input, args->q_weight, args->q_output, 1,
        args->inner_size, args->q_columns, args->q_bias, 0,
    };
    uint32_t k_args[8] = {
        args->input, args->k_weight, args->k_output, 1,
        args->inner_size, args->kv_columns, args->k_bias, 0,
    };
    uint32_t v_args[8] = {
        args->input, args->v_weight, args->v_output, 1,
        args->inner_size, args->kv_columns, args->v_bias, 0,
    };

    if (!args->inner_size || !args->q_columns || !args->kv_columns ||
        fast_gemm_impl(s, q_args, true) < 0 ||
        fast_gemm_impl(s, k_args, true) < 0 ||
        fast_gemm_impl(s, v_args, true) < 0) {
        return -1;
    }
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

        for (uint32_t tile = 0; tile < vector_columns;
             tile += FAST_GATED_MLP_TILE_COLUMNS) {
            uint32_t tile_end = MIN(
                vector_columns, tile + FAST_GATED_MLP_TILE_COLUMNS);

            for (uint32_t lane = tile; lane < tile_end; lane += 8) {
                float *gate_accumulator = gate + lane;
                float *up_accumulator = up + lane;
                const float *gate_source = gate_row + lane;
                const float *up_source = up_row + lane;
                __m256 gate_value = _mm256_load_ps(gate_accumulator);
                __m256 up_value = _mm256_load_ps(up_accumulator);
                __m256 gate_weights = aligned_64
                    ? _mm256_load_ps(gate_source)
                    : _mm256_loadu_ps(gate_source);
                __m256 up_weights = aligned_64
                    ? _mm256_load_ps(up_source)
                    : _mm256_loadu_ps(up_source);

                _mm256_store_ps(gate_accumulator, _mm256_add_ps(
                    gate_value, _mm256_mul_ps(
                        input_vector, gate_weights)));
                _mm256_store_ps(up_accumulator, _mm256_add_ps(
                    up_value, _mm256_mul_ps(input_vector, up_weights)));
            }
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

    for (uint32_t block_begin = begin; block_begin < end;
         block_begin += FAST_GATED_MLP_BLOCK_COLUMNS) {
        uint32_t block_end = MIN(
            end, block_begin + FAST_GATED_MLP_BLOCK_COLUMNS);
        uint32_t block_columns = block_end - block_begin;

#if GPGPU_FAST_X86_AVX2
        if (fast_host_has_avx2() && block_columns >= 8) {
            if (block_columns > FAST_GATED_MLP_TILE_COLUMNS) {
                fast_gated_mlp_block_avx2(
                    work->input, work->gate_weight, work->up_weight,
                    work->output, work->inner_size, work->columns,
                    block_begin, block_end, work->aligned_64);
                continue;
            }
            if (work->aligned_64 &&
                block_columns == FAST_GATED_MLP_TILE_COLUMNS) {
                fast_gated_mlp_tile_avx2_32(
                    work->input, work->gate_weight, work->up_weight,
                    work->output, work->inner_size, work->columns,
                    block_begin);
                continue;
            }
            fast_gated_mlp_tile_avx2(
                work->input, work->gate_weight, work->up_weight,
                work->output, work->inner_size, work->columns,
                block_begin, block_end, work->aligned_64);
            continue;
        }
#endif
        if (block_columns > FAST_GATED_MLP_TILE_COLUMNS) {
            fast_gated_mlp_block_scalar(
                work->input, work->gate_weight, work->up_weight,
                work->output, work->inner_size, work->columns,
                block_begin, block_end);
        } else {
            fast_gated_mlp_tile_scalar(
                work->input, work->gate_weight, work->up_weight,
                work->output, work->inner_size, work->columns,
                block_begin, block_end);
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

static int fast_rope(GPGPUState *s, const uint32_t *args)
{
    uint32_t vector_offset = args[0];
    uint32_t sincos_offset = args[1];
    uint32_t num_heads = args[2];
    uint32_t head_dimension = args[3];
    uint32_t token_position = args[4];
    uint64_t vector_count = (uint64_t)num_heads * head_dimension;
    uint64_t table_count = ((uint64_t)token_position + 1) * head_dimension;
    float *vectors;
    const float *table;

    if (!num_heads || !head_dimension || (head_dimension & 1) ||
        !(vectors = fast_f32_map(s, vector_offset, vector_count,
                                 GPGPU_VM_ACCESS_READ |
                                 GPGPU_VM_ACCESS_WRITE)) ||
        !(table = fast_f32_map(s, sincos_offset, table_count,
                               GPGPU_VM_ACCESS_READ))) {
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

    if (!dimension || !fast_range(s, token_offset, sizeof(uint32_t)) ||
        !fast_f32_range(s, output_offset, dimension)) {
        return -1;
    }
    uint32_t token = *(uint32_t *)(s->vram_ptr + token_offset);
    uint64_t row_offset = (uint64_t)table_offset +
                          (uint64_t)token * dimension * sizeof(float);
    if (!fast_range(s, row_offset, (uint64_t)dimension * sizeof(float))) {
        return -1;
    }
    memcpy(s->vram_ptr + output_offset, s->vram_ptr + row_offset,
           (size_t)dimension * sizeof(float));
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
    uint32_t qkt_args[8] = {
        args->q, args->key_cache, args->scores,
        args->current_position, args->max_sequence,
        args->head_dimension, args->q_per_kv, args->scale_bits,
    };
    uint32_t softmax_args[8] = {
        args->scores, args->current_position, args->max_sequence,
        0, 0, 0, 0, 0,
    };
    uint32_t pv_args[8] = {
        args->scores, args->value_cache, args->output,
        args->current_position, args->max_sequence,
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

    if (!args->kv_heads || !args->head_dimension ||
        !args->max_sequence ||
        args->current_position >= args->max_sequence ||
        !fast_f32_range(s, args->key_input, input_count) ||
        !fast_f32_range(s, args->value_input, input_count) ||
        !fast_f32_range(s, args->key_cache, cache_count) ||
        !fast_f32_range(s, args->value_cache, cache_count)) {
        return -1;
    }

    const float *key_input =
        (const float *)(s->vram_ptr + args->key_input);
    const float *value_input =
        (const float *)(s->vram_ptr + args->value_input);
    float *key_cache = (float *)(s->vram_ptr + args->key_cache);
    float *value_cache = (float *)(s->vram_ptr + args->value_cache);
    size_t row_bytes = (size_t)args->head_dimension * sizeof(float);

    for (uint32_t head = 0; head < args->kv_heads; head++) {
        uint64_t input_row = (uint64_t)head * args->head_dimension;
        uint64_t cache_row =
            ((uint64_t)head * args->max_sequence +
             args->current_position) * args->head_dimension;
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

int gpgpu_fast_exec_kernel(GPGPUState *s)
{
    uint32_t request = s->kernel.shared_mem_size;
    int64_t started_ns;
    uint32_t op;
    uint32_t id;

    if ((request & GPGPU_FAST_KERNEL_MASK) != GPGPU_FAST_KERNEL_MAGIC) {
        return 0;
    }

    /* The host-equivalent fast path currently consumes system-context
     * identity mappings.  User contexts use the RV32 path until every host
     * operator has a scatter-safe VM implementation.  This is a capability
     * boundary, not a physical-address bypass: all spans below are validated
     * through the same page walker and context-tagged TLB. */
    if (s->kernel.context_id != 0) {
        return fast_error(s, request & ~GPGPU_FAST_KERNEL_MASK);
    }

    id = request & ~GPGPU_FAST_KERNEL_MASK;
    op = fast_op_from_id(id);
    s->fast_active_op = op;
    s->fast_pending_vm_check_ns = 0;
    started_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    uint32_t arg_words =
        (id == GPGPU_FAST_QKV_PROJ ||
         id == GPGPU_FAST_ATTN_DECODE ||
         id == GPGPU_FAST_KV_APPEND ||
         id == GPGPU_FAST_GATED_MLP) ? 16 : 8;
    const uint32_t *mapped_args = fast_map(
        s, s->kernel.kernel_args, arg_words * sizeof(uint32_t),
        GPGPU_VM_ACCESS_READ);
    if (!mapped_args) {
        if (op < GPGPU_FAST_OP_COUNT) {
            s->perf.fast_ops[op].calls++;
            s->perf.fast_ops[op].exec_ns +=
                qemu_clock_get_ns(QEMU_CLOCK_HOST) - started_ns;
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
    default:
        s->fast_active_op = GPGPU_FAST_OP_NONE;
        s->fast_pending_vm_check_ns = 0;
        return fast_error(s, id);
    }

    if (op < GPGPU_FAST_OP_COUNT) {
        s->perf.fast_ops[op].exec_ns +=
            qemu_clock_get_ns(QEMU_CLOCK_HOST) - started_ns;
    }
    s->fast_active_op = GPGPU_FAST_OP_NONE;
    s->fast_pending_vm_check_ns = 0;
    if (result < 0) {
        return fast_error(s, id);
    }
    fast_account_traffic(s, op, args);
    if (id == GPGPU_FAST_GATED_MLP) {
        const GPGPUGatedMLPArgs *mlp =
            (const GPGPUGatedMLPArgs *)args;
        s->perf.mlp_fused++;
        s->perf.vram_bytes_saved +=
            (uint64_t)mlp->rows * mlp->columns * 16;
    }
    return 1;
}
