// SPDX-License-Identifier: GPL-2.0
/* Greedy, batch-1 Qwen2-0.5B-Instruct FP32, using the Linux tgpu stack.
 * One card owns all 24 layers or each of six cards owns four consecutive
 * layers. Only a hidden vector crosses a stage boundary, never the KV cache. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "tgpu.h"
#include "abi/gpgpu_abi.h"

enum {
    H = 896, FF = 4864, VOCAB = 151936, LAYERS = 24, SEQ = 128,
    HEADS = 14, KV_HEADS = 2, DIM = H / HEADS, KV = KV_HEADS * DIM,
    EMB_BYTES = VOCAB * H * 4, LAYER_BYTES = 59649536, KV_BYTES = SEQ * KV * 4,
    RMS_INV_D = 0x3a924925, EPS = 0x358637bd, SCALE = 0x3e000000,
    HIDDEN_OFFSET = 65536, CACHE_OFFSET = 2 * HIDDEN_OFFSET,
    MAX_OPS = 9 * LAYERS + 3, MAX_NEW = 48
};
/* <|im_start|>user\n什么是人工智能？<|im_end|>\n<|im_start|>assistant\n */
static const uint32_t standard[] = {
    151644, 872, 198, 99245, 20412, 104455, 11319, 151645, 198, 151644, 77091, 198
};
/* The two historical prompts include the system turn. */
static const uint32_t regression[] = {
    151644, 8948, 198, 2610, 525, 264, 10950, 17847, 13, 151645,
    198, 151644, 872, 198, 108386, 151645, 198, 151644, 77091, 198,
};
static const uint32_t challenge[] = {
    151644, 8948, 198, 2610, 525, 264, 10950, 17847, 13, 151645,
    198, 151644, 872, 198, 14880, 11622, 105321, 104136, 100678,
    101916, 20412, 105681, 9370, 1773, 151645, 198, 151644, 77091, 198,
};
#define LENGTH(a) (sizeof(a) / sizeof((a)[0]))
_Static_assert(LENGTH(challenge) + MAX_NEW <= SEQ, "KV cache capacity");
_Static_assert(MAX_OPS <= TGPU_BATCH_MAX, "batch capacity");
static int unbatched;
#define TRY(call) do { int rc = (call); if (rc) { \
    fprintf(stderr, "%s: %s\n", #call, strerror(-rc)); return rc; } } while (0)

union args {
    uint32_t u[16];
    GPGPUQKVArgs qkv;
    GPGPUAttentionArgs attention;
    GPGPUKVAppendArgs kv;
    GPGPUMLPDownResidualArgs mlp;
    GPGPULMHeadArgmaxArgs head;
};
_Static_assert(sizeof(union args) == 64, "Host Fast argument stride");
_Static_assert((MAX_OPS + 1) * 64 <= HIDDEN_OFFSET, "argument buffer capacity");
struct stage {
    TgpuContext ctx;
    TgpuMemory mem;
    struct tgpu_fast_op ops[MAX_OPS];
    unsigned count;
};

static int prepare(struct stage *s, unsigned card, unsigned cards)
{
    struct tgpu_model model;
    unsigned layers = LAYERS / cards;
    int first = !card, last = card + 1 == cards;
    uint64_t va, bytes = layers * LAYER_BYTES + (first ? EMB_BYTES : 0) +
                         (last ? H * 4 + EMB_BYTES : 0);
    TRY(tgpuContextCreateOnDevice(&s->ctx, card));
    TRY(tgpuMapModel(s->ctx, &model));
    if (model.weights_bytes != bytes || model.sincos_bytes != 524288)
        return -EINVAL;
    TRY(tgpuMalloc(s->ctx, &s->mem, &va, CACHE_OFFSET + 2 * layers * KV_BYTES));

    /* First cache line holds position, input ID and output ID. The remaining
     * slots hold immutable arguments. All addresses are context GPUVAs. */
    union args args[MAX_OPS + 1] = {0};
    uint32_t state = va, a = va + HIDDEN_OFFSET, b = a + 4096, x = b + 4096;
    uint32_t q = x + 4096, k = q + 4096, v = k + 4096;
    uint32_t scores = v + 4096, w = model.weights;
    /* Scores are local scratch. The fused MLP uses the host worker pool. */
    _Static_assert(6 * 4096 + HEADS * SEQ * 4 <= HIDDEN_OFFSET, "scratch size");
#define ADD(kernel, fast, blocks, ...) do { \
    if (s->count >= MAX_OPS) return -E2BIG; \
    s->ops[s->count] = (struct tgpu_fast_op){GPU_KERNEL_##kernel, GPGPU_FAST_##fast, \
                                             blocks, (s->count + 1) * 64}; \
    s->count++; \
    args[s->count] = (union args){__VA_ARGS__}; \
} while (0)
    if (first) {
        ADD(EMBEDDING_LOOKUP, EMBEDDING, 1, .u = {w, state + 4, a, H, H / 32});
        w += EMB_BYTES;
    }
    /* FP32 offsets follow scripts/model/dump_weights.py, relative to this shard. */
    for (unsigned l = 0; l < layers; l++, w += LAYER_BYTES) {
        uint32_t key = va + CACHE_OFFSET + l * KV_BYTES, value = key + layers * KV_BYTES;
        ADD(RMSNORM, RMSNORM, 1, .u = {a, x, w, H, RMS_INV_D, EPS});
        ADD(GEMM, QKV_PROJ, HEADS, .qkv = {
            .input = x, .inner_size = H, .q_columns = H, .kv_columns = KV,
            .q_weight = w + 3584,    .q_bias = w + 3214848, .q_output = q,
            .k_weight = w + 3218432, .k_bias = w + 3677184, .k_output = k,
            .v_weight = w + 3677696, .v_bias = w + 4136448, .v_output = v,
        });
        ADD(ROPE, ROPE, 1, .u = {q, model.sincos, HEADS, DIM, 0, state});
        ADD(ROPE, ROPE, 1, .u = {k, model.sincos, KV_HEADS, DIM, 0, state});
        ADD(MEMCPY_DEV, KV_APPEND, 1, .kv = {
            .key_input = k, .value_input = v, .key_cache = key, .value_cache = value,
            .max_sequence = SEQ, .kv_heads = KV_HEADS, .head_dimension = DIM,
            .position_address = state,
        });
        ADD(QKT_DECODE, ATTN_DECODE, HEADS, .attention = {
            .q = q, .key_cache = key, .value_cache = value, .scores = scores,
            .output = x, .max_sequence = SEQ, .head_dimension = DIM,
            .q_per_kv = HEADS / KV_HEADS, .scale_bits = SCALE, .position_address = state,
        });
        ADD(GEMM, GEMM_BIAS, H / 32, .u = {x, w + 4136960, b, 1, H, H, a, GPGPU_FAST_ROLE_O_PROJ});
        ADD(RMSNORM, RMSNORM, 1, .u = {b, x, w + 7348224, H, RMS_INV_D, EPS});
        ADD(GEMM, MLP_DOWN_RESIDUAL, FF / 32, .mlp = {
            .input = x, .gate_weight = w + 7351808, .up_weight = w + 24784384,
            .down_weight = w + 42216960, .residual = b, .output = a,
            .inner_size = H, .intermediate_size = FF, .output_size = H,
        });
    }
    if (last) {
        ADD(RMSNORM, RMSNORM, 1, .u = {a, x, w, H, RMS_INV_D, EPS});
        ADD(GEMM, LM_HEAD_ARGMAX, VOCAB / 32, .head = {
            .input = x, .weight = w + H * 4, .token_output = state + 8,
            .inner_size = H, .columns = VOCAB,
        });
    }
#undef ADD
    return tgpuMemcpy(s->ctx, s->mem, 0, args, (s->count + 1) * sizeof(*args),
                      TGPU_MEMCPY_HOST_TO_DEVICE);
}

static int forward(struct stage *stages, unsigned cards, uint32_t pos, uint32_t token,
                   uint32_t *next)
{
    uint32_t state[] = {pos, token, UINT32_MAX};
    float hidden[H];
    for (unsigned i = 0; i < cards; i++) {
        struct stage *s = stages + i;
        int last = i + 1 == cards;
        unsigned count = s->count - (last && !next ? 2 : 0);
        TRY(tgpuMemcpy(s->ctx, s->mem, 0, state, sizeof(state), TGPU_MEMCPY_HOST_TO_DEVICE));
        if (i)
            TRY(tgpuMemcpy(s->ctx, s->mem, HIDDEN_OFFSET, hidden, sizeof(hidden),
                           TGPU_MEMCPY_HOST_TO_DEVICE));
        if (!unbatched) {
            TRY(tgpuLaunchFastBatchAsync(s->ctx, NULL, s->mem, s->ops, count));
        } else {
            for (unsigned j = 0; j < count; j++) {
                const struct tgpu_fast_op *op = s->ops + j;
                uint32_t grid[] = {op->blocks, 1, 1}, block[] = {32, 1, 1};
                /* The software FIFO holds 128 submissions. */
                if (j && !(j % 96))
                    TRY(tgpuStreamSynchronize(s->ctx, NULL));
                TRY(tgpuLaunchKernel(s->ctx, NULL, op->kernel_id, s->mem, op->arg_offset,
                                     grid, block, GPGPU_FAST_KERNEL_MAGIC | op->selector));
            }
        }
        /* Synchronous copies drain the same FIFO, including its compute work. */
        if (!last)
            TRY(tgpuMemcpy(s->ctx, s->mem, HIDDEN_OFFSET, hidden, sizeof(hidden),
                           TGPU_MEMCPY_DEVICE_TO_HOST));
        else if (next) {
            TRY(tgpuMemcpy(s->ctx, s->mem, 8, next, sizeof(*next), TGPU_MEMCPY_DEVICE_TO_HOST));
            if (*next >= VOCAB)
                return -ERANGE;
        } else
            TRY(tgpuStreamSynchronize(s->ctx, NULL));
    }
    return 0;
}

/* An invalid entry in the second IB must reject the entire list before
 * ringing the first doorbell. Use a private stream for the expected error. */
static int check_batch_rejection(struct stage *s)
{
    struct tgpu_fast_op ops[GPGPU_IB_MAX_COMMANDS + 1];
    struct tgpu_perf before, after;
    TgpuStream stream;

    for (unsigned i = 0; i < LENGTH(ops); i++)
        ops[i] = s->ops[0];
    ops[GPGPU_IB_MAX_COMMANDS].arg_offset = 1;
    TRY(tgpuGetPerf(s->ctx, &before));
    TRY(tgpuStreamCreate(s->ctx, &stream));
    int rc = tgpuLaunchFastBatchAsync(s->ctx, stream, s->mem, ops, LENGTH(ops));
    int status = tgpuStreamDestroy(s->ctx, stream);
    TRY(tgpuGetPerf(s->ctx, &after));
    if (rc || status != -EINVAL || after.doorbells != before.doorbells ||
        after.fast != before.fast)
        return -EIO;
    puts("QWEN_BATCH rejected malformed second IB before submission");
    return 0;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        exit(1);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int counters(struct stage *stages, unsigned cards, struct tgpu_perf *total)
{
    *total = (struct tgpu_perf){0};
    for (unsigned i = 0; i < cards; i++) {
        struct tgpu_perf p;
        TRY(tgpuGetPerf(stages[i].ctx, &p));
        total->fast += p.fast;
        total->doorbells += p.doorbells;
        total->exec_ns += p.exec_ns;
    }
    return 0;
}

static int bench(struct stage *stages, unsigned cards, const char *profile)
{
    const uint32_t *prompt = standard;
    unsigned inputs = LENGTH(standard), limit = 32;
    struct tgpu_perf before, after;
    uint32_t ids[MAX_NEW], warmup;
    if (!strcmp(profile, "challenge")) {
        prompt = challenge;
        inputs = LENGTH(challenge);
        limit = MAX_NEW;
    } else if (!strcmp(profile, "regression")) {
        prompt = regression;
        inputs = LENGTH(regression);
        limit = 8;
    } else if (strcmp(profile, "standard")) {
        return -EINVAL;
    }
    for (unsigned i = 0; i < cards; i++)
        TRY(prepare(stages + i, i, cards));
    if (!unbatched)
        TRY(check_batch_rejection(stages));
    /* Start over at position 0: it overwrites the only warmup KV entry. */
    TRY(forward(stages, cards, 0, prompt[0], &warmup));
    TRY(counters(stages, cards, &before));
    uint64_t start = now_ns();
    for (unsigned i = 0; i < inputs; i++)
        TRY(forward(stages, cards, i, prompt[i],
                    (prompt != standard || i + 1 == inputs) ? ids : NULL));
    uint64_t first = now_ns();
    unsigned n = 1;
    while (n < limit && ids[n - 1] != 151645 && ids[n - 1] != 151643) {
        TRY(forward(stages, cards, inputs + n - 1, ids[n - 1], &ids[n]));
        n++;
    }
    uint64_t end = now_ns();
    TRY(counters(stages, cards, &after));
    uint64_t ops = (inputs + n - 1) * MAX_OPS - (prompt == standard ? 2 * (inputs - 1) : 0);
    printf("QWEN_PERF profile=%s submit=%s fast=%llu doorbells=%llu exec_ns=%llu\n",
           profile, unbatched ? "single" : "batch",
           (unsigned long long)(after.fast - before.fast),
           (unsigned long long)(after.doorbells - before.doorbells),
           (unsigned long long)(after.exec_ns - before.exec_ns));
    if (after.fast - before.fast != ops || n < 2 || first <= start || end <= first)
        return -ERANGE;
    printf("QWEN cards=%u input=%u generated=%u prefill_ns=%llu decode_ns=%llu\n",
           cards, inputs, n, (unsigned long long)(first - start), (unsigned long long)(end - first));
    printf("QWEN_IDS");
    for (unsigned i = 0; i < n; i++)
        printf(" %u", ids[i]);
    puts("");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 4 || (strcmp(argv[1], "1") && strcmp(argv[1], "6")) ||
        (argc == 4 && strcmp(argv[3], "single") && strcmp(argv[3], "batch")))
        return 2;
    unbatched = argc == 4 && !strcmp(argv[3], "single");
    unsigned cards = atoi(argv[1]);
    struct stage stages[6] = {0};
    int ret = bench(stages, cards, argc >= 3 ? argv[2] : "standard");
    for (unsigned i = 0; i < cards; i++)
        if (stages[i].ctx)
            tgpuContextDestroy(stages[i].ctx);
    if (ret)
        fprintf(stderr, "Qwen failed: %s\n", strerror(-ret));
    return !!ret;
}
