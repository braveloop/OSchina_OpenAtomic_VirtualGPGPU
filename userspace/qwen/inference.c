// SPDX-License-Identifier: GPL-2.0
/* Greedy, batch-1 Qwen2-0.5B-Instruct FP32, using the Linux tgpu stack.
 * One card owns all 24 layers or each of six cards owns four consecutive
 * layers. Only a hidden vector crosses a stage boundary, never the KV cache. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "qwen.h"

enum {
    H = 896, FF = 4864, VOCAB = 151936, LAYERS = 24,
    HEADS = 14, KV_HEADS = 2, DIM = H / HEADS, KV = KV_HEADS * DIM,
    EMB_BYTES = VOCAB * H * 4, LAYER_BYTES = 59649536,
    RMS_INV_D = 0x3a924925, EPS = 0x358637bd, SCALE = 0x3e000000,
    HIDDEN_OFFSET = 65536,
    FULL_BYTES = 2ULL * EMB_BYTES + LAYERS * LAYER_BYTES + H * 4
};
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
_Static_assert(MAX_OPS <= TGPU_BATCH_MAX, "batch capacity");

static int prepare(struct stage *s, unsigned card, unsigned cards)
{
    struct tgpu_model model;
    unsigned layers = LAYERS / cards;
    unsigned kv_bytes = s->sequence * KV * 4;
    unsigned scratch = 6 * 4096 + HEADS * s->sequence * 4;
    unsigned cache = HIDDEN_OFFSET + (scratch + 65535) / 65536 * 65536;
    int first = !card, last = card + 1 == cards;
    uint64_t va, bytes = layers * LAYER_BYTES + (first ? EMB_BYTES : 0) +
                         (last ? H * 4 + EMB_BYTES : 0);
    TRY(tgpuContextCreateOnDevice(&s->ctx, card));
    TRY(tgpuMapModel(s->ctx, &model));
    /* In the shell the first shard is the prefix of the full card-0 mapping.
     * Cards 1..5 always require their exact four-layer slices. */
    if (first && cards == 6 && model.weights_bytes == FULL_BYTES)
        bytes = FULL_BYTES;
    if (model.weights_bytes != bytes || model.sincos_bytes != 524288)
        return -EINVAL;
    TRY(tgpuMalloc(s->ctx, &s->mem, &va, cache + 2 * layers * kv_bytes));

    /* First cache line holds position, input ID and output ID. The remaining
     * slots hold immutable arguments. All addresses are context GPUVAs. */
    union args args[MAX_OPS + 1] = {0};
    uint32_t state = va, a = va + HIDDEN_OFFSET, b = a + 4096, x = b + 4096;
    uint32_t q = x + 4096, k = q + 4096, v = k + 4096;
    uint32_t scores = v + 4096, w = model.weights;
    /* Scores are local scratch. The fused MLP uses the host worker pool. */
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
        uint32_t key = va + cache + l * kv_bytes, value = key + layers * kv_bytes;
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
            .max_sequence = s->sequence, .kv_heads = KV_HEADS, .head_dimension = DIM,
            .position_address = state,
        });
        ADD(QKT_DECODE, ATTN_DECODE, HEADS, .attention = {
            .q = q, .key_cache = key, .value_cache = value, .scores = scores,
            .output = x, .max_sequence = s->sequence, .head_dimension = DIM,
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

int qwen_forward(struct stage *stages, unsigned cards, uint32_t pos, uint32_t token,
                 uint32_t *next)
{
    if (pos >= stages[0].sequence || token >= VOCAB)
        return -ERANGE;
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
        if (!s->unbatched) {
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

int qwen_open(struct stage *stages, unsigned cards, unsigned sequence, int unbatched)
{
    if ((cards != 1 && cards != 6) || !sequence || sequence > QWEN_CONTEXT)
        return -EINVAL;
    for (unsigned i = 0; i < cards; ++i) {
        stages[i].sequence = sequence;
        stages[i].unbatched = unbatched;
        TRY(prepare(stages + i, i, cards));
    }
    return 0;
}

void qwen_close(struct stage *stages, unsigned cards)
{
    for (unsigned i = 0; i < cards; i++)
        if (stages[i].ctx)
            tgpuContextDestroy(stages[i].ctx);
}
