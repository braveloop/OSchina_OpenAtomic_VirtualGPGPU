#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"

#include "gpgpu.h"

#include <math.h>
#include <stdint.h>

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
}

/* Split independent output columns only.  Each column still accumulates the
 * inner dimension in its original order, so parallel execution does not
 * change the FP32 reduction order or the generated token stream. */
static void fast_parallel_columns(GPGPUState *s, uint32_t columns,
                                  uint64_t work, GPGPUFastRangeFn fn,
                                  void *opaque)
{
    enum { FAST_MAX_JOBS = 32, FAST_MIN_COLUMNS = 256 };
    GPGPUFastJob jobs[FAST_MAX_JOBS];
    GPGPUFastBatch batch;
    uint32_t job_count;
    uint32_t chunk;

    if (!s->fast_pool || work < 262144 || columns < FAST_MIN_COLUMNS * 2) {
        fn(opaque, 0, columns);
        return;
    }

    job_count = MIN(s->fast_threads,
                    DIV_ROUND_UP(columns, FAST_MIN_COLUMNS));
    job_count = MIN(job_count, (uint32_t)FAST_MAX_JOBS);
    chunk = DIV_ROUND_UP(columns, job_count);
    job_count = DIV_ROUND_UP(columns, chunk);

    g_mutex_init(&batch.lock);
    g_cond_init(&batch.done);
    batch.fn = fn;
    batch.opaque = opaque;
    batch.pending = job_count;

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

static bool fast_range(GPGPUState *s, uint64_t offset, uint64_t bytes)
{
    return offset <= UINT32_MAX &&
           gpgpu_vm_span(s, offset, bytes,
                         GPGPU_VM_ACCESS_READ | GPGPU_VM_ACCESS_WRITE);
}

static bool fast_f32_range(GPGPUState *s, uint32_t offset, uint64_t count)
{
    return count <= UINT64_MAX / sizeof(float) &&
           fast_range(s, offset, count * sizeof(float));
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

    if (!dimension || !fast_f32_range(s, input_offset, dimension) ||
        !fast_f32_range(s, output_offset, dimension) ||
        !fast_f32_range(s, weight_offset, dimension)) {
        return -1;
    }

    float *input = (float *)(s->vram_ptr + input_offset);
    float *output = (float *)(s->vram_ptr + output_offset);
    float *weight = (float *)(s->vram_ptr + weight_offset);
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
} GPGPUFastGemmWork;

static void fast_gemm_columns(void *opaque, uint32_t begin, uint32_t end)
{
    GPGPUFastGemmWork *work = opaque;

    memset(work->c_row + begin, 0, (size_t)(end - begin) * sizeof(float));
    for (uint32_t inner = 0; inner < work->inner_size; inner++) {
        float value = work->a_row[inner];
        const float *b_row = work->b + (uint64_t)inner * work->columns;
        for (uint32_t column = begin; column < end; column++) {
            work->c_row[column] += value * b_row[column];
        }
    }
    if (work->bias) {
        for (uint32_t column = begin; column < end; column++) {
            work->c_row[column] += work->bias[column];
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

    if (!rows || !inner_size || !columns ||
        !fast_f32_range(s, a_offset, a_count) ||
        !fast_f32_range(s, b_offset, b_count) ||
        !fast_f32_range(s, c_offset, c_count) ||
        (add_bias && !fast_f32_range(s, bias_offset, columns))) {
        return -1;
    }

    const float *a = (const float *)(s->vram_ptr + a_offset);
    const float *b = (const float *)(s->vram_ptr + b_offset);
    float *c = (float *)(s->vram_ptr + c_offset);
    const float *bias = add_bias ?
        (const float *)(s->vram_ptr + bias_offset) : NULL;

    for (uint32_t row = 0; row < rows; row++) {
        GPGPUFastGemmWork work = {
            .a_row = a + (uint64_t)row * inner_size,
            .b = b,
            .c_row = c + (uint64_t)row * columns,
            .bias = bias,
            .inner_size = inner_size,
            .columns = columns,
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
    float *gate;
    float *up;
    float *output;
    uint32_t inner_size;
    uint32_t columns;
} GPGPUFastGatedMLPWork;

static void fast_gated_mlp_columns(void *opaque, uint32_t begin,
                                   uint32_t end)
{
    GPGPUFastGatedMLPWork *work = opaque;

    memset(work->gate + begin, 0, (size_t)(end - begin) * sizeof(float));
    memset(work->up + begin, 0, (size_t)(end - begin) * sizeof(float));
    for (uint32_t inner = 0; inner < work->inner_size; inner++) {
        float value = work->input[inner];
        const float *weight_row = work->gate_weight +
                                  (uint64_t)inner * work->columns;
        for (uint32_t column = begin; column < end; column++) {
            work->gate[column] += value * weight_row[column];
        }
    }
    for (uint32_t inner = 0; inner < work->inner_size; inner++) {
        float value = work->input[inner];
        const float *weight_row = work->up_weight +
                                  (uint64_t)inner * work->columns;
        for (uint32_t column = begin; column < end; column++) {
            work->up[column] += value * weight_row[column];
        }
    }
    for (uint32_t column = begin; column < end; column++) {
        float value = work->gate[column];
        float activated = value / (1.0f + expf(-value));
        work->output[column] = activated * work->up[column];
    }
}

static int fast_gated_mlp(GPGPUState *s, const uint32_t *raw_args)
{
    const GPGPUGatedMLPArgs *args =
        (const GPGPUGatedMLPArgs *)raw_args;
    uint64_t input_count = (uint64_t)args->rows * args->inner_size;
    uint64_t weight_count = (uint64_t)args->inner_size * args->columns;
    uint64_t output_count = (uint64_t)args->rows * args->columns;
    float *gate;
    float *up;

    if (!args->rows || !args->inner_size || !args->columns ||
        !fast_f32_range(s, args->input, input_count) ||
        !fast_f32_range(s, args->gate_weight, weight_count) ||
        !fast_f32_range(s, args->up_weight, weight_count) ||
        !fast_f32_range(s, args->output, output_count)) {
        return -1;
    }

    gate = g_try_new0(float, args->columns);
    up = g_try_new0(float, args->columns);
    if (!gate || !up) {
        g_free(gate);
        g_free(up);
        return -1;
    }

    const float *input = (const float *)(s->vram_ptr + args->input);
    const float *gate_weight =
        (const float *)(s->vram_ptr + args->gate_weight);
    const float *up_weight =
        (const float *)(s->vram_ptr + args->up_weight);
    float *output = (float *)(s->vram_ptr + args->output);

    for (uint32_t row = 0; row < args->rows; row++) {
        GPGPUFastGatedMLPWork work = {
            .input = input + (uint64_t)row * args->inner_size,
            .gate_weight = gate_weight,
            .up_weight = up_weight,
            .gate = gate,
            .up = up,
            .output = output + (uint64_t)row * args->columns,
            .inner_size = args->inner_size,
            .columns = args->columns,
        };
        fast_parallel_columns(s, args->columns,
                              (uint64_t)args->inner_size * args->columns * 2,
                              fast_gated_mlp_columns, &work);
    }

    g_free(gate);
    g_free(up);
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

    if (!num_heads || !head_dimension || (head_dimension & 1) ||
        !fast_f32_range(s, vector_offset, vector_count) ||
        !fast_f32_range(s, sincos_offset, table_count)) {
        return -1;
    }

    float *vectors = (float *)(s->vram_ptr + vector_offset);
    float *table = (float *)(s->vram_ptr + sincos_offset);
    float *position = table + (uint64_t)token_position * head_dimension;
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

    if (!count || !fast_f32_range(s, logits_offset, count) ||
        !fast_range(s, output_offset, sizeof(uint32_t))) {
        return -1;
    }

    float *logits = (float *)(s->vram_ptr + logits_offset);
    float maximum = -INFINITY;
    uint32_t result = UINT32_MAX;
    for (uint32_t index = 0; index < count; index++) {
        if (logits[index] > maximum) {
            maximum = logits[index];
            result = index;
        }
    }
    *(uint32_t *)(s->vram_ptr + output_offset) = result;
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

    if (!q_heads || !q_per_kv || !head_dimension ||
        current_position >= max_sequence ||
        !fast_f32_range(s, q_offset, (uint64_t)q_heads * head_dimension) ||
        !fast_f32_range(s, cache_offset,
                        (uint64_t)kv_heads * max_sequence * head_dimension) ||
        !fast_f32_range(s, scores_offset,
                        (uint64_t)q_heads * max_sequence)) {
        return -1;
    }

    float *q = (float *)(s->vram_ptr + q_offset);
    float *cache = (float *)(s->vram_ptr + cache_offset);
    float *scores = (float *)(s->vram_ptr + scores_offset);
    for (uint32_t q_head = 0; q_head < q_heads; q_head++) {
        uint32_t kv_head = q_head / q_per_kv;
        float *q_row = q + (uint64_t)q_head * head_dimension;
        float *cache_head = cache +
                            (uint64_t)kv_head * max_sequence * head_dimension;
        float *score_row = scores + (uint64_t)q_head * max_sequence;
        for (uint32_t position = 0; position <= current_position; position++) {
            float *cache_row = cache_head +
                               (uint64_t)position * head_dimension;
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

    if (!q_heads || current_position >= max_sequence ||
        !fast_f32_range(s, scores_offset,
                        (uint64_t)q_heads * max_sequence)) {
        return -1;
    }

    float *scores = (float *)(s->vram_ptr + scores_offset);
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

    if (!q_heads || !q_per_kv || !head_dimension ||
        current_position >= max_sequence ||
        !fast_f32_range(s, probability_offset,
                        (uint64_t)q_heads * max_sequence) ||
        !fast_f32_range(s, cache_offset,
                        (uint64_t)kv_heads * max_sequence * head_dimension) ||
        !fast_f32_range(s, output_offset,
                        (uint64_t)q_heads * head_dimension)) {
        return -1;
    }

    float *probability = (float *)(s->vram_ptr + probability_offset);
    float *cache = (float *)(s->vram_ptr + cache_offset);
    float *output = (float *)(s->vram_ptr + output_offset);
    for (uint32_t q_head = 0; q_head < q_heads; q_head++) {
        uint32_t kv_head = q_head / q_per_kv;
        float *probability_row = probability +
                                 (uint64_t)q_head * max_sequence;
        float *cache_head = cache +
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

    uint32_t id = request & ~GPGPU_FAST_KERNEL_MASK;
    uint32_t arg_words =
        (id == GPGPU_FAST_QKV_PROJ ||
         id == GPGPU_FAST_ATTN_DECODE ||
         id == GPGPU_FAST_KV_APPEND ||
         id == GPGPU_FAST_GATED_MLP) ? 16 : 8;
    if (!fast_range(s, s->kernel.kernel_args,
                    arg_words * sizeof(uint32_t))) {
        return fast_error(s, id);
    }
    uint32_t args_copy[16];
    if (!gpgpu_vm_read(s, s->kernel.kernel_args, args_copy,
                       arg_words * sizeof(uint32_t),
                       GPGPU_VM_ACCESS_READ)) {
        return fast_error(s, id);
    }
    const uint32_t *args = args_copy;
    int result;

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
        return fast_error(s, id);
    }

    if (result < 0) {
        return fast_error(s, id);
    }
    if (id == GPGPU_FAST_GATED_MLP) {
        const GPGPUGatedMLPArgs *mlp =
            (const GPGPUGatedMLPArgs *)args;
        s->perf.mlp_fused++;
        s->perf.vram_bytes_saved +=
            (uint64_t)mlp->rows * mlp->columns * 16;
    }
    return 1;
}
