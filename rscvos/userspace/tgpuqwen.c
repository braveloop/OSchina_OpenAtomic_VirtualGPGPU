#include <rvos/tgpu_runtime_api.h>
#include <rvos/gpgpu_abi.h>
#include <rvos/gpu_kernels.h>
#include <rvos/syscall.h>
#include <rvos/stdio.h>
#include <rvos/string.h>

#define QWEN_HIDDEN 896U
#define QWEN_INTERMEDIATE 4864U
#define QWEN_LAYERS 24U
#define QWEN_CARDS 6U
#define QWEN_LAYERS_PER_CARD 4U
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
#define QWEN_LAYER_NODES 9U
#define QWEN_GRAPH_ARG_BYTES 64U
#define QWEN_CONTROL_ARG_SLOTS 3U
#define QWEN_CONTROL_BYTES QWEN_GRAPH_ARG_BYTES
#ifdef QWEN_DIAGNOSTIC
#define QWEN_SNAPSHOT_NODES QWEN_LAYERS
#else
#define QWEN_SNAPSHOT_NODES 0U
#endif
#define QWEN_TOKEN_GRAPH_NODES \
    (1U + QWEN_LAYERS * QWEN_LAYER_NODES + 2U + QWEN_SNAPSHOT_NODES)

enum {
    QWEN_CONTROL_EMBEDDING_ARGS = 0,
    QWEN_CONTROL_FINAL_NORM_ARGS,
    QWEN_CONTROL_LM_HEAD_ARGS,
};

typedef struct {
    u32 token_position;
    u32 input_token;
    u32 output_token;
    u32 reserved;
    u32 padding[12];
} TgpuDecodeState;

#define WEIGHTS_EXPECTED_SIZE 2520669696ULL
#define SINCOS_EXPECTED_SIZE 524288ULL
#define WEIGHTS_EMBEDDING_SIZE 544538624ULL
#define WEIGHTS_LAYER_SIZE 59649536ULL
#define WEIGHTS_FINAL_NORM_OFFSET 1976127488ULL
#define WEIGHTS_LM_HEAD_OFFSET 1976131072ULL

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

enum {
    QWEN_NODE_INPUT_NORM = 0,
    QWEN_NODE_QKV,
    QWEN_NODE_ROPE_Q,
    QWEN_NODE_ROPE_K,
    QWEN_NODE_KV_APPEND,
    QWEN_NODE_ATTENTION,
    QWEN_NODE_O_PROJ,
    QWEN_NODE_POST_NORM,
    QWEN_NODE_GATED_MLP,
};

typedef struct {
    u32 device;
    u32 first_layer;
    u32 layer_count;
    u64 weights_layer_offset;
    u64 weights_final_offset;
    TgpuContext context;
    void *weights;
    void *sincos;
    void *single_args;
    void *layer_args;
    void *decode_state;
    void *residual_a;
    void *residual_b;
    void *scratch_x;
    void *scratch_q;
    void *scratch_k;
    void *scratch_v;
    void *scores;
    void *key_cache;
    void *value_cache;
#ifdef QWEN_DIAGNOSTIC
    void *diagnostic_device;
    void *diagnostic_args;
    u8 *diagnostic_host;
#endif
    u8 *control_host;
    tgpuStream_t stream;
    tgpuGraphExec_t token_exec;
    u64 graph_launches;
    u64 graph_nodes;
    u64 graph_waits;
    bool initialized;
} QwenUserWorkspace;

static QwenUserWorkspace workspace_cards[QWEN_CARDS];
static QwenUserWorkspace *current_workspace;
#define workspace (*current_workspace)
static TgpuTransport hidden_transfers[QWEN_CARDS - 1];
static TgpuTransport token_transfer;
static u32 card_count;
static bool step_poisoned;
static u64 transport_operations;
static u64 transport_bytes;
#ifdef QWEN_DIAGNOSTIC
static bool diagnostic_trace;
static char diagnostic_line[QWEN_HIDDEN * 9U];
static u32 diagnostic_kv[2 * QWEN_KV_DIM];
static u32 diagnostic_scratch_k[QWEN_KV_DIM];
static u32 diagnostic_scratch_v[QWEN_KV_DIM];
#endif
static u32 challenge_generated[QWEN_CHALLENGE_MAX_NEW];

static u32 address32(const void *pointer)
{
    u64 address = (u64)pointer;

    if (!pointer || address >> 32) {
        return 0;
    }
    return (u32)address;
}

static void *pointer_add(const void *base, u64 offset)
{
    return (void *)((u64)base + offset);
}

static void *layer_weight(u32 layer, u32 tensor_offset)
{
    return pointer_add(workspace.weights,
                       workspace.weights_layer_offset +
                       (u64)layer * WEIGHTS_LAYER_SIZE + tensor_offset);
}

static void *layer_arg(u32 layer, u32 node)
{
    return pointer_add(workspace.layer_args,
        ((u64)layer * QWEN_LAYER_NODES + node) * QWEN_GRAPH_ARG_BYTES);
}

static void *control_arg(u32 slot)
{
    return pointer_add(workspace.single_args,
                       (u64)slot * QWEN_GRAPH_ARG_BYTES);
}

static int upload_argument(u32 layer, u32 node,
                           const void *argument, size_t bytes)
{
    u8 slot[QWEN_GRAPH_ARG_BYTES];

    if (!argument || !bytes || bytes > sizeof(slot)) {
        return -1;
    }
    memset(slot, 0, sizeof(slot));
    memcpy(slot, argument, bytes);
    return tgpuMemcpy(layer_arg(layer, node), slot, sizeof(slot),
                      tgpuMemcpyHostToDevice) == tgpuSuccess ? 0 : -1;
}

static int capture_kernel(u32 kernel, u32 fast_id, u32 layer,
                          u32 node, u32 grid_x)
{
    return tgpuLaunchKernelById(
        kernel, layer_arg(layer, node),
        TGPU_GRID(grid_x, 1, 1), TGPU_BLOCK(32, 1, 1),
        GPGPU_FAST_KERNEL_MAGIC | fast_id, workspace.stream);
}

typedef struct {
    u32 kernel;
    u32 fast_id;
    u32 node;
    u32 grid_x;
} QwenKernelNode;

static const QwenKernelNode layer_kernels[QWEN_LAYER_NODES] = {
    { GPU_KERNEL_RMSNORM, GPGPU_FAST_RMSNORM,
      QWEN_NODE_INPUT_NORM, 1 },
    { GPU_KERNEL_GEMM, GPGPU_FAST_QKV_PROJ,
      QWEN_NODE_QKV, QWEN_Q_HEADS },
    { GPU_KERNEL_ROPE, GPGPU_FAST_ROPE, QWEN_NODE_ROPE_Q, 1 },
    { GPU_KERNEL_ROPE, GPGPU_FAST_ROPE, QWEN_NODE_ROPE_K, 1 },
    { GPU_KERNEL_MEMCPY_DEV, GPGPU_FAST_KV_APPEND,
      QWEN_NODE_KV_APPEND, 1 },
    { GPU_KERNEL_QKT_DECODE, GPGPU_FAST_ATTN_DECODE,
      QWEN_NODE_ATTENTION, QWEN_Q_HEADS },
    { GPU_KERNEL_GEMM, GPGPU_FAST_GEMM_BIAS,
      QWEN_NODE_O_PROJ, (QWEN_HIDDEN + 31) / 32 },
    { GPU_KERNEL_RMSNORM, GPGPU_FAST_RMSNORM,
      QWEN_NODE_POST_NORM, 1 },
    { GPU_KERNEL_GEMM, GPGPU_FAST_MLP_DOWN_RESIDUAL,
      QWEN_NODE_GATED_MLP, (QWEN_INTERMEDIATE + 31) / 32 },
};

static int prepare_layer(u32 layer)
{
    void *key_layer = pointer_add(workspace.key_cache,
                                  (u64)layer * KV_LAYER_BYTES);
    void *value_layer = pointer_add(workspace.value_cache,
                                    (u64)layer * KV_LAYER_BYTES);
    u32 input_norm[8] = {
        address32(workspace.residual_a), address32(workspace.scratch_x),
        address32(layer_weight(layer, WL_INPUT_NORM)), QWEN_HIDDEN,
        RMS_INV_D_BITS, RMS_EPS_BITS, 0, 0,
    };
    GPGPUQKVArgs qkv = {
        .input = address32(workspace.scratch_x),
        .q_weight = address32(layer_weight(layer, WL_Q_PROJ_W)),
        .q_bias = address32(layer_weight(layer, WL_Q_PROJ_B)),
        .q_output = address32(workspace.scratch_q),
        .k_weight = address32(layer_weight(layer, WL_K_PROJ_W)),
        .k_bias = address32(layer_weight(layer, WL_K_PROJ_B)),
        .k_output = address32(workspace.scratch_k),
        .v_weight = address32(layer_weight(layer, WL_V_PROJ_W)),
        .v_bias = address32(layer_weight(layer, WL_V_PROJ_B)),
        .v_output = address32(workspace.scratch_v),
        .inner_size = QWEN_HIDDEN,
        .q_columns = QWEN_HIDDEN,
        .kv_columns = QWEN_KV_DIM,
    };
    u32 rope_q[8] = {
        address32(workspace.scratch_q), address32(workspace.sincos),
        QWEN_Q_HEADS, QWEN_HEAD_DIM, 0,
        address32(workspace.decode_state), 0, 0,
    };
    u32 rope_k[8] = {
        address32(workspace.scratch_k), address32(workspace.sincos),
        QWEN_KV_HEADS, QWEN_HEAD_DIM, 0,
        address32(workspace.decode_state), 0, 0,
    };
    GPGPUKVAppendArgs kv_append = {
        .key_input = address32(workspace.scratch_k),
        .value_input = address32(workspace.scratch_v),
        .key_cache = address32(key_layer),
        .value_cache = address32(value_layer),
        .max_sequence = QWEN_MAX_SEQ,
        .kv_heads = QWEN_KV_HEADS,
        .head_dimension = QWEN_HEAD_DIM,
        .position_address = address32(workspace.decode_state),
    };
    GPGPUAttentionArgs attention = {
        .q = address32(workspace.scratch_q),
        .key_cache = address32(key_layer),
        .value_cache = address32(value_layer),
        .scores = address32(workspace.scores),
        .output = address32(workspace.scratch_x),
        .max_sequence = QWEN_MAX_SEQ,
        .head_dimension = QWEN_HEAD_DIM,
        .q_per_kv = QWEN_Q_PER_KV,
        .scale_bits = ATTENTION_SCALE_BITS,
        .position_address = address32(workspace.decode_state),
    };
    u32 o_proj[8] = {
        address32(workspace.scratch_x),
        address32(layer_weight(layer, WL_O_PROJ_W)),
        address32(workspace.residual_b), 1, QWEN_HIDDEN, QWEN_HIDDEN,
        address32(workspace.residual_a), GPGPU_FAST_ROLE_O_PROJ,
    };
    u32 post_norm[8] = {
        address32(workspace.residual_b), address32(workspace.scratch_x),
        address32(layer_weight(layer, WL_POST_NORM)), QWEN_HIDDEN,
        RMS_INV_D_BITS, RMS_EPS_BITS, 0, 0,
    };
    GPGPUMLPDownResidualArgs gated_mlp = {
        .input = address32(workspace.scratch_x),
        .gate_weight = address32(layer_weight(layer, WL_GATE_PROJ_W)),
        .up_weight = address32(layer_weight(layer, WL_UP_PROJ_W)),
        .down_weight = address32(layer_weight(layer, WL_DOWN_PROJ_W)),
        .residual = address32(workspace.residual_b),
        .output = address32(workspace.residual_a),
        .inner_size = QWEN_HIDDEN,
        .intermediate_size = QWEN_INTERMEDIATE,
        .output_size = QWEN_HIDDEN,
    };
    if (upload_argument(layer, QWEN_NODE_INPUT_NORM,
                        input_norm, sizeof(input_norm)) ||
        upload_argument(layer, QWEN_NODE_QKV, &qkv, sizeof(qkv)) ||
        upload_argument(layer, QWEN_NODE_ROPE_Q,
                        rope_q, sizeof(rope_q)) ||
        upload_argument(layer, QWEN_NODE_ROPE_K,
                        rope_k, sizeof(rope_k)) ||
        upload_argument(layer, QWEN_NODE_KV_APPEND,
                        &kv_append, sizeof(kv_append)) ||
        upload_argument(layer, QWEN_NODE_ATTENTION,
                        &attention, sizeof(attention)) ||
        upload_argument(layer, QWEN_NODE_O_PROJ,
                        o_proj, sizeof(o_proj)) ||
        upload_argument(layer, QWEN_NODE_POST_NORM,
                        post_norm, sizeof(post_norm)) ||
        upload_argument(layer, QWEN_NODE_GATED_MLP,
                        &gated_mlp, sizeof(gated_mlp))) {
        return -1;
    }
    return 0;
}

static int capture_layer(u32 layer)
{
    for (u32 index = 0; index < QWEN_LAYER_NODES; index++) {
        const QwenKernelNode *node = &layer_kernels[index];

        if (capture_kernel(node->kernel, node->fast_id, layer,
                           node->node, node->grid_x) != tgpuSuccess) {
            return -1;
        }
    }
    return 0;
}

static int instantiate_token_graph(void)
{
    u32 embedding[8] = {
        address32(workspace.weights),
        address32(pointer_add(workspace.decode_state, sizeof(u32))),
        address32(workspace.residual_a), QWEN_HIDDEN,
        QWEN_HIDDEN / 32, 0, 0, 0,
    };
    u32 final_norm[8] = {
        address32(workspace.residual_a), address32(workspace.scratch_x),
        address32(pointer_add(workspace.weights,
                              workspace.weights_final_offset)),
        QWEN_HIDDEN, RMS_INV_D_BITS, RMS_EPS_BITS, 0, 0,
    };
    GPGPULMHeadArgmaxArgs lm_head = {
        .input = address32(workspace.scratch_x),
        .weight = address32(pointer_add(
            workspace.weights, workspace.weights_final_offset +
                               (WEIGHTS_LM_HEAD_OFFSET -
                                WEIGHTS_FINAL_NORM_OFFSET))),
        .token_output = address32(pointer_add(
            workspace.decode_state, 2U * sizeof(u32))),
        .inner_size = QWEN_HIDDEN,
        .columns = QWEN_VOCAB,
    };
    tgpuGraph_t graph;

    memset(workspace.control_host, 0, QWEN_CONTROL_BYTES);
    if ((workspace.first_layer == 0 &&
         tgpuMemcpy(control_arg(QWEN_CONTROL_EMBEDDING_ARGS), embedding,
                    sizeof(embedding), tgpuMemcpyHostToDevice) != tgpuSuccess) ||
        (workspace.first_layer + workspace.layer_count == QWEN_LAYERS &&
         (tgpuMemcpy(control_arg(QWEN_CONTROL_FINAL_NORM_ARGS), final_norm,
                     sizeof(final_norm), tgpuMemcpyHostToDevice) != tgpuSuccess ||
          tgpuMemcpy(control_arg(QWEN_CONTROL_LM_HEAD_ARGS), &lm_head,
                     sizeof(lm_head), tgpuMemcpyHostToDevice) != tgpuSuccess))) {
        return -1;
    }
    if (tgpuStreamBeginCapture(workspace.stream,
                               tgpuStreamCaptureModeGlobal) != tgpuSuccess) {
        return -1;
    }
    if (workspace.first_layer == 0 && tgpuLaunchKernelById(
            GPU_KERNEL_EMBEDDING_LOOKUP,
            control_arg(QWEN_CONTROL_EMBEDDING_ARGS),
            TGPU_GRID(1, 1, 1), TGPU_BLOCK(32, 1, 1),
            GPGPU_FAST_KERNEL_MAGIC | GPGPU_FAST_EMBEDDING,
            workspace.stream) != tgpuSuccess) {
        return -1;
    }
    for (u32 layer = 0; layer < workspace.layer_count; layer++) {
        if (capture_layer(layer) != 0) {
            return -1;
        }
#ifdef QWEN_DIAGNOSTIC
        if (tgpuLaunchKernelById(
                GPU_KERNEL_MEMCPY_DEV,
                pointer_add(workspace.diagnostic_args,
                            (u64)layer * QWEN_GRAPH_ARG_BYTES),
                TGPU_GRID(1, 1, 1), TGPU_BLOCK(32, 1, 1),
                0, workspace.stream) != tgpuSuccess) {
            return -1;
        }
#endif
    }
    if (workspace.first_layer + workspace.layer_count == QWEN_LAYERS &&
        (tgpuLaunchKernelById(
            GPU_KERNEL_RMSNORM,
            control_arg(QWEN_CONTROL_FINAL_NORM_ARGS),
            TGPU_GRID(1, 1, 1), TGPU_BLOCK(32, 1, 1),
            GPGPU_FAST_KERNEL_MAGIC | GPGPU_FAST_RMSNORM,
            workspace.stream) != tgpuSuccess ||
        tgpuLaunchKernelById(
            GPU_KERNEL_GEMM, control_arg(QWEN_CONTROL_LM_HEAD_ARGS),
            TGPU_GRID((QWEN_VOCAB + 31) / 32, 1, 1),
            TGPU_BLOCK(32, 1, 1),
            GPGPU_FAST_KERNEL_MAGIC | GPGPU_FAST_LM_HEAD_ARGMAX,
            workspace.stream) != tgpuSuccess)) {
        return -1;
    }
    if (tgpuStreamEndCapture(workspace.stream, &graph) != tgpuSuccess) {
        return -1;
    }
    tgpuError_t instantiate_status = tgpuGraphInstantiate(
        &workspace.token_exec, graph, NULL, NULL, 0);
    tgpuError_t destroy_status = tgpuGraphDestroy(graph);
    if (instantiate_status != tgpuSuccess || destroy_status != tgpuSuccess) {
        return -1;
    }
    return 0;
}

static int launch_graph_with_backpressure(tgpuGraphExec_t executable)
{
    tgpuError_t status = tgpuGraphLaunch(executable, workspace.stream);

    if (status == tgpuErrorResourceBusy) {
        if (tgpuStreamSynchronize(workspace.stream) != tgpuSuccess) {
            return -1;
        }
        workspace.graph_waits++;
        status = tgpuGraphLaunch(executable, workspace.stream);
    }
    return status == tgpuSuccess ? 0 : -1;
}


static int qwen_initialize(void)
{
    int detected;

    if (tgpuGetDeviceCount(&detected) != tgpuSuccess || detected < 1) {
        return -1;
    }
    card_count = detected == QWEN_CARDS ? QWEN_CARDS : 1;
    for (u32 card = 0; card < card_count; card++) {
        current_workspace = &workspace_cards[card];
        size_t weights_size;
        size_t sincos_size;
        struct {
            void **pointer;
            size_t size;
        } allocations[] = {
            { &workspace.single_args,
              QWEN_CONTROL_ARG_SLOTS * QWEN_GRAPH_ARG_BYTES },
            { &workspace.layer_args, 0 },
            { &workspace.decode_state, sizeof(TgpuDecodeState) },
            { &workspace.residual_a, QWEN_HIDDEN * QWEN_F32_BYTES },
            { &workspace.residual_b, QWEN_HIDDEN * QWEN_F32_BYTES },
            { &workspace.scratch_x, QWEN_HIDDEN * QWEN_F32_BYTES },
            { &workspace.scratch_q, QWEN_HIDDEN * QWEN_F32_BYTES },
            { &workspace.scratch_k, QWEN_KV_DIM * QWEN_F32_BYTES },
            { &workspace.scratch_v, QWEN_KV_DIM * QWEN_F32_BYTES },
            { &workspace.scores, QWEN_Q_HEADS * QWEN_MAX_SEQ *
                                  QWEN_F32_BYTES },
            { &workspace.key_cache, 0 },
            { &workspace.value_cache, 0 },
#ifdef QWEN_DIAGNOSTIC
            { &workspace.diagnostic_device, 0 },
            { &workspace.diagnostic_args, 0 },
#endif
        };

        workspace.device = card;
        workspace.first_layer = card_count == QWEN_CARDS
                              ? card * QWEN_LAYERS_PER_CARD : 0;
        workspace.layer_count = card_count == QWEN_CARDS
                              ? QWEN_LAYERS_PER_CARD : QWEN_LAYERS;
        workspace.weights_layer_offset = card == 0
                                       ? WEIGHTS_EMBEDDING_SIZE : 0;
        workspace.weights_final_offset = card_count == QWEN_CARDS
            ? WEIGHTS_FINAL_NORM_OFFSET - 1737529344ULL
            : WEIGHTS_FINAL_NORM_OFFSET;
        allocations[1].size = workspace.layer_count * QWEN_LAYER_NODES *
                              QWEN_GRAPH_ARG_BYTES;
        allocations[10].size = workspace.layer_count * KV_LAYER_BYTES;
        allocations[11].size = workspace.layer_count * KV_LAYER_BYTES;
#ifdef QWEN_DIAGNOSTIC
        allocations[12].size = workspace.layer_count * QWEN_HIDDEN *
                               QWEN_F32_BYTES;
        allocations[13].size = workspace.layer_count *
                               QWEN_GRAPH_ARG_BYTES;
#endif
        if (tgpuSetDevice(card) != tgpuSuccess ||
            tgpuGetCurrentContext(&workspace.context) != tgpuSuccess ||
            tgpuImportPreloaded(tgpuPreloadedWeights,
                                &workspace.weights, &weights_size) !=
                tgpuSuccess ||
            tgpuImportPreloaded(tgpuPreloadedSincos,
                                &workspace.sincos, &sincos_size) !=
                tgpuSuccess ||
            weights_size != (card_count == QWEN_CARDS
                ? (card == 0 ? 783136768ULL
                   : card == 5 ? 783140352ULL : 238598144ULL)
                : WEIGHTS_EXPECTED_SIZE) ||
            sincos_size != SINCOS_EXPECTED_SIZE ||
            tgpuStreamCreate(&workspace.stream) != tgpuSuccess) {
            return -1;
        }
        for (u32 index = 0;
             index < sizeof(allocations) / sizeof(allocations[0]); index++) {
            if (tgpuMalloc(allocations[index].pointer,
                           allocations[index].size) != tgpuSuccess) {
                return -1;
            }
        }
        if (tgpuMallocHost(&workspace.control_host,
                           QWEN_CONTROL_BYTES) != tgpuSuccess) {
            return -1;
        }
#ifdef QWEN_DIAGNOSTIC
        if (tgpuMallocHost(&workspace.diagnostic_host,
                workspace.layer_count * QWEN_HIDDEN * QWEN_F32_BYTES) !=
                tgpuSuccess) {
            return -1;
        }
#endif
        for (u32 layer = 0; layer < workspace.layer_count; layer++) {
            if (prepare_layer(layer) != 0) {
                return -1;
            }
#ifdef QWEN_DIAGNOSTIC
            u32 copy[3] = {
                address32(workspace.residual_a),
                address32(pointer_add(workspace.diagnostic_device,
                    (u64)layer * QWEN_HIDDEN * QWEN_F32_BYTES)),
                QWEN_HIDDEN,
            };
            if (tgpuMemcpy(pointer_add(workspace.diagnostic_args,
                    (u64)layer * QWEN_GRAPH_ARG_BYTES),
                    copy, sizeof(copy), tgpuMemcpyHostToDevice) !=
                    tgpuSuccess) {
                return -1;
            }
#endif
        }
        if (instantiate_token_graph() != 0) {
            return -1;
        }
        workspace.initialized = true;
        printf("QWEN STAGE READY card=%d layers=%d-%d weights_bytes=%ld "
               "kv_bytes=%d/%d nodes=%d graph_exec=1\n", card,
               workspace.first_layer,
               workspace.first_layer + workspace.layer_count - 1,
               (long)weights_size,
               workspace.layer_count * KV_LAYER_BYTES,
               workspace.layer_count * KV_LAYER_BYTES,
               workspace.layer_count * (QWEN_LAYER_NODES +
                                        (QWEN_SNAPSHOT_NODES ? 1 : 0)) +
               (card == 0 ? 1 : 0) +
               (workspace.first_layer + workspace.layer_count ==
                QWEN_LAYERS ? 2 : 0));
    }
    for (u32 card = 0; card + 1 < card_count; card++) {
        QwenUserWorkspace *source = &workspace_cards[card];
        QwenUserWorkspace *target = &workspace_cards[card + 1];

        if (tgpuRuntimeTransportWindow(&hidden_transfers[card],
                source->context, source->residual_a, target->context,
                target->residual_a, QWEN_HIDDEN * QWEN_F32_BYTES) !=
                tgpuSuccess) {
            return -1;
        }
    }
    if (card_count == QWEN_CARDS &&
        tgpuRuntimeTransportWindow(&token_transfer,
            workspace_cards[5].context,
            pointer_add(workspace_cards[5].decode_state, 2 * sizeof(u32)),
            workspace_cards[0].context,
            pointer_add(workspace_cards[0].decode_state, sizeof(u32)),
            sizeof(u32)) != tgpuSuccess) {
        return -1;
    }
    printf("QWEN USER WORKSPACE READY cards=%d graphs=%d layers=24 "
           "nodes_per_token=%d control_graphs=0 queue_depth=64\n",
           card_count, card_count, QWEN_TOKEN_GRAPH_NODES);
    return 0;
}

static int complete_transfer(TgpuTransport *transfer, u32 bytes,
                             tgpuStream_t source_stream,
                             tgpuStream_t target_stream)
{
    u64 completed = 0;
    int status;

    status = tgpuTransportPost(transfer, ++transport_operations,
                               source_stream, target_stream);

    if (status != TGPU_SUCCESS) {
        (void)tgpuTransportAbort(transfer);
        return -1;
    }
    for (u32 attempt = 0; attempt < 1000000U; attempt++) {
        status = tgpuTransportCompletion(transfer, &completed);
        if (status != TGPU_ERROR_NOT_READY) {
            break;
        }
    }
    if (status != TGPU_SUCCESS || completed != bytes) {
        (void)tgpuTransportAbort(transfer);
        return -1;
    }
    transport_bytes += completed;
    return 0;
}

#ifdef QWEN_DIAGNOSTIC
static void print_hidden(u32 position)
{
    static const char hex[] = "0123456789abcdef";
    const u32 *bits = (const u32 *)workspace.diagnostic_host;

    for (u32 layer = 0; layer < workspace.layer_count; layer++) {
        if (!diagnostic_trace) {
            return;
        }
        for (u32 element = 0; element < QWEN_HIDDEN; element++) {
            u32 value = bits[layer * QWEN_HIDDEN + element];
            for (u32 digit = 0; digit < 8; digit++) {
                diagnostic_line[element * 9 + digit] =
                    hex[(value >> (28 - digit * 4)) & 15U];
            }
            diagnostic_line[element * 9 + 8] =
                element + 1 == QWEN_HIDDEN ? '\n' : ',';
        }
        printf("QWEN HIDDEN pos=%d layer=%d bits=", position,
               workspace.first_layer + layer);
        sys_write(1, diagnostic_line, sizeof(diagnostic_line));
    }
}

static int print_kv(u32 position)
{
    static const char hex[] = "0123456789abcdef";
    u32 device_position = ~0U;

    if (!diagnostic_trace) {
        return 0;
    }
    if (tgpuMemcpy(&device_position, workspace.decode_state, sizeof(u32),
                   tgpuMemcpyDeviceToHost) != tgpuSuccess ||
        device_position != position) {
        printf("QWEN CONTROL READBACK FAIL card=%d want=%d got=%d\n",
               workspace.device, position, device_position);
        return -1;
    }
    for (u32 layer = 0; layer < workspace.layer_count; layer++) {
        for (u32 head = 0; head < QWEN_KV_HEADS; head++) {
            u64 slot = (u64)layer * KV_LAYER_BYTES +
                       (u64)head * KV_HEAD_BYTES +
                       (u64)position * QWEN_HEAD_DIM * QWEN_F32_BYTES;
            if (tgpuMemcpy(&diagnostic_kv[head * QWEN_HEAD_DIM],
                           pointer_add(workspace.key_cache, slot),
                           QWEN_HEAD_DIM * QWEN_F32_BYTES,
                           tgpuMemcpyDeviceToHost) != tgpuSuccess ||
                tgpuMemcpy(&diagnostic_kv[QWEN_KV_DIM +
                                           head * QWEN_HEAD_DIM],
                           pointer_add(workspace.value_cache, slot),
                           QWEN_HEAD_DIM * QWEN_F32_BYTES,
                           tgpuMemcpyDeviceToHost) != tgpuSuccess) {
                return -1;
            }
        }
        if (layer + 1 == workspace.layer_count) {
            if (tgpuMemcpy(diagnostic_scratch_k, workspace.scratch_k,
                           QWEN_KV_DIM * QWEN_F32_BYTES,
                           tgpuMemcpyDeviceToHost) != tgpuSuccess ||
                tgpuMemcpy(diagnostic_scratch_v, workspace.scratch_v,
                           QWEN_KV_DIM * QWEN_F32_BYTES,
                           tgpuMemcpyDeviceToHost) != tgpuSuccess) {
                return -1;
            }
            for (u32 element = 0; element < QWEN_KV_DIM; element++) {
                if (diagnostic_kv[element] != diagnostic_scratch_k[element] ||
                    diagnostic_kv[QWEN_KV_DIM + element] !=
                        diagnostic_scratch_v[element]) {
                    printf("QWEN KV APPEND FAIL card=%d layer=%d pos=%d "
                           "element=%d\n", workspace.device,
                           workspace.first_layer + layer, position, element);
                    return -1;
                }
            }
        }
        for (u32 element = 0; element < 2 * QWEN_KV_DIM; element++) {
            u32 value = diagnostic_kv[element];
            for (u32 digit = 0; digit < 8; digit++) {
                diagnostic_line[element * 9 + digit] =
                    hex[(value >> (28 - digit * 4)) & 15U];
            }
            diagnostic_line[element * 9 + 8] =
                element + 1 == 2 * QWEN_KV_DIM ? '\n' : ',';
        }
        printf("QWEN KV pos=%d layer=%d bits=", position,
               workspace.first_layer + layer);
        sys_write(1, diagnostic_line, 2 * QWEN_KV_DIM * 9U);
    }
    return 0;
}
#endif

static int qwen_step(u32 input_token, u32 position, bool prefill,
                     u32 *next_token)
{
    if (step_poisoned || !next_token || input_token >= QWEN_VOCAB ||
        position >= QWEN_MAX_SEQ) {
        return -1;
    }
    for (u32 card = 0; card < card_count; card++) {
        current_workspace = &workspace_cards[card];
        TgpuDecodeState *state = (TgpuDecodeState *)workspace.control_host;

        state->token_position = position;
        if (tgpuSetDevice(card) != tgpuSuccess ||
            tgpuMemcpyAsync(workspace.decode_state, state, sizeof(u32),
                            tgpuMemcpyHostToDevice, workspace.stream) !=
                tgpuSuccess) {
            step_poisoned = true;
            return -1;
        }
        if (card == 0 && (prefill || card_count == 1)) {
            state->input_token = input_token;
            if (tgpuMemcpyAsync(pointer_add(workspace.decode_state,
                                   sizeof(u32)), &state->input_token,
                                sizeof(u32), tgpuMemcpyHostToDevice,
                                workspace.stream) != tgpuSuccess) {
                step_poisoned = true;
                return -1;
            }
        }
        if (launch_graph_with_backpressure(workspace.token_exec) != 0 ||
            tgpuStreamSynchronize(workspace.stream) != tgpuSuccess) {
            step_poisoned = true;
            return -1;
        }
        workspace.graph_waits++;
        workspace.graph_launches++;
        workspace.graph_nodes += workspace.layer_count *
            (QWEN_LAYER_NODES + (QWEN_SNAPSHOT_NODES ? 1 : 0)) +
            (card == 0 ? 1 : 0) +
            (workspace.first_layer + workspace.layer_count == QWEN_LAYERS
             ? 2 : 0);
#ifdef QWEN_DIAGNOSTIC
        if (diagnostic_trace &&
            tgpuMemcpy(workspace.diagnostic_host,
                       workspace.diagnostic_device,
                       workspace.layer_count * QWEN_HIDDEN * QWEN_F32_BYTES,
                       tgpuMemcpyDeviceToHost) != tgpuSuccess) {
            step_poisoned = true;
            return -1;
        }
        print_hidden(position);
        if (print_kv(position) != 0) {
            step_poisoned = true;
            return -1;
        }
#endif
        if (card + 1 < card_count &&
            complete_transfer(&hidden_transfers[card],
                              QWEN_HIDDEN * QWEN_F32_BYTES,
                              workspace.stream,
                              workspace_cards[card + 1].stream) != 0) {
            step_poisoned = true;
            return -1;
        }
    }
    if (card_count == QWEN_CARDS &&
        complete_transfer(&token_transfer, sizeof(u32),
                          workspace_cards[5].stream,
                          workspace_cards[0].stream) != 0) {
        step_poisoned = true;
        return -1;
    }
    current_workspace = &workspace_cards[0];
    if (tgpuSetDevice(0) != tgpuSuccess ||
        tgpuMemcpy(next_token, pointer_add(workspace.decode_state,
            card_count == QWEN_CARDS ? sizeof(u32) : 2 * sizeof(u32)),
            sizeof(u32), tgpuMemcpyDeviceToHost) != tgpuSuccess) {
        step_poisoned = true;
        return -1;
    }
    printf("QWEN STEP pos=%d layer=24/24 mode=user graph=token-resident\n",
           position);
    if (*next_token >= QWEN_VOCAB) {
        step_poisoned = true;
        return -1;
    }
    return 0;
}

static u64 tokens_per_second_milli(u32 tokens, u64 microseconds)
{
    return tokens && microseconds
         ? (u64)tokens * 1000000000ULL / microseconds : 0;
}

static void graph_counts(u64 *launches, u64 *nodes, u64 *waits)
{
    *launches = *nodes = *waits = 0;
    for (u32 card = 0; card < card_count; card++) {
        *launches += workspace_cards[card].graph_launches;
        *nodes += workspace_cards[card].graph_nodes;
        *waits += workspace_cards[card].graph_waits;
    }
}

static void print_performance(const char *mode, u32 prompt_tokens,
                              u32 generated_tokens, u64 prefill_us,
                              u64 decode_us, u64 total_us,
                              u64 graph_start, u64 node_start,
                              u64 wait_start)
{
    u64 launches, nodes, waits;
    graph_counts(&launches, &nodes, &waits);
    launches -= graph_start;
    nodes -= node_start;
    waits -= wait_start;
    u64 steps = launches / card_count;
    u64 legacy = steps * (QWEN_LAYERS * QWEN_LAYER_NODES + 4U);
    u64 submissions = launches;

    printf("QWEN PERF mode=%s execution=user prompt=%d generated=%d "
           "ttft_ms=%ld prefill_tps_milli=%ld decode_tps_milli=%ld "
           "e2e_tps_milli=%ld prefill_us=%ld decode_us=%ld total_us=%ld\n",
           mode, prompt_tokens, generated_tokens,
           (long)(prefill_us / 1000ULL),
           (long)tokens_per_second_milli(prompt_tokens, prefill_us),
           (long)tokens_per_second_milli(
               generated_tokens > 0 ? generated_tokens - 1 : 0,
               decode_us),
           (long)tokens_per_second_milli(generated_tokens, total_us),
           (long)prefill_us, (long)decode_us, (long)total_us);
    printf("QWEN GRAPH mode=%s execution=user decode_graph_launches=%ld "
           "nodes=%ld submissions=%ld legacy=%ld saved=%ld waits=%ld\n",
           mode, (long)launches, (long)nodes, (long)submissions,
           (long)legacy, (long)(legacy - submissions), (long)waits);
}

static int run_reference(void)
{
    static const u32 prompt[] = {
        151644, 8948, 198, 2610, 525, 264, 10950, 17847, 13, 151645,
        198, 151644, 872, 198, 108386, 151645, 198, 151644, 77091, 198,
    };
    static const u32 expected[] = {
        108386, 6313, 104139, 111728,
        103929, 101037, 11319, 151645,
    };
    const u32 prompt_count = sizeof(prompt) / sizeof(prompt[0]);
    const u32 output_count = sizeof(expected) / sizeof(expected[0]);
    u32 next = 0;
    u64 graph_start, node_start, wait_start;
    graph_counts(&graph_start, &node_start, &wait_start);
    u64 start = sys_gettime();
    u64 prefill_end;
    u64 end;

    printf("QWEN CHAT START execution=user text=nihao prompt=%d "
           "generate=%d\n", prompt_count, output_count);
#ifdef QWEN_DIAGNOSTIC
    diagnostic_trace = true;
#endif
    for (u32 position = 0; position < prompt_count; position++) {
        if (qwen_step(prompt[position], position, true, &next) != 0) {
            return -1;
        }
        printf("QWEN PREFILL pos=%d input=%d next=%d execution=user\n",
               position, prompt[position], next);
    }
    prefill_end = sys_gettime();
    if (next != expected[0]) {
        printf("QWEN CHAT MISMATCH step=0 want=%d got=%d\n",
               expected[0], next);
        return -1;
    }
    printf("QWEN CHAT TOKEN step=0 id=%d PASS\n", next);
    for (u32 index = 1; index < output_count; index++) {
        if (qwen_step(next, prompt_count + index - 1, false, &next) != 0 ||
            next != expected[index]) {
            printf("QWEN CHAT MISMATCH step=%d want=%d got=%d\n",
                   index, expected[index], next);
            return -1;
        }
        printf("QWEN CHAT TOKEN step=%d id=%d PASS\n", index, next);
    }
    end = sys_gettime();
#ifdef QWEN_DIAGNOSTIC
    diagnostic_trace = false;
#endif
    printf("QWEN CHAT PASS tokens=108386,6313,104139,111728,"
           "103929,101037,11319,151645\n");
#ifndef QWEN_DIAGNOSTIC
    print_performance("regression", prompt_count, output_count,
                      prefill_end - start, end - prefill_end, end - start,
                      graph_start, node_start, wait_start);
#endif
    return 0;
}

static int run_challenge(void)
{
    static const u32 prompt[] = {
        151644, 8948, 198, 2610, 525, 264, 10950, 17847, 13, 151645,
        198, 151644, 872, 198, 14880, 11622, 105321, 104136, 100678,
        101916, 20412, 105681, 9370, 1773, 151645, 198, 151644, 77091,
        198,
    };
    const u32 prompt_count = sizeof(prompt) / sizeof(prompt[0]);
    u32 count = 0;
    u32 next = 0;
    u64 graph_start, node_start, wait_start;
    graph_counts(&graph_start, &node_start, &wait_start);
    u64 start = sys_gettime();
    u64 prefill_end;
    u64 end;

    printf("QWEN CHALLENGE START execution=user question=why-sky-blue "
           "prompt=%d max_new=%d oracle=none\n",
           prompt_count, QWEN_CHALLENGE_MAX_NEW);
    for (u32 position = 0; position < prompt_count; position++) {
        if (qwen_step(prompt[position], position, true, &next) != 0) {
            return -1;
        }
        printf("QWEN CHALLENGE PREFILL pos=%d input=%d next=%d "
               "execution=user\n", position, prompt[position], next);
    }
    prefill_end = sys_gettime();
    challenge_generated[count++] = next;
    printf("QWEN CHALLENGE TOKEN step=0 id=%d GENERATED\n", next);
    while (count < QWEN_CHALLENGE_MAX_NEW && next != QWEN_EOS_TOKEN) {
        if (qwen_step(next, prompt_count + count - 1, false, &next) != 0) {
            return -1;
        }
        challenge_generated[count] = next;
        printf("QWEN CHALLENGE TOKEN step=%d id=%d GENERATED\n",
               count, next);
        count++;
    }
    end = sys_gettime();
    printf("QWEN CHALLENGE GENERATED oracle=none count=%d eos=%d tokens=",
           count, challenge_generated[count - 1] == QWEN_EOS_TOKEN);
    for (u32 index = 0; index < count; index++) {
        printf(index ? ",%d" : "%d", challenge_generated[index]);
    }
    printf("\n");
#ifndef QWEN_DIAGNOSTIC
    print_performance("challenge", prompt_count, count,
                      prefill_end - start, end - prefill_end, end - start,
                      graph_start, node_start, wait_start);
#endif
    return 0;
}

static int cleanup_failure(u32 card, const char *operation, int status)
{
    printf("QWEN CLEANUP FAIL card=%d operation=%s status=%d\n",
           card, operation, status);
    return -1;
}

static int qwen_cleanup(void)
{
    int result = 0;

    for (u32 card = 0; card + 1 < card_count; card++) {
        if (hidden_transfers[card].state == TGPU_TRANSPORT_SOURCE_PENDING ||
            hidden_transfers[card].state == TGPU_TRANSPORT_TARGET_PENDING) {
            int status = tgpuTransportAbort(&hidden_transfers[card]);
            if (status != TGPU_SUCCESS) {
                result = cleanup_failure(card, "abort-hidden", status);
            }
        }
    }
    if (token_transfer.state == TGPU_TRANSPORT_SOURCE_PENDING ||
        token_transfer.state == TGPU_TRANSPORT_TARGET_PENDING) {
        int status = tgpuTransportAbort(&token_transfer);
        if (status != TGPU_SUCCESS) {
            result = cleanup_failure(QWEN_CARDS - 1, "abort-token", status);
        }
    }
    for (u32 card = 0; card < card_count; card++) {
        current_workspace = &workspace_cards[card];
        if (!workspace.context) {
            continue;
        }
        tgpuError_t status = tgpuSetDevice(card);
        if (status != tgpuSuccess) {
            result = cleanup_failure(card, "set-device-drain", status);
            continue;
        }
        if (workspace.stream) {
            status = tgpuStreamSynchronize(workspace.stream);
            if (status != tgpuSuccess) {
                result = cleanup_failure(card, "drain-stream", status);
            }
        }
    }
    if (result != 0) {
        return result;
    }
    for (u32 card = 0; card < card_count; card++) {
        void *allocations[] = {
            workspace_cards[card].single_args,
            workspace_cards[card].layer_args,
            workspace_cards[card].decode_state,
            workspace_cards[card].residual_a,
            workspace_cards[card].residual_b,
            workspace_cards[card].scratch_x,
            workspace_cards[card].scratch_q,
            workspace_cards[card].scratch_k,
            workspace_cards[card].scratch_v,
            workspace_cards[card].scores,
            workspace_cards[card].key_cache,
            workspace_cards[card].value_cache,
#ifdef QWEN_DIAGNOSTIC
            workspace_cards[card].diagnostic_device,
            workspace_cards[card].diagnostic_args,
#endif
            workspace_cards[card].weights,
            workspace_cards[card].sincos,
        };

        current_workspace = &workspace_cards[card];
        if (!workspace.context) {
            continue;
        }
        if (tgpuSetDevice(card) != tgpuSuccess) {
            result = cleanup_failure(card, "set-device-release", -1);
            continue;
        }
        if (workspace.token_exec) {
            tgpuError_t status = tgpuGraphExecDestroy(workspace.token_exec);
            if (status != tgpuSuccess) {
                result = cleanup_failure(card, "destroy-graph-exec", status);
                continue;
            }
        }
        if (workspace.stream) {
            tgpuError_t status = tgpuStreamDestroy(workspace.stream);
            if (status != tgpuSuccess) {
                result = cleanup_failure(card, "destroy-stream", status);
                continue;
            }
        }
        for (u32 index = 0;
             index < sizeof(allocations) / sizeof(allocations[0]); index++) {
            if (allocations[index]) {
                tgpuError_t status = tgpuFree(allocations[index]);
                if (status != tgpuSuccess) {
                    printf("QWEN CLEANUP FAIL card=%d operation=free-device "
                           "slot=%d status=%d\n", card, index, status);
                    result = -1;
                }
            }
        }
        if (workspace.control_host) {
            tgpuError_t status = tgpuFreeHost(workspace.control_host);
            if (status != tgpuSuccess) {
                result = cleanup_failure(card, "free-control-host", status);
            }
        }
#ifdef QWEN_DIAGNOSTIC
        if (workspace.diagnostic_host) {
            tgpuError_t status = tgpuFreeHost(workspace.diagnostic_host);
            if (status != tgpuSuccess) {
                result = cleanup_failure(card, "free-diagnostic-host", status);
            }
        }
#endif
    }
    if (result == 0) {
        printf("QWEN CLEANUP PASS cards=%d streams=drained resources=released\n",
               card_count);
    }
    return result;
}

int main(void)
{
    int status;

    status = sys_boot_gate_wait() == 0 ? qwen_initialize() : -1;

    if (status == 0) {
        printf("QWEN PERF SNAPSHOT phase=baseline\n");
        sys_gpu_dump_stats();
        status = run_reference();
    }
    if (status == 0) {
        printf("QWEN PERF SNAPSHOT phase=regression-complete\n");
        sys_gpu_dump_stats();
        status = run_challenge();
    }
    if (status == 0) {
        printf("QWEN PERF SNAPSHOT phase=challenge-complete\n");
        sys_gpu_dump_stats();
    }
    if (qwen_cleanup() != 0) {
        status = -1;
    }
    if (status != 0) {
        printf("QWEN USER FAIL status=%d error=%s\n",
               status, tgpuGetErrorName(tgpuPeekAtLastError()));
    } else {
        printf("QWEN TRANSPORT steps_bytes=%ld operations=%ld "
               "hidden_dma_per_token=%d token_dma_per_token=%d\n",
               (long)transport_bytes, (long)transport_operations,
               card_count == QWEN_CARDS ? 2 * (QWEN_CARDS - 1) : 0,
               card_count == QWEN_CARDS ? 2 : 0);
        printf("QWEN USER PASS execution=user graph_count=%d "
               "layers_per_graph=%d nodes_per_token=%d "
               "control_graphs=0 queue_depth=64\n",
               card_count, QWEN_LAYERS / card_count,
               QWEN_TOKEN_GRAPH_NODES);
    }
    sys_exit(status);
}
