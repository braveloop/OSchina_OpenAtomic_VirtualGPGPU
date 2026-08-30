#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/gpgpu_abi.h>
#include <rvos/gpu_kernels.h>
#include <rvos/qwen.h>
#include <rvos/vram.h>
#include <rvos/weights.h>

#define QWEN_HIDDEN 896U
#define QWEN_INTERMEDIATE 4864U
#define QWEN_LAYERS 24U
#define QWEN_Q_HEADS 14U
#define QWEN_KV_HEADS 2U
#define QWEN_HEAD_DIM 64U
#define QWEN_KV_DIM (QWEN_KV_HEADS * QWEN_HEAD_DIM)
#define QWEN_VOCAB 151936U
#define QWEN_MAX_SEQ 128U
#define QWEN_Q_PER_KV (QWEN_Q_HEADS / QWEN_KV_HEADS)
#define QWEN_F32_BYTES 4U
#define QWEN_EOS_TOKEN 151645U
#define QWEN_CHALLENGE_MAX_NEW 48U

#define WL_INPUT_NORM 0U
#define WL_Q_PROJ_W 3584U
#define WL_Q_PROJ_B 3214848U
#define WL_K_PROJ_W 3218432U
#define WL_K_PROJ_B 3677184U
#define WL_V_PROJ_W 3677696U
#define WL_V_PROJ_B 4136448U
#define WL_O_PROJ_W 4136960U
#define WL_POST_NORM 7348224U
#define WL_GATE_PROJ_W 7351808U
#define WL_UP_PROJ_W 24784384U
#define WL_DOWN_PROJ_W 42216960U

#define RMS_INV_D_BITS 0x3a924925U
#define RMS_EPS_BITS 0x358637bdU
#define ATTENTION_SCALE_BITS 0x3e000000U

#define KV_HEAD_BYTES (QWEN_MAX_SEQ * QWEN_HEAD_DIM * QWEN_F32_BYTES)
#define KV_LAYER_BYTES (QWEN_KV_HEADS * KV_HEAD_BYTES)
#define KV_CACHE_BYTES (QWEN_LAYERS * KV_LAYER_BYTES)

typedef struct {
    u64 kernel[GPU_KERNEL_COUNT];
    u64 args;
    u64 token;
    u64 residual_a;
    u64 residual_b;
    u64 scratch_x;
    u64 scratch_q;
    u64 scratch_k;
    u64 scratch_v;
    u64 scores;
    u64 ffn_a;
    u64 logits;
    u64 argmax_debug;
    u64 key_cache;
    u64 value_cache;
    bool initialized;
} QwenWorkspace;

static QwenWorkspace workspace;

static u64 qwen_tokens_per_second_milli(u32 tokens, u64 ticks)
{
    if (!tokens || !ticks) {
        return 0;
    }
    return (u64)tokens * TIMER_TIMEBASE_HZ * 1000ULL / ticks;
}

static void qwen_print_perf(const char *mode, u32 prompt_tokens,
                            u32 generated_tokens, u64 prefill_ticks,
                            u64 decode_ticks, u64 total_ticks)
{
    u64 ttft_ms = prefill_ticks * 1000ULL / TIMER_TIMEBASE_HZ;
    u64 prefill_rate = qwen_tokens_per_second_milli(prompt_tokens,
                                                     prefill_ticks);
    u64 decode_rate = qwen_tokens_per_second_milli(
        generated_tokens > 0 ? generated_tokens - 1 : 0, decode_ticks);
    u64 e2e_rate = qwen_tokens_per_second_milli(generated_tokens,
                                                total_ticks);

    /* Rates use milli-token/s so this tiny printf implementation does not
     * need floating-point formatting.  The first generated token belongs to
     * prefill/TTFT, hence decode throughput counts generated_tokens - 1. */
    printk("QWEN PERF mode=%s prompt=%d generated=%d ttft_ms=%ld "
           "prefill_tps_milli=%ld decode_tps_milli=%ld "
           "e2e_tps_milli=%ld prefill_ticks=%lx decode_ticks=%lx "
           "total_ticks=%lx\n",
           mode, prompt_tokens, generated_tokens, (long)ttft_ms,
           (long)prefill_rate, (long)decode_rate, (long)e2e_rate,
           (long)prefill_ticks, (long)decode_ticks, (long)total_ticks);
}

static u32 offset32(u64 offset)
{
    if (offset >> 32) {
        panic("Qwen VRAM offset exceeds RV32 address space");
    }
    return (u32)offset;
}

static u64 allocate_control(size_t size)
{
    u64 offset = vram_alloc_ctrl(size);
    if (offset == VRAM_ALLOC_FAIL) {
        panic("Qwen control VRAM exhausted");
    }
    return offset;
}

static u64 allocate_device(size_t size)
{
    u64 offset = vram_alloc(size);
    if (offset == VRAM_ALLOC_FAIL) {
        panic("Qwen device VRAM exhausted");
    }
    return offset;
}

static u64 layer_weight(u32 layer, u32 tensor_offset)
{
    return weights_base() + WEIGHTS_EMBEDDING_SIZE +
           (u64)layer * WEIGHTS_LAYER_SIZE + tensor_offset;
}

static int launch_fast(GpuKernelId kernel, u32 fast_id,
                       const u32 arguments[8], u32 grid_x)
{
    const u32 grid[3] = {grid_x, 1, 1};
    const u32 block[3] = {32, 1, 1};

    gpu_upload(workspace.args, arguments, 8 * sizeof(u32));
    if (gpu_launch(workspace.kernel[kernel], workspace.args,
                   grid, block, GPGPU_FAST_KERNEL_MAGIC | fast_id) != 0) {
        return -1;
    }
    return gpu_wait_done(GPU_TIMEOUT_SPINS);
}

static int launch_fast_wide(GpuKernelId kernel, u32 fast_id,
                            const void *arguments, size_t argument_bytes,
                            u32 grid_x)
{
    const u32 grid[3] = {grid_x, 1, 1};
    const u32 block[3] = {32, 1, 1};

    if (!arguments || !argument_bytes || argument_bytes > 64 ||
        (argument_bytes & 3)) {
        return -1;
    }
    gpu_upload(workspace.args, arguments, argument_bytes);
    if (gpu_launch(workspace.kernel[kernel], workspace.args,
                   grid, block, GPGPU_FAST_KERNEL_MAGIC | fast_id) != 0) {
        return -1;
    }
    return gpu_wait_done(GPU_TIMEOUT_SPINS);
}

static void require_launch(int status)
{
    if (status != 0) {
        panic("Qwen GPU kernel failed");
    }
}

static void op_rmsnorm(u64 input, u64 output, u64 weight)
{
    const u32 arguments[8] = {
        offset32(input), offset32(output), offset32(weight), QWEN_HIDDEN,
        RMS_INV_D_BITS, RMS_EPS_BITS, 0, 0,
    };
    require_launch(launch_fast(GPU_KERNEL_RMSNORM, GPGPU_FAST_RMSNORM,
                               arguments, 1));
}

static void op_gemm(u64 a, u64 b, u64 c, u32 rows, u32 inner, u32 columns)
{
    const u32 arguments[8] = {
        offset32(a), offset32(b), offset32(c), rows,
        inner, columns, 0, GPGPU_FAST_ROLE_LM_HEAD,
    };
    u32 grid_x = (rows * columns + 31) / 32;
    require_launch(launch_fast(GPU_KERNEL_GEMM, GPGPU_FAST_GEMM,
                               arguments, grid_x));
}

static void op_gemm_bias(u64 a, u64 b, u64 bias, u64 c,
                         u32 rows, u32 inner, u32 columns, u32 role)
{
    const u32 arguments[8] = {
        offset32(a), offset32(b), offset32(c), rows,
        inner, columns, offset32(bias), role,
    };
    u32 grid_x = (rows * columns + 31) / 32;
    require_launch(launch_fast(GPU_KERNEL_GEMM, GPGPU_FAST_GEMM_BIAS,
                               arguments, grid_x));
}

static void op_qkv_projection(u32 layer)
{
    const GPGPUQKVArgs arguments = {
        .input = offset32(workspace.scratch_x),
        .q_weight = offset32(layer_weight(layer, WL_Q_PROJ_W)),
        .q_bias = offset32(layer_weight(layer, WL_Q_PROJ_B)),
        .q_output = offset32(workspace.scratch_q),
        .k_weight = offset32(layer_weight(layer, WL_K_PROJ_W)),
        .k_bias = offset32(layer_weight(layer, WL_K_PROJ_B)),
        .k_output = offset32(workspace.scratch_k),
        .v_weight = offset32(layer_weight(layer, WL_V_PROJ_W)),
        .v_bias = offset32(layer_weight(layer, WL_V_PROJ_B)),
        .v_output = offset32(workspace.scratch_v),
        .inner_size = QWEN_HIDDEN,
        .q_columns = QWEN_HIDDEN,
        .kv_columns = QWEN_KV_DIM,
    };

    require_launch(launch_fast_wide(GPU_KERNEL_GEMM,
                                    GPGPU_FAST_QKV_PROJ,
                                    &arguments, sizeof(arguments),
                                    QWEN_Q_HEADS));
}

static void op_gated_mlp(u32 layer)
{
    const GPGPUGatedMLPArgs arguments = {
        .input = offset32(workspace.scratch_x),
        .gate_weight = offset32(layer_weight(layer, WL_GATE_PROJ_W)),
        .up_weight = offset32(layer_weight(layer, WL_UP_PROJ_W)),
        .output = offset32(workspace.ffn_a),
        .rows = 1,
        .inner_size = QWEN_HIDDEN,
        .columns = QWEN_INTERMEDIATE,
    };

    require_launch(launch_fast_wide(GPU_KERNEL_GEMM,
                                    GPGPU_FAST_GATED_MLP,
                                    &arguments, sizeof(arguments),
                                    (QWEN_INTERMEDIATE + 31) / 32));
}

static void op_rope(u64 vector, u32 heads, u32 position)
{
    const u32 arguments[8] = {
        offset32(vector), offset32(sincos_base()), heads, QWEN_HEAD_DIM,
        position, 0, 0, 0,
    };
    require_launch(launch_fast(GPU_KERNEL_ROPE, GPGPU_FAST_ROPE,
                               arguments, 1));
}

static void op_embedding(void)
{
    const u32 arguments[8] = {
        offset32(weights_base()), offset32(workspace.token),
        offset32(workspace.residual_a), QWEN_HIDDEN,
        QWEN_HIDDEN / 32, 0, 0, 0,
    };
    require_launch(launch_fast(GPU_KERNEL_EMBEDDING_LOOKUP,
                               GPGPU_FAST_EMBEDDING, arguments, 1));
}

static void op_argmax(void)
{
    const u32 arguments[8] = {
        offset32(workspace.logits), QWEN_VOCAB,
        offset32(workspace.token), offset32(workspace.argmax_debug),
        0, 0, 0, 0,
    };
    require_launch(launch_fast(GPU_KERNEL_ARGMAX, GPGPU_FAST_ARGMAX,
                               arguments, 1));
}

static void op_attention(u64 key_cache, u64 value_cache, u32 position)
{
    const GPGPUAttentionArgs arguments = {
        .q = offset32(workspace.scratch_q),
        .key_cache = offset32(key_cache),
        .value_cache = offset32(value_cache),
        .scores = offset32(workspace.scores),
        .output = offset32(workspace.scratch_x),
        .current_position = position,
        .max_sequence = QWEN_MAX_SEQ,
        .head_dimension = QWEN_HEAD_DIM,
        .q_per_kv = QWEN_Q_PER_KV,
        .scale_bits = ATTENTION_SCALE_BITS,
    };

    require_launch(launch_fast_wide(GPU_KERNEL_QKT_DECODE,
                                    GPGPU_FAST_ATTN_DECODE,
                                    &arguments, sizeof(arguments),
                                    QWEN_Q_HEADS));
}

static void op_kv_append(u32 layer, u32 position)
{
    u64 key_layer = workspace.key_cache + (u64)layer * KV_LAYER_BYTES;
    u64 value_layer = workspace.value_cache + (u64)layer * KV_LAYER_BYTES;
    const GPGPUKVAppendArgs arguments = {
        .key_input = offset32(workspace.scratch_k),
        .value_input = offset32(workspace.scratch_v),
        .key_cache = offset32(key_layer),
        .value_cache = offset32(value_layer),
        .current_position = position,
        .max_sequence = QWEN_MAX_SEQ,
        .kv_heads = QWEN_KV_HEADS,
        .head_dimension = QWEN_HEAD_DIM,
    };

    require_launch(launch_fast_wide(GPU_KERNEL_MEMCPY_DEV,
                                    GPGPU_FAST_KV_APPEND,
                                    &arguments, sizeof(arguments), 1));
}

static void decoder_layer(u32 layer, u32 position)
{
    u64 key_layer = workspace.key_cache + (u64)layer * KV_LAYER_BYTES;
    u64 value_layer = workspace.value_cache + (u64)layer * KV_LAYER_BYTES;

    op_rmsnorm(workspace.residual_a, workspace.scratch_x,
               layer_weight(layer, WL_INPUT_NORM));

    op_qkv_projection(layer);

    op_rope(workspace.scratch_q, QWEN_Q_HEADS, position);
    op_rope(workspace.scratch_k, QWEN_KV_HEADS, position);
    op_kv_append(layer, position);

    op_attention(key_layer, value_layer, position);

    op_gemm_bias(workspace.scratch_x, layer_weight(layer, WL_O_PROJ_W),
                 workspace.residual_a, workspace.residual_b,
                 1, QWEN_HIDDEN, QWEN_HIDDEN,
                 GPGPU_FAST_ROLE_O_PROJ);

    op_rmsnorm(workspace.residual_b, workspace.scratch_x,
               layer_weight(layer, WL_POST_NORM));
    op_gated_mlp(layer);
    op_gemm_bias(workspace.ffn_a, layer_weight(layer, WL_DOWN_PROJ_W),
                 workspace.residual_b, workspace.residual_a,
                 1, QWEN_INTERMEDIATE, QWEN_HIDDEN,
                 GPGPU_FAST_ROLE_DOWN_PROJ);
}

static void qwen_init(void)
{
    if (workspace.initialized) {
        return;
    }

    workspace.args = allocate_control(64);
    workspace.token = allocate_control(sizeof(u32));
    for (int id = 0; id < GPU_KERNEL_COUNT; id++) {
        const GpuKernelBlob *blob = gpu_kernel_blob((GpuKernelId)id);
        size_t size = (size_t)blob->end - (size_t)blob->start;
        workspace.kernel[id] = allocate_control(size);
        gpu_upload(workspace.kernel[id], blob->start, size);
    }

    workspace.residual_a = allocate_device(QWEN_HIDDEN * QWEN_F32_BYTES);
    workspace.residual_b = allocate_device(QWEN_HIDDEN * QWEN_F32_BYTES);
    workspace.scratch_x = allocate_device(QWEN_HIDDEN * QWEN_F32_BYTES);
    workspace.scratch_q = allocate_device(QWEN_HIDDEN * QWEN_F32_BYTES);
    workspace.scratch_k = allocate_device(QWEN_KV_DIM * QWEN_F32_BYTES);
    workspace.scratch_v = allocate_device(QWEN_KV_DIM * QWEN_F32_BYTES);
    workspace.scores = allocate_device(QWEN_Q_HEADS * QWEN_MAX_SEQ *
                                       QWEN_F32_BYTES);
    workspace.ffn_a = allocate_device(QWEN_INTERMEDIATE * QWEN_F32_BYTES);
    workspace.logits = allocate_device(QWEN_VOCAB * QWEN_F32_BYTES);
    workspace.argmax_debug = allocate_device(1024);
    workspace.key_cache = allocate_device(KV_CACHE_BYTES);
    workspace.value_cache = allocate_device(KV_CACHE_BYTES);
    workspace.initialized = true;

    printk("QWEN WORKSPACE READY ctrl=%lx token=%lx dev=%lx kv=%lx/%lx\n",
           workspace.args, workspace.token, workspace.residual_a,
           workspace.key_cache, workspace.value_cache);
}

static u32 qwen_step(u32 input_token, u32 position)
{
    if (input_token >= QWEN_VOCAB || position >= QWEN_MAX_SEQ) {
        panic("Qwen token or position out of range");
    }

    gpu_upload(workspace.token, &input_token, sizeof(input_token));
    op_embedding();
    for (u32 layer = 0; layer < QWEN_LAYERS; layer++) {
        decoder_layer(layer, position);
        if ((layer & 7) == 7) {
            printk("QWEN STEP pos=%d layer=%d/24\n", position, layer + 1);
        }
    }

    op_rmsnorm(workspace.residual_a, workspace.scratch_x,
               weights_base() + WEIGHTS_FINAL_NORM_OFFSET);
    op_gemm(workspace.scratch_x,
            weights_base() + WEIGHTS_LM_HEAD_OFFSET,
            workspace.logits, 1, QWEN_HIDDEN, QWEN_VOCAB);
    op_argmax();

    u32 next_token = 0;
    gpu_download(&next_token, workspace.token, sizeof(next_token));
    if (next_token >= QWEN_VOCAB) {
        panic("Qwen argmax returned invalid token");
    }
    return next_token;
}

void qwen_reference_test(void)
{
    static const u32 prompt[] = {
        151644, 8948, 198, 2610, 525, 264, 10950, 17847, 13, 151645,
        198, 151644, 872, 198, 108386, 151645, 198, 151644, 77091, 198,
    };
    static const u32 expected[] = {
        108386, 6313, 104139, 111728,
        103929, 101037, 11319, 151645,
    };
    u32 next_token = 0;
    const u32 prompt_count = sizeof(prompt) / sizeof(prompt[0]);
    const u32 output_count = sizeof(expected) / sizeof(expected[0]);
    u64 start_ticks;
    u64 prefill_end_ticks;
    u64 end_ticks;

    qwen_init();
    start_ticks = r_mtime();
    printk("QWEN CHAT START text=nihao prompt=%d generate=%d\n",
           prompt_count, output_count);
    for (u32 position = 0; position < prompt_count; position++) {
        next_token = qwen_step(prompt[position], position);
        printk("QWEN PREFILL pos=%d input=%d next=%d\n",
               position, prompt[position], next_token);
    }
    prefill_end_ticks = r_mtime();

    if (next_token != expected[0]) {
        printk("QWEN CHAT MISMATCH step=0 want=%d got=%d\n",
               expected[0], next_token);
        panic("Qwen chat token mismatch");
    }
    printk("QWEN CHAT TOKEN step=0 id=%d PASS\n", next_token);

    for (u32 index = 1; index < output_count; index++) {
        next_token = qwen_step(next_token, prompt_count + index - 1);
        if (next_token != expected[index]) {
            printk("QWEN CHAT MISMATCH step=%d want=%d got=%d\n",
                   index, expected[index], next_token);
            panic("Qwen chat token mismatch");
        }
        printk("QWEN CHAT TOKEN step=%d id=%d PASS\n", index, next_token);
    }
    end_ticks = r_mtime();
    printk("QWEN CHAT PASS tokens=108386,6313,104139,111728,"
           "103929,101037,11319,151645\n");
    qwen_print_perf("regression", prompt_count, output_count,
                    prefill_end_ticks - start_ticks,
                    end_ticks - prefill_end_ticks,
                    end_ticks - start_ticks);
}

void qwen_challenge_test(void)
{
    /* Official Qwen2 chat template for:
     *   请用一句话解释为什么天空是蓝色的。
     * These are input tokens only.  There is deliberately no expected answer
     * array: every output below comes from LM-head logits and device argmax. */
    static const u32 prompt[] = {
        151644, 8948, 198, 2610, 525, 264, 10950, 17847, 13, 151645,
        198, 151644, 872, 198, 14880, 11622, 105321, 104136, 100678,
        101916, 20412, 105681, 9370, 1773, 151645, 198, 151644, 77091,
        198,
    };
    u32 generated[QWEN_CHALLENGE_MAX_NEW];
    const u32 prompt_count = sizeof(prompt) / sizeof(prompt[0]);
    u32 generated_count = 0;
    u32 next_token = 0;
    u64 start_ticks = r_mtime();
    u64 prefill_end_ticks;
    u64 end_ticks;

    printk("QWEN CHALLENGE START question=why-sky-blue prompt=%d "
           "max_new=%d oracle=none\n",
           prompt_count, QWEN_CHALLENGE_MAX_NEW);
    for (u32 position = 0; position < prompt_count; position++) {
        next_token = qwen_step(prompt[position], position);
        printk("QWEN CHALLENGE PREFILL pos=%d input=%d next=%d\n",
               position, prompt[position], next_token);
    }
    prefill_end_ticks = r_mtime();

    generated[generated_count++] = next_token;
    printk("QWEN CHALLENGE TOKEN step=0 id=%d GENERATED\n", next_token);
    while (generated_count < QWEN_CHALLENGE_MAX_NEW &&
           next_token != QWEN_EOS_TOKEN) {
        next_token = qwen_step(next_token,
                               prompt_count + generated_count - 1);
        generated[generated_count] = next_token;
        printk("QWEN CHALLENGE TOKEN step=%d id=%d GENERATED\n",
               generated_count, next_token);
        generated_count++;
    }
    end_ticks = r_mtime();

    printk("QWEN CHALLENGE GENERATED oracle=none count=%d eos=%d tokens=",
           generated_count,
           generated[generated_count - 1] == QWEN_EOS_TOKEN ? 1 : 0);
    for (u32 index = 0; index < generated_count; index++) {
        printk(index == 0 ? "%d" : ",%d", generated[index]);
    }
    printk("\n");
    qwen_print_perf("challenge", prompt_count, generated_count,
                    prefill_end_ticks - start_ticks,
                    end_ticks - prefill_end_ticks,
                    end_ticks - start_ticks);
}
