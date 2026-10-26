# 第56章：多GPU模型分层实现

配套程序：U55；运行时使用 `UNIT=55`。

[U54](55-autoregressive-generation.md) 建立了固定形状的 token、logits 与停止合同；U55 使用六个不同的私有 Transformer 层检查跨卡状态。单卡阶段在卡零顺序执行层 0..5，六卡阶段让卡 `i` 保存并计算层 `i`；两个阶段分别验证六层数学链和卡身份。每条层间边界都将 32 字节 hidden 经 D2H、host stage、H2D 传输，目标卡等待完成后提交下一层。

```bash
make -C examples/tutorial run UNIT=55 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=55 PROFILE=reference DEVICES=6
make -C examples/tutorial build UNIT=55 PROFILE=development DEVICES=1
```

参考门禁累计 marker 为 56。单卡验证六层数学链，六卡额外验证五条边界、每卡层身份和计算票据。六卡工作沿单请求串行分片，不包含跨 token 流水；这个 H=8、vocab=8 固定程序不记录 tok/s。

## 1. 传输契约与离线答案

以下代码块均为仓库当前连续源码；相邻解释说明它如何限制资源与数据流。

### 1. 端点与窗口身份

`examples/tutorial/reference/user/transport.h` 第 1–52 行：

```c
#ifndef RVOS_TUTORIAL_TRANSPORT_H
#define RVOS_TUTORIAL_TRANSPORT_H

#include "runtime.h"

#define TU_TRANSPORT_PAGE 65536U
#define TU_TRANSPORT_SLOTS 4U
#define TU_TRANSPORT_ENDPOINTS 12U

typedef struct TuTransportEndpoint {
    TuRuntimeBuffer buffer;
    TuU32 device;
    TuU32 source_offset;
    TuU32 target_offset;
} TuTransportEndpoint;

typedef struct TuTransportWindow {
    unsigned char *host;
    TuU64 pin;
    TuU64 source_stream;
    TuU64 target_stream;
    TuU32 source;
    TuU32 target;
    TuU32 bytes;
    TuU32 state;
} TuTransportWindow;

typedef struct TuTransport {
    TuTransportEndpoint endpoints[TU_TRANSPORT_ENDPOINTS];
    TuTransportWindow windows[TU_TRANSPORT_SLOTS];
    TuU32 count;
} TuTransport;

/* Seven operations: endpoint, window, post, progress, complete, abort,
 * unregister.  A window is owned by the calling RVOS Task. */
TuS64 tu_transport_endpoint(TuTransport *transport, TuU32 index,
                            TuU32 device,
                            const TuRuntimeBuffer *buffer);
TuS64 tu_transport_endpoint_span(TuTransport *transport, TuU32 index,
                                 TuU32 device,
                                 const TuRuntimeBuffer *buffer,
                                 TuU32 source_offset, TuU32 target_offset);
TuS64 tu_transport_window(TuTransport *transport, TuU32 slot,
                          void *aligned_page);
TuS64 tu_transport_post(TuTransport *transport, TuU32 slot,
                        TuU32 source, TuU32 target, TuU32 bytes);
TuS64 tu_transport_progress(TuTransport *transport, TuU32 slot);
TuS64 tu_transport_complete(TuTransport *transport, TuU32 slot);
TuS64 tu_transport_abort(TuTransport *transport, TuU32 slot);
TuS64 tu_transport_unregister(TuTransport *transport, TuU32 slot);

#endif
```

端点明确记录卡号、BO 与源/目标偏移，因此 32 字节 hidden 可以从 arena 的 FINAL 发出、落到另一卡的 X。
窗口同时持有 host page、pin、两条 Stream 和当前状态。
四个槽是有限资源，不因六卡分片而扩成全局消息总线。
这个接口以源 D2H、固定主机页和目标 H2D 顺序交接 hidden。

### 2. 基础校验与端点注册

`examples/tutorial/reference/user/transport.c` 第 1–48 行：

```c
#include "transport.h"

#define TU_WINDOW_READY 1U
#define TU_WINDOW_D2H 2U
#define TU_WINDOW_H2D 3U

static void header(TuUapiHeader *value, TuU32 size)
{
    value->version = TU_UAPI_VERSION;
    value->size = size;
    value->reserved[0] = value->reserved[1] = 0;
}

static TuS64 on_card(TuU32 card, const TuTransportEndpoint *endpoint)
{
    TuRuntimeResolve current;
    TuS64 status = tu_runtime_set_device(card);

    if (status != TU_UAPI_OK)
        return status;
    status = tu_runtime_resolve(&current);
    if (status != TU_UAPI_OK)
        return status;
    return current.device == card &&
           current.context == endpoint->buffer.context &&
           current.resource_epoch == endpoint->buffer.resource_epoch ?
           TU_UAPI_OK : TU_UAPI_STALE;
}

TuS64 tu_transport_endpoint(TuTransport *transport, TuU32 index,
                            TuU32 device,
                            const TuRuntimeBuffer *buffer)
{
    return tu_transport_endpoint_span(transport, index, device, buffer,
                                      0U, 0U);
}

TuS64 tu_transport_endpoint_span(TuTransport *transport, TuU32 index,
                                 TuU32 device,
                                 const TuRuntimeBuffer *buffer,
                                 TuU32 source_offset, TuU32 target_offset)
{
    TuTransportEndpoint endpoint;
    TuS64 status;

    if (!transport || !buffer || index >= TU_TRANSPORT_ENDPOINTS ||
        device >= 6U || !buffer->context ||
        !buffer->bo || !buffer->resource_epoch ||
```

注册时只接受有 Context、BO 和匹配卡号的缓冲对象。
原有零偏移端点仍调用同一实现，保持 U43–U45 行为不变。
新 span 入口为每个边界指定不同源/目标偏移。
偏移先通过容量检查，不能把 arena 外的字节纳入 DMA。

### 3. 窗口与固定 host page

`examples/tutorial/reference/user/transport.c` 第 49–96 行：

```c
        buffer->bytes < TU_TRANSPORT_PAGE ||
        source_offset >= buffer->bytes || target_offset >= buffer->bytes)
        return TU_UAPI_INVALID;
    endpoint.buffer = *buffer;
    endpoint.device = device;
    endpoint.source_offset = source_offset;
    endpoint.target_offset = target_offset;
    status = on_card(device, &endpoint);
    if (status != TU_UAPI_OK)
        return status;
    transport->endpoints[index] = endpoint;
    if (transport->count <= index)
        transport->count = index + 1U;
    return TU_UAPI_OK;
}

TuS64 tu_transport_window(TuTransport *transport, TuU32 slot,
                          void *aligned_page)
{
    TuHostRegister request = {0};
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS || !aligned_page ||
        ((TuU64)(unsigned long)aligned_page & 4095U))
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state)
        return TU_UAPI_BUSY;
    header(&request.header, sizeof(request));
    request.user_va = (TuU64)(unsigned long)aligned_page;
    request.bytes = TU_TRANSPORT_PAGE;
    request.access = TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE;
    status = tu_gpu_request(TU_UAPI_HOST_REGISTER, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        window->host = aligned_page;
        window->pin = request.pin;
        window->state = TU_WINDOW_READY;
    }
    return status;
}

static TuS64 copy(TuTransport *transport, TuTransportWindow *window,
                  TuU32 endpoint_index, TuU64 stream, TuU32 direction)
{
    const TuTransportEndpoint *endpoint = &transport->endpoints[endpoint_index];
    TuCopyAsync request = {0};
```

窗口只能绑定一页对齐的 host 暂存区。
Pin 与 Stream 的所有权属于当前 Task，其他 Task 不能接管未完成传输。
创建失败沿依赖反向清理，避免只创建一半的双向通路。
每个逻辑窗口复用同一页，不为每条层边界另造一个大缓冲。

### 4. post 的数据范围

`examples/tutorial/reference/user/transport.c` 第 97–144 行：

```c
    TuS64 status = on_card(endpoint->device, endpoint);

    if (status != TU_UAPI_OK)
        return status;
    header(&request.header, sizeof(request));
    request.context = endpoint->buffer.context;
    request.stream = stream;
    request.pin = window->pin;
    request.bo = endpoint->buffer.bo;
    request.bo_offset = direction == TU_BO_COPY_D2H ?
                        endpoint->source_offset : endpoint->target_offset;
    request.bytes = window->bytes;
    request.direction = direction;
    return tu_gpu_request(TU_UAPI_COPY_ASYNC, &request, sizeof(request));
}

TuS64 tu_transport_post(TuTransport *transport, TuU32 slot,
                        TuU32 source, TuU32 target, TuU32 bytes)
{
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS ||
        source >= transport->count || target >= transport->count ||
        source == target || !bytes || bytes > TU_TRANSPORT_PAGE ||
        !transport->endpoints[source].buffer.bo ||
        !transport->endpoints[target].buffer.bo ||
        (transport->endpoints[source].buffer.bo ==
         transport->endpoints[target].buffer.bo &&
         transport->endpoints[source].device ==
         transport->endpoints[target].device) ||
        bytes > transport->endpoints[source].buffer.bytes -
                transport->endpoints[source].source_offset ||
        bytes > transport->endpoints[target].buffer.bytes -
                transport->endpoints[target].target_offset)
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state != TU_WINDOW_READY)
        return window->state ? TU_UAPI_BUSY : TU_UAPI_STALE;
    window->source = source;
    window->target = target;
    window->bytes = bytes;
    status = on_card(transport->endpoints[source].device,
                     &transport->endpoints[source]);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_runtime_stream_create(&window->source_stream);
    if (status != TU_UAPI_OK)
```

post 检查 source、target 与字节数，禁止自己传给自己。
32 字节长度对应八个 FP32 hidden 字，不包含 KV 或权重。
源 BO 的 offset 与目标 BO 的 offset 分别验证，源与目标可以位于不同卡。
接纳后窗口状态改变，重复 post 不能覆盖尚未完成的传输。

### 5. progress 的真实复制

`examples/tutorial/reference/user/transport.c` 第 145–192 行：

```c
        return status;
    status = on_card(transport->endpoints[target].device,
                     &transport->endpoints[target]);
    if (status == TU_UAPI_OK)
        status = tu_runtime_stream_create(&window->target_stream);
    if (status != TU_UAPI_OK) {
        (void)tu_runtime_stream_destroy(window->source_stream);
        window->source_stream = 0;
        return status;
    }
    status = copy(transport, window, source, window->source_stream,
                  TU_BO_COPY_D2H);
    if (status != TU_UAPI_OK) {
        (void)tu_runtime_stream_destroy(window->target_stream);
        (void)tu_runtime_stream_destroy(window->source_stream);
        window->target_stream = window->source_stream = 0;
        return status;
    }
    window->state = TU_WINDOW_D2H;
    return TU_UAPI_OK;
}

TuS64 tu_transport_progress(TuTransport *transport, TuU32 slot)
{
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS)
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state != TU_WINDOW_D2H)
        return TU_UAPI_INVALID;
    status = tu_runtime_stream_sync(window->source_stream);
    if (status != TU_UAPI_OK)
        return status;
    status = copy(transport, window, window->target,
                  window->target_stream, TU_BO_COPY_H2D);
    if (status == TU_UAPI_OK)
        window->state = TU_WINDOW_H2D;
    return status;
}

static TuS64 quiet(TuTransportWindow *window)
{
    TuS64 result = TU_UAPI_OK;
    TuS64 status;

    if (window->source_stream) {
```

进度推进由源卡 D2H 到 host stage，再由 host stage H2D 到目标卡。
目标层的计算必须在 H2D 完成后开始，不能直接读取主机数组作为下一层输入。
两张卡各自使用已有 Copy Engine、Stream 和 Fence 机制。
任一阶段失败都保留可观察状态，不能伪装成成功边界。

## 2. 层数据与单卡参考

### 6. 完成、取消与安静条件

`examples/tutorial/reference/user/transport.c` 第 193–240 行：

```c
        status = tu_runtime_stream_sync(window->source_stream);
        if (status != TU_UAPI_OK)
            result = status;
    }
    if (window->target_stream) {
        status = tu_runtime_stream_sync(window->target_stream);
        if (status != TU_UAPI_OK)
            result = status;
    }
    if (result != TU_UAPI_OK)
        return result;
    if (window->source_stream &&
        tu_runtime_stream_destroy(window->source_stream) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    if (window->target_stream &&
        tu_runtime_stream_destroy(window->target_stream) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    window->source_stream = window->target_stream = 0;
    window->state = TU_WINDOW_READY;
    return TU_UAPI_OK;
}

TuS64 tu_transport_complete(TuTransport *transport, TuU32 slot)
{
    if (!transport || slot >= TU_TRANSPORT_SLOTS ||
        transport->windows[slot].state != TU_WINDOW_H2D)
        return TU_UAPI_INVALID;
    return quiet(&transport->windows[slot]);
}

TuS64 tu_transport_abort(TuTransport *transport, TuU32 slot)
{
    if (!transport || slot >= TU_TRANSPORT_SLOTS)
        return TU_UAPI_INVALID;
    if (transport->windows[slot].state == TU_WINDOW_READY)
        return TU_UAPI_OK;
    if (transport->windows[slot].state != TU_WINDOW_D2H &&
        transport->windows[slot].state != TU_WINDOW_H2D)
        return TU_UAPI_STALE;
    return quiet(&transport->windows[slot]);
}

TuS64 tu_transport_unregister(TuTransport *transport, TuU32 slot)
{
    TuHostUnregister request = {0};
    TuTransportWindow *window;
    TuS64 status;

```

complete 只在源与目标传输都退休后让窗口回到可重用状态。
abort 也必须等 DMA 静止，才可以释放 pin 与窗口资源。
状态机使相同窗口在下一个 token 边界被安全复用。
没有这些完成检查，六卡循环可能在上一 token 尚未写入时继续计算。

### 7. 注销收尾

`examples/tutorial/reference/user/transport.c` 第 241–256 行：

```c
    if (!transport || slot >= TU_TRANSPORT_SLOTS)
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state != TU_WINDOW_READY)
        return window->state ? TU_UAPI_BUSY : TU_UAPI_STALE;
    header(&request.header, sizeof(request));
    request.pin = window->pin;
    status = tu_gpu_request(TU_UAPI_HOST_UNREGISTER, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        window->pin = 0;
        window->host = 0;
        window->state = 0;
    }
    return status;
}
```

注销只对已回到空闲状态的窗口成功。
Pin 与 Stream 先释放，再清除结构中的身份字段。
这个小收尾避免用户任务退出时仍持有 host DMA 页。
后续单卡阶段不会携带六卡窗口残留。

### 8. 六层离线期望

`examples/tutorial/transformer_oracle.py` 第 181–224 行：

```python
                                 len(prompt) + number, keys, values, rope)
        generated.append(tokens)
        generated_logits.append(logits_list)
        generated_hidden.append(hidden_list)
    if any(len(tokens) != 2 or tokens[-1] != 7 for tokens in generated):
        raise SystemExit("fixture must yield two generated tokens and natural EOS")
    six_head = head.copy()
    six_head[1] = bits(3.0)
    six_keys, six_values = [[] for _ in range(LAYERS)], [[] for _ in range(LAYERS)]
    six_layers, six_tokens, six_logits = [], [], []
    for position in range(3):
        token = prompts[0][position] if position < 2 else six_tokens[0]
        x = embedding[token]
        position_layers = []
        for layer in range(LAYERS):
            current = layer_step(words[layer], x, position,
                                 six_keys[layer], six_values[layer], rope)
            x = current["final"]
            position_layers.append([bits(value) for value in x])
        six_layers.append(position_layers)
        if position >= 1:
            logits = gemv(six_head, 0, norm(x), VOCAB)
            six_logits.append([bits(value) for value in logits])
            six_tokens.append(max(range(VOCAB), key=lambda i: logits[i]))
    if six_tokens != [1, 7]:
        raise SystemExit("six-layer fixture must decode once and reach EOS")
    lines = ["/* Generated solely by transformer_oracle.py; no GPU readback. */",
             "#ifndef RVOS_TUTORIAL_TRANSFORMER_ORACLE_GENERATED_H",
             "#define RVOS_TUTORIAL_TRANSFORMER_ORACLE_GENERATED_H"]
    lines += emit_array("tu_t_weights", words, "[6][524]")
    lines += emit_array("tu_t_embedding", [[bits(v) for v in row] for row in embedding], "[8][8]")
    lines += emit_array("tu_t_gamma", [bits(1.0)] * H, "[8]")
    lines += emit_array("tu_t_rope", [[bits(v) for v in row] for row in rope], "[8][4]")
    lines += emit_array("tu_t_head", head, "[8][8]")
    lines += emit_array("tu_t_six_head", six_head, "[8][8]")
    lines += emit_array("tu_t_prompts", prompts, "[2][2]")
    lines += emit_array("tu_t_generated", generated, "[2][2]")
    lines += emit_array("tu_t_generated_logits", generated_logits, "[2][2][8]")
    lines += emit_array("tu_t_generated_hidden", generated_hidden, "[2][2][8]")
    lines += emit_array("tu_t_six_layers", six_layers, "[3][6][8]")
    lines += emit_array("tu_t_six_tokens", six_tokens, "[2]")
    lines += emit_array("tu_t_six_logits", six_logits, "[2][8]")
    for field, length in FIELDS:
        lines += emit_array(f"tu_t_expected_{field}",
```

离线循环为每一层保留独立 K/V 序列。
每个 token 先穿过层零到层五，再计算最终 logits。
六层权重因子不同，任一层顺序或卡号交换都会改变中间 hidden。
期望 token [1,7] 由离线 head 决定，第二个 token 自然结束生成。

### 9. 层号对应的权重槽

`examples/tutorial/reference/user/transformer.c` 第 145–190 行：

```c
    request.param_bytes = sizeof(params);
    request.grid = grid;
    request.block = block;
    request.shared_bytes = shared;
    status = call(TU_UAPI_LAUNCH_SYNC, &request, sizeof(request));
    if (status == TU_UAPI_EXECUTION || status == TU_UAPI_STALE)
        session->failed = 1U;
    return status;
}

TuS64 tu_transformer_step(TuTransformer *session, TuU32 position)
{
    if (!session || session->failed)
        return TU_UAPI_INVALID;
    if (position >= TU_TRANSFORMER_MAX_SEQ ||
        position != session->position) {
        session->failed = 1U;
        return TU_UAPI_INVALID;
    }
    ++session->position;
    return TU_UAPI_OK;
}

TuS64 tu_transformer_layer(TuTransformer *session, TuU32 layer,
                           TuU32 position)
{
    TuU32 base = TU_T_LAYER_BASE + layer * TU_T_LAYER_STRIDE;
    TuU32 kc = TU_T_KV(layer, TU_T_KCACHE);
    TuU32 vc = TU_T_KV(layer, TU_T_VCACHE);
    TuU32 rope = TU_T_ROPE + position * 16U;
    TuS64 status;
    TuU32 norm1[8] = {TU_T_VA(TU_T_X), TU_T_VA(TU_T_GAMMA1),
                      TU_T_VA(TU_T_N1), TU_T_VA(TU_T_MIDDLE),
                      8U, 0x3727c5acU, 0x41000000U, 0x3f800000U};
    TuU32 q[7] = {TU_T_VA(base + TU_T_WQ), TU_T_VA(TU_T_N1),
                  TU_T_VA(base + TU_T_BQ), TU_T_VA(TU_T_Q), 8U, 8U, 1U};
    TuU32 k[7] = {TU_T_VA(base + TU_T_WK), TU_T_VA(TU_T_N1),
                  TU_T_VA(base + TU_T_BK), TU_T_VA(TU_T_K), 8U, 4U, 1U};
    TuU32 v[7] = {TU_T_VA(base + TU_T_WV), TU_T_VA(TU_T_N1),
                  TU_T_VA(base + TU_T_BV), TU_T_VA(TU_T_V), 8U, 4U, 1U};
    TuU32 rotate[6] = {TU_T_VA(TU_T_Q), TU_T_VA(TU_T_K),
                       TU_T_VA(rope), TU_T_VA(rope + 8U),
                       TU_T_VA(TU_T_QR), TU_T_VA(TU_T_KR)};
    TuU32 append[5] = {TU_T_VA(TU_T_KR), TU_T_VA(TU_T_V),
                        TU_T_VA(kc + position * 16U),
                        TU_T_VA(vc + position * 16U), 4U};
```

layer 参数决定每个 GEMV 从哪个 4 KiB 权重槽取数，也决定 KV 缓存槽。
输入 X 是当前卡收到的 hidden，输出 FINAL 是下一边界的来源。
一个卡只装其负责层的权重，不能靠在六张卡上复制整个模型来通过。
参数地址仍落在每卡唯一的 64 KiB arena 中。

### 10. 同一卡的层内数据流

`examples/tutorial/reference/user/transformer.c` 第 191–240 行：

```c
    TuU32 out[7] = {TU_T_VA(base + TU_T_WO),
                    TU_T_VA(TU_T_ATTENTION), 0U,
                    TU_T_VA(TU_T_O), 8U, 8U, 0U};
    TuU32 residual1[4] = {TU_T_VA(TU_T_O), TU_T_VA(TU_T_X),
                           TU_T_VA(TU_T_RESID1), 8U};
    TuU32 norm2[8] = {TU_T_VA(TU_T_RESID1), TU_T_VA(TU_T_GAMMA2),
                      TU_T_VA(TU_T_N2), TU_T_VA(TU_T_MIDDLE),
                      8U, 0x3727c5acU, 0x41000000U, 0x3f800000U};
    TuU32 gate[7] = {TU_T_VA(base + TU_T_WG), TU_T_VA(TU_T_N2),
                     TU_T_VA(base + TU_T_BG), TU_T_VA(TU_T_GATE),
                     8U, 12U, 1U};
    TuU32 up[7] = {TU_T_VA(base + TU_T_WU), TU_T_VA(TU_T_N2),
                   TU_T_VA(base + TU_T_BU), TU_T_VA(TU_T_UP),
                   8U, 12U, 1U};
    TuU32 swiglu[5] = {TU_T_VA(TU_T_GATE), TU_T_VA(TU_T_UP),
                       TU_T_VA(TU_T_SWIGLU), 12U, 0x3f800000U};
    TuU32 down[7] = {TU_T_VA(base + TU_T_WD), TU_T_VA(TU_T_SWIGLU),
                     0U, TU_T_VA(TU_T_DOWN), 12U, 8U, 0U};
    TuU32 residual2[4] = {TU_T_VA(TU_T_DOWN), TU_T_VA(TU_T_RESID1),
                           TU_T_VA(TU_T_FINAL), 8U};

    if (!session || session->failed || !session->function || layer >= 6U ||
        position >= TU_TRANSFORMER_MAX_SEQ || position != session->position) {
        if (session)
            session->failed = 1U;
        return TU_UAPI_INVALID;
    }
#define RUN(op, args, grid, block, shared) \
    do { \
        status = tu_transformer_launch(session, op, args, \
                                      sizeof(args) / sizeof(args[0]), \
                                      grid, block, shared); \
        if (status != TU_UAPI_OK) goto failed; \
    } while (0)
    RUN(TU_TRANSFORMER_RMSNORM, norm1, 1U, 128U, 512U);
    RUN(TU_TRANSFORMER_GEMV, q, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_GEMV, k, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_GEMV, v, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_ROPE, rotate, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_APPEND, append, 1U, 32U, 0U);
    for (TuU32 head = 0; head < 2U; ++head) {
        TuU32 qk[6] = {TU_T_VA(TU_T_QR + head * 16U), TU_T_VA(kc),
                       TU_T_VA(TU_T_SCORES + head * 32U),
                       4U, position + 1U, 0x3f000000U};
        TuU32 softmax[4] = {TU_T_VA(TU_T_SCORES + head * 32U),
                            TU_T_VA(TU_T_PROBS + head * 32U),
                            TU_T_VA(TU_T_MIDDLE), position + 1U};
        TuU32 pv[5] = {TU_T_VA(TU_T_PROBS + head * 32U), TU_T_VA(vc),
                       TU_T_VA(TU_T_ATTENTION + head * 16U),
                       4U, position + 1U};
```

注意力投影与 MLP 操作沿用 U53 的设备算子。
层间只传最终八维 hidden，不跨卡共享 Q/K/V 缓存。
每卡自己的 KV 随 token 位置追加，下一 token 会回到相同卡的相同层。
固定顺序保证多卡与单卡参考使用同样的数学图。

### 11. 提交与失败终止

`examples/tutorial/reference/user/transformer.c` 第 241–255 行：

```c
        RUN(TU_TRANSFORMER_QK, qk, 1U, 32U, 0U);
        RUN(TU_TRANSFORMER_SOFTMAX, softmax, 1U, 32U, 0U);
        RUN(TU_TRANSFORMER_PV, pv, 1U, 32U, 0U);
    }
    RUN(TU_TRANSFORMER_GEMV, out, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_RESIDUAL, residual1, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_RMSNORM, norm2, 1U, 128U, 512U);
    RUN(TU_TRANSFORMER_GEMV, gate, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_GEMV, up, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_SWIGLU, swiglu, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_GEMV, down, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_RESIDUAL, residual2, 1U, 32U, 0U);
#undef RUN
    return TU_UAPI_OK;
failed:
```

每一步都经组合 Module 的同步提交返回。
某层失败时不会继续把无效 hidden 送往下游卡。
只有层完整成功才允许推进该层的位置。
六卡对每个 token 顺序接力，当前阶段的目标是验证分片边界和结果；正式吞吐样本见 [U60](../part-12-integrated-system/61-integrated-system-workload.md#正式-qwen-性能运行)。

## 3. 六卡边界核验

### 12. 静态资源与比较器

`examples/tutorial/tests/user/u55.c` 第 1–47 行：

```c
#include "transformer.h"
#include "transformer_layout.h"
#include "transformer_oracle_generated.h"
#include "transport.h"

#define POISON 0xdeadbeefU

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static TuTransformer sessions[6];
static TuTransport transport;
_Alignas(4096) static unsigned char stage_page[TU_TRANSPORT_PAGE];
static TuU32 arena_seed[TU_TRANSFORMER_ARENA / 4U];
static TuU32 hidden[8], logits[8], token;
static TuU32 reference_hidden[2][8], reference_logits[2][8];
static TuU32 reference_token[2];

static int near_fp(TuU32 actual, TuU32 expected)
{
    TuU32 a, b;
    if ((actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    a = actual & 0x80000000U ? ~actual : actual ^ 0x80000000U;
    b = expected & 0x80000000U ? ~expected : expected ^ 0x80000000U;
    return a >= b ? a - b <= 8192U : b - a <= 8192U;
}

static int equal8(const TuU32 *actual, const unsigned int *expected)
{
    for (TuU32 i = 0; i < 8U; ++i)
        if (!near_fp(actual[i], expected[i]))
            return -1;
    return 0;
}

static int seed(TuTransformer *session, TuU32 card, int distributed)
{
    TuU32 bytes = (TuU32)(tu_user_gpu_transformer_bundle_end -
                           tu_user_gpu_transformer_bundle_start);
    if (tu_transformer_open(session, card,
                            tu_user_gpu_transformer_bundle_start,
                            bytes) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < TU_TRANSFORMER_ARENA / 4U; ++i)
        arena_seed[i] = POISON;
    if (tu_transformer_copy(session, 0U, arena_seed,
```

六个会话数组只在多卡阶段同时有效。
单卡参考数组保存每步的最终 hidden、logits 和 token。
比较器拒绝非有限值，再按 ULP 容忍数值核舍入差异。
host stage_page 仅用于传输和验证，不执行任何矩阵或注意力算术。

### 13. 单卡与分片的权重驻留

`examples/tutorial/tests/user/u55.c` 第 48–94 行：

```c
                            TU_TRANSFORMER_ARENA,
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(session, TU_T_GAMMA1,
                            (void *)tu_t_gamma, sizeof(tu_t_gamma),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(session, TU_T_GAMMA2,
                            (void *)tu_t_gamma, sizeof(tu_t_gamma),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(session, TU_T_ROPE,
                            (void *)tu_t_rope, sizeof(tu_t_rope),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    if (!distributed) {
        for (TuU32 layer = 0; layer < 6U; ++layer)
            if (tu_transformer_copy(session, TU_T_LAYER(layer, 0U),
                                    (void *)tu_t_weights[layer],
                                    sizeof(tu_t_weights[layer]),
                                    TU_BO_COPY_H2D) != TU_UAPI_OK)
                return -1;
    } else if (tu_transformer_copy(session, TU_T_LAYER(card, 0U),
                                   (void *)tu_t_weights[card],
                                   sizeof(tu_t_weights[card]),
                                   TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    if ((!distributed || card == 0U) &&
        tu_transformer_copy(session, TU_T_EMBED,
                            (void *)tu_t_embedding, sizeof(tu_t_embedding),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    if ((!distributed || card == 5U) &&
        tu_transformer_copy(session, TU_T_HEAD,
                            (void *)tu_t_six_head, sizeof(tu_t_six_head),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    return 0;
}

static int read_hidden(TuTransformer *session, TuU32 position,
                       TuU32 layer)
{
    if (tu_transformer_copy(session, TU_T_FINAL, hidden, 32U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK ||
        equal8(hidden, tu_t_six_layers[position][layer]))
        return -1;
    return 0;
}

```

单卡参考顺序上传六个不同层的权重，分片阶段每卡只上传自己的 layer 编号。
gamma 与 RoPE 表在每卡复用，但 KV 缓存仍按层独立。
只有首卡需要 embedding，只有末卡需要六层 head。
poison 初始化让未写入的权重或缓存不能偶然看成有效零值。

### 14. 逐层输出和单卡参考

`examples/tutorial/tests/user/u55.c` 第 95–141 行：

```c
static int read_head(TuTransformer *session, TuU32 index, int six)
{
    if (tu_transformer_head(session) != TU_UAPI_OK ||
        tu_transformer_copy(session, TU_T_LOGITS, logits, 32U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK ||
        tu_transformer_copy(session, TU_T_TOKEN, &token, 4U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK ||
        equal8(logits, tu_t_six_logits[index]) ||
        token != tu_t_six_tokens[index])
        return -1;
    if (six) {
        if (token != reference_token[index] ||
            equal8(logits, reference_logits[index]) ||
            equal8(hidden, reference_hidden[index]))
            return -1;
    } else {
        reference_token[index] = token;
        for (TuU32 i = 0; i < 8U; ++i) {
            reference_hidden[index][i] = hidden[i];
            reference_logits[index][i] = logits[i];
        }
    }
    return 0;
}

static int single_card_reference(void)
{
    TuTransformer *session = &sessions[0];
    int result = -1;
    if (seed(session, 0U, 0))
        goto done;
    for (TuU32 position = 0; position < 3U; ++position) {
        TuU32 input_token = position < 2U ? tu_t_prompts[0][position] :
                             reference_token[0];
        if (tu_transformer_embed(session, input_token) != TU_UAPI_OK)
            goto done;
        for (TuU32 layer = 0; layer < 6U; ++layer) {
            if (tu_transformer_layer(session, layer, position) != TU_UAPI_OK ||
                read_hidden(session, position, layer))
                goto done;
            if (layer != 5U &&
                tu_transformer_copy(session, TU_T_X, hidden, 32U,
                                    TU_BO_COPY_H2D) != TU_UAPI_OK)
                goto done;
        }
        if (tu_transformer_step(session, position) != TU_UAPI_OK ||
            (position >= 1U && read_head(session, position - 1U, 0)))
```

每跑完一层就读回八维 FINAL，与离线六层 oracle 的对应位置比较。
单卡模式把层输出作为下一层 X，经过六层后记录 head 结果。
该参考先执行并关闭资源，随后才进入六卡阶段，满足 Module/BO/Stream 全局容量。
对比包含中间层，无法靠只调整最后 LM head 掩盖错误。

### 15. 跨卡主机中转

每个跨卡边界都通过真实 `host-stage` 把前一张卡的输出送到下一张卡，并核对传输后的值；对应源码见 `examples/tutorial/tests/user/u55.c` 第 142–188 行：

```c
            goto done;
    }
    result = 0;
done:
    if (session->context && tu_transformer_close(session) != TU_UAPI_OK)
        result = -1;
    return result;
}

static int six_card_partition(void)
{
    TuU32 transferred = 0;
    int result = -1, window_ready = 0;
    for (TuU32 card = 0; card < 6U; ++card) {
        TuRuntimeBuffer buffer;
        if (seed(&sessions[card], card, 1))
            goto done;
        buffer.context = sessions[card].context;
        buffer.bo = sessions[card].bo;
        buffer.resource_epoch = sessions[card].resource_epoch;
        buffer.bytes = TU_TRANSFORMER_ARENA;
        if (tu_transport_endpoint_span(&transport, card, card, &buffer,
                                       TU_T_FINAL, TU_T_X) != TU_UAPI_OK)
            goto done;
    }
    if (tu_transport_window(&transport, 0U, stage_page) != TU_UAPI_OK)
        goto done;
    window_ready = 1;
    for (TuU32 position = 0; position < 3U; ++position) {
        TuU32 input_token = position < 2U ? tu_t_prompts[0][position] :
                             reference_token[0];
        if (tu_transformer_embed(&sessions[0], input_token) != TU_UAPI_OK)
            goto done;
        for (TuU32 layer = 0; layer < 6U; ++layer) {
            if (tu_transformer_layer(&sessions[layer], layer, position) !=
                    TU_UAPI_OK ||
                read_hidden(&sessions[layer], position, layer) ||
                tu_transformer_step(&sessions[layer], position) != TU_UAPI_OK)
                goto done;
            if (layer == 5U)
                continue;
            if (tu_transport_post(&transport, 0U, layer, layer + 1U,
                                  32U) != TU_UAPI_OK ||
                tu_transport_progress(&transport, 0U) != TU_UAPI_OK ||
                tu_transport_complete(&transport, 0U) != TU_UAPI_OK)
                goto done;
            ++transferred;
```

五个相邻卡端点被注册为明确的 offset span。
每个 token 在层零至层五之间依次调用 post、progress、complete。
传输完成后读回目标 X，与离线 hidden 逐项对照，并核对源/目标的 Copy 票据。
层五产生 logits 后与单卡参考和离线答案双重比较。

### 16. 三位置与资源回收

`examples/tutorial/tests/user/u55.c` 第 189–235 行：

```c
            if (equal8((const TuU32 *)stage_page,
                       tu_t_six_layers[position][layer]) ||
                tu_transformer_copy(&sessions[layer + 1U], TU_T_X,
                                    hidden, 32U,
                                    TU_BO_COPY_D2H) != TU_UAPI_OK ||
                equal8(hidden, tu_t_six_layers[position][layer]))
                goto done;
        }
        if (position >= 1U &&
            read_head(&sessions[5], position - 1U, 1))
            goto done;
    }
    if (transferred != 15U)
        goto done;
    result = 0;
done:
    if (window_ready) {
        if (transport.windows[0].state != 1U &&
            tu_transport_abort(&transport, 0U) != TU_UAPI_OK)
            result = -1;
        if (tu_transport_unregister(&transport, 0U) != TU_UAPI_OK)
            result = -1;
    }
    for (TuU32 card = 0; card < 6U; ++card)
        if (sessions[card].context &&
            tu_transformer_close(&sessions[card]) != TU_UAPI_OK)
            result = -1;
    return result;
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    (void)slot;
    query.header.version = TU_UAPI_VERSION;
    query.header.size = sizeof(query);
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U) ||
        tu_user_yield() != TU_UAPI_OK)
        return 1;
    if (single_card_reference())
        return 2;
    if (query.count == 6U && six_card_partition())
        return 3;
    return 0;
}
```

两个提示 token 加一个生成 token 形成三个位置，因此五条边界总共提交十五次。下一 token 的输入来自已生成 token，各层保留自己的历史 KV。窗口注销和六个会话关闭在结束时逐一检查返回码。本章按 token 顺序执行六卡分层，并验收跨卡数据传递与资源回收。

### 17. 每卡计算票据

`examples/tutorial/tests/units/u55.c` 第 1–38 行：

```c
#include "tu_test_support.h"
#include "tu_engine_abi.h"

static u64 read64(const TuPciDevice *card, u32 lo, u32 hi)
{
    volatile u32 *base = (volatile u32 *)card->bar[0].addr;
    u32 first, last, low;
    do {
        first = base[hi / 4U];
        low = base[lo / 4U];
        last = base[hi / 4U];
    } while (first != last);
    return ((u64)last << 32) | low;
}

int tu_test_unit55(void)
{
    u64 before[TU_CARD_COUNT], after, completed;
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (tu_bo_rebase_idle_card(card))
            return -1;
        before[card] = read64(&tu_devices[card],
                              TU_REG_COMPUTE_ACCEPTED_LO,
                              TU_REG_COMPUTE_ACCEPTED_HI);
    }
    if (tu_run_user_unit(55U))
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        after = read64(&tu_devices[card], TU_REG_COMPUTE_ACCEPTED_LO,
                       TU_REG_COMPUTE_ACCEPTED_HI);
        completed = read64(&tu_devices[card], TU_REG_COMPUTE_DONE_LO,
                            TU_REG_COMPUTE_DONE_HI);
        if (after <= before[card] || completed != after)
            return -1;
    }
    tu_puts("TU U55 CHECK layers=6 distinct=1 boundaries=5 transfer=post-progress-complete hidden=32 tickets=all-cards\n");
    return 0;
}
```

固定测试读取每张卡的 compute accepted 与 completed 计数。
六卡运行后每卡必须新增计算票据，而完成数等于接纳数。
这样可以排除只由首卡计算、其余卡做内存拷贝的假分片。
票据从设备 MMIO 读取，再同用户层号与实际卡序匹配。

## 4. 层间关系与参照

六卡第 `i` 张卡的可变状态只有第 `i` 层权重和对应 KV；输入来自前一卡完成后的 H2D，输出是下一卡 D2H 的源。五条边界每个位置各运行一次，三个位置共十五次；最后卡输出的 token 和 logits 与先前单卡参考一致。每卡 compute accepted/done 的硬件票据排除空卡，逐层 hidden 比较排除错位权重。

[Level Zero 命令队列规范](https://oneapi-src.github.io/level-zero-spec/level-zero/latest/core/api/apis/command_queue.html) 与 [CUDA 异步执行说明](https://docs.nvidia.com/cuda/cuda-programming-guide/02-basics/asynchronous-execution.html) 都强调队列操作的同步依赖。本例的层间复制使用 RVOS host-staged transport，按 D2H 完成、主机交接、H2D 完成的次序推进；[U56](57-asynchronous-fast-operators.md) 将在相同队列与 Event 合同下引入受限 Host Fast 数值操作。
