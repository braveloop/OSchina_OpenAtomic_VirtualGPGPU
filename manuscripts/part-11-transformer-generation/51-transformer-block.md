# U51：私有单层 Transformer 的真实设备路径

[U50](../part-10-operators-model-assets/50-model-import.md) 已验证小资产进入 GEMV 的布局；U51 把 U46–U49 的数值核连成一个单层前向步骤。它使用确定性的 H=8、Q heads=2、KV heads=1、head_dim=4、FFN=12、vocab=8、max_seq=8 形状，专门检查设备路径、缓存边界和位置推进。CPU 管理资源、编排参数并比较读回，张量算术由软件 GPGPU 执行；本章的固定程序只报告正确性，不计 token 吞吐。

运行门禁：

```bash
make -C examples/tutorial run UNIT=51 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=51 PROFILE=reference DEVICES=6
make -C examples/tutorial build UNIT=51 PROFILE=development DEVICES=1
```

成功时单卡与六卡都含 `TU UNIT PASS unit=51`，累计 marker 数为 52。U51 保持设备等级 24；新 RoPE 核复用现有 RV32 FP32 指令与预计算三角表。一个组合程序和一个 64 KiB arena 对应每张卡的一个会话，因此不会用多个 Module 偷换单层算子语义。

## 1. 名称、形状与状态

下列源码是当前仓库的连续原文，区间以文件中的一基行号标识。每段代码后解释它怎样影响执行或失败路径。

### 1. 会话与算子契约

`examples/tutorial/reference/user/transformer.h` 第 1–57 行：

```c
#ifndef RVOS_TUTORIAL_TRANSFORMER_H
#define RVOS_TUTORIAL_TRANSFORMER_H

#include "runtime.h"

#define TU_TRANSFORMER_HIDDEN 8U
#define TU_TRANSFORMER_Q_HEADS 2U
#define TU_TRANSFORMER_KV_HEADS 1U
#define TU_TRANSFORMER_HEAD_DIM 4U
#define TU_TRANSFORMER_FFN 12U
#define TU_TRANSFORMER_VOCAB 8U
#define TU_TRANSFORMER_MAX_SEQ 8U
#define TU_TRANSFORMER_ARENA 65536U
#define TU_TRANSFORMER_VA 0x40000U

enum TuTransformerOp {
    TU_TRANSFORMER_GEMV,
    TU_TRANSFORMER_RMSNORM,
    TU_TRANSFORMER_APPEND,
    TU_TRANSFORMER_QK,
    TU_TRANSFORMER_SOFTMAX,
    TU_TRANSFORMER_PV,
    TU_TRANSFORMER_SWIGLU,
    TU_TRANSFORMER_RESIDUAL,
    TU_TRANSFORMER_ROPE,
    TU_TRANSFORMER_EMBED,
    TU_TRANSFORMER_ARGMAX
};

typedef struct TuTransformer {
    TuU64 context;
    TuU64 resource_epoch;
    TuU64 bo;
    TuU64 module;
    TuU64 function;
    TuU32 card;
    TuU32 position;
    TuU32 failed;
    TuU32 reserved;
    TuU32 mapped;
} TuTransformer;

TuS64 tu_transformer_open(TuTransformer *session, TuU32 card,
                          const unsigned char *image, TuU32 image_bytes);
TuS64 tu_transformer_copy(TuTransformer *session, TuU32 offset,
                          void *host, TuU32 bytes, TuU32 direction);
TuS64 tu_transformer_launch(TuTransformer *session, TuU32 operation,
                            const TuU32 *arguments, TuU32 words,
                            TuU32 grid, TuU32 block, TuU32 shared);
TuS64 tu_transformer_step(TuTransformer *session, TuU32 position);
TuS64 tu_transformer_layer(TuTransformer *session, TuU32 layer,
                           TuU32 position);
TuS64 tu_transformer_embed(TuTransformer *session, TuU32 token);
TuS64 tu_transformer_head(TuTransformer *session);
TuS64 tu_transformer_close(TuTransformer *session);

#endif
```

固定维度首先把 Q 头数二与 KV 头数一写进接口，二者并不相等。
会话只保存资源身份、当前位置和失败位，不缓存 GPU 中间值。
枚举把每个可观测步骤命名，便于测试逐步检查。
64 KiB 是每张卡的唯一模型 arena，避免把多层权重复制成多个 Module。

### 2. arena 的固定偏移

`examples/tutorial/reference/user/transformer_layout.h` 第 1–55 行：

```c
#ifndef RVOS_TUTORIAL_TRANSFORMER_LAYOUT_H
#define RVOS_TUTORIAL_TRANSFORMER_LAYOUT_H

/* Offsets in the single 64 KiB BO owned by a TuTransformer session. */
#define TU_T_EMBED 0x0000U
#define TU_T_X 0x0200U
#define TU_T_N1 0x0240U
#define TU_T_Q 0x0280U
#define TU_T_K 0x02c0U
#define TU_T_V 0x0300U
#define TU_T_QR 0x0340U
#define TU_T_KR 0x0380U
#define TU_T_KCACHE 0x8000U
#define TU_T_VCACHE 0x8080U
#define TU_T_SCORES 0x04c0U
#define TU_T_PROBS 0x0500U
#define TU_T_MIDDLE 0x0540U
#define TU_T_ATTENTION 0x0580U
#define TU_T_O 0x05c0U
#define TU_T_RESID1 0x0600U
#define TU_T_N2 0x0640U
#define TU_T_GATE 0x0680U
#define TU_T_UP 0x06c0U
#define TU_T_SWIGLU 0x0700U
#define TU_T_DOWN 0x0740U
#define TU_T_FINAL 0x0780U
#define TU_T_GAMMA1 0x07c0U
#define TU_T_GAMMA2 0x0800U
#define TU_T_ROPE 0x0840U
#define TU_T_FINALNORM 0x09c0U
#define TU_T_LOGITS 0x0a00U
#define TU_T_TOKEN 0x0a40U
#define TU_T_LAYER_BASE 0x1000U
#define TU_T_HEAD 0x7000U
#define TU_T_LAYER_STRIDE 0x1000U
#define TU_T_CACHE_STRIDE 0x0400U
#define TU_T_WQ 0x000U
#define TU_T_WK 0x100U
#define TU_T_WV 0x180U
#define TU_T_WO 0x200U
#define TU_T_WG 0x300U
#define TU_T_WU 0x480U
#define TU_T_WD 0x600U
#define TU_T_BQ 0x780U
#define TU_T_BK 0x7a0U
#define TU_T_BV 0x7b0U
#define TU_T_BG 0x7c0U
#define TU_T_BU 0x7f0U
#define TU_T_VA(offset) (TU_TRANSFORMER_VA + (offset))
#define TU_T_LAYER(layer, member) \
    (TU_T_LAYER_BASE + (layer) * TU_T_LAYER_STRIDE + (member))
#define TU_T_KV(layer, member) \
    ((member) + (layer) * TU_T_CACHE_STRIDE)

#endif
```

前 4 KiB 放中间张量，六个 4 KiB 槽分别放六层的权重与偏置。
KV 区按层分离，位置乘以每头四个 FP32 字的跨度。
所有偏移最后才加基址，因此测试可直接对 BO 指定区间读回。
输出与输入分区，残差不会因目标覆盖而丢失旧向量。

### 3. 离线位型与权重

`examples/tutorial/transformer_oracle.py` 第 1–55 行：

```python
#!/usr/bin/env python3
"""Offline FP32 oracle for the private 8-wide transformer fixture.

The generator never reads a device result.  Every rounding point below is
explicit so the generated bits remain independent of the GPU implementation.
"""

import argparse
import math
from pathlib import Path
import struct

H, D, F, VOCAB, MAX_SEQ, LAYERS = 8, 4, 12, 8, 8, 6
LAYER_WORDS = 0x830 // 4
FIELDS = (("n1", 8), ("q", 8), ("k", 4), ("v", 4),
          ("qr", 8), ("kr", 4), ("scores", 16), ("probs", 16),
          ("attention", 8), ("o", 8), ("resid1", 8),
          ("n2", 8), ("gate", 12), ("up", 12),
          ("swiglu", 12), ("down", 8), ("final", 8))


def f32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0]


def bits(value):
    return struct.unpack("<I", struct.pack("<f", f32(value)))[0]


def weight_table():
    all_layers = []
    for layer in range(LAYERS):
        words = [0] * LAYER_WORDS
        # The 4 KiB layer slots are distinct; diagonal factors vary by layer.
        factor = f32((layer + 1) / 16)
        for row in range(H):
            words[0x000 // 4 + row * H + row] = bits(factor)
            words[0x200 // 4 + row * H + row] = bits(factor)
            for col in range(D):
                if row == col:
                    words[0x100 // 4 + row * D + col] = bits(factor)
                    words[0x180 // 4 + row * D + col] = bits(f32(2 * factor))
            for col in range(F):
                if row == col % H:
                    words[0x300 // 4 + row * F + col] = bits(factor)
                    words[0x480 // 4 + row * F + col] = bits(f32(2 * factor))
        for row in range(F):
            if row < H:
                words[0x600 // 4 + row * H + row] = bits(factor)
        for col in range(H):
            words[0x780 // 4 + col] = bits(0.125)
        for col in range(D):
            words[0x7a0 // 4 + col] = bits(0.25)
            words[0x7b0 // 4 + col] = bits(0.5)
        for col in range(F):
```

生成器只从常量和 Python 浮点运算产生期望值，不读取设备输出。
f32 在每个舍入点强制回到单精度位型，减少双精度中间量造成的假差异。
层号进入对角因子，因此六层绝非同一份权重的六个副本。
行主序权重与 GEMV 的 K×N 地址式一致，偏置占固定槽位。

### 4. GEMV 与归一化的预言

`examples/tutorial/transformer_oracle.py` 第 56–100 行：

```python
            words[0x7c0 // 4 + col] = bits(0.25)
            words[0x7f0 // 4 + col] = bits(0.5)
        all_layers.append(words)
    return all_layers


def gemv(words, at, x, n, bias_at=None):
    y = [0.0] * n
    for col in range(n):
        total = f32(struct.unpack("<f", struct.pack("<I", words[bias_at // 4 + col]))[0]) if bias_at is not None else 0.0
        for row, value in enumerate(x):
            weight = struct.unpack("<f", struct.pack("<I", words[at // 4 + row * n + col]))[0]
            total = f32(total + f32(weight * value))
        y[col] = total
    return y


def norm(x):
    total = 0.0
    for value in x:
        total = f32(total + f32(value * value))
    mean = f32(total / f32(H))
    root = f32(math.sqrt(f32(mean + f32(1e-5))))
    inv = f32(f32(1.0) / root)
    return [f32(f32(value * 1.0) * inv) for value in x]


def layer_step(words, x, position, k_cache, v_cache, rope):
    e = {}
    e["n1"] = norm(x)
    e["q"] = gemv(words, 0x000, e["n1"], H, 0x780)
    e["k"] = gemv(words, 0x100, e["n1"], D, 0x7a0)
    e["v"] = gemv(words, 0x180, e["n1"], D, 0x7b0)
    sin, cos = rope[position][:2], rope[position][2:]
    def rotate(vector):
        output = [0.0] * len(vector)
        for head in range(len(vector) // D):
            for j in range(D // 2):
                a, b = vector[head * D + j], vector[head * D + j + D // 2]
                output[head * D + j] = f32(f32(a * cos[j]) - f32(b * sin[j]))
                output[head * D + j + D // 2] = f32(f32(b * cos[j]) + f32(a * sin[j]))
        return output
    e["qr"], e["kr"] = rotate(e["q"]), rotate(e["k"])
    k_cache.append(e["kr"])
    v_cache.append(e["v"])
```

每个输出列先装载偏置，再按输入行顺序做乘法与加法。
归一化先求平方均值、加 epsilon、开方和倒数，顺序与设备核的数值契约对应。
预言独立于任何 `tu_transformer_copy` 读回，因此设备错误不能反向污染答案。
此段按本章 H=8 的固定形状生成参考值；正式模型配置由 [U57](../part-12-integrated-system/57-qwen-end-to-end.md) 独立验收。

### 5. 半分式 RoPE 与注意力

`examples/tutorial/transformer_oracle.py` 第 101–135 行：

```python
    e["scores"], e["probs"], e["attention"] = [0.0] * 16, [0.0] * 16, [0.0] * H
    for head in range(2):
        scores = []
        for key in k_cache:
            total = 0.0
            for j in range(D):
                total = f32(total + f32(e["qr"][head * D + j] * key[j]))
            scores.append(f32(total * 0.5))
        highest = max(scores)
        exps = [f32(math.exp(f32(value - highest))) for value in scores]
        denom = 0.0
        for value in exps:
            denom = f32(denom + value)
        probs = [f32(value / denom) for value in exps]
        for p, value in enumerate(scores):
            e["scores"][head * MAX_SEQ + p] = value
            e["probs"][head * MAX_SEQ + p] = probs[p]
        for j in range(D):
            total = 0.0
            for p, value in enumerate(probs):
                total = f32(total + f32(value * v_cache[p][j]))
            e["attention"][head * D + j] = total
    e["o"] = gemv(words, 0x200, e["attention"], H)
    e["resid1"] = [f32(a + b) for a, b in zip(e["o"], x)]
    e["n2"] = norm(e["resid1"])
    e["gate"] = gemv(words, 0x300, e["n2"], F, 0x7c0)
    e["up"] = gemv(words, 0x480, e["n2"], F, 0x7f0)
    e["swiglu"] = [f32(f32(g / f32(1.0 + f32(math.exp(f32(-g))))) * u)
                   for g, u in zip(e["gate"], e["up"])]
    e["down"] = gemv(words, 0x600, e["swiglu"], H)
    e["final"] = [f32(a + b) for a, b in zip(e["down"], e["resid1"])]
    return e


def emit_array(name, values, suffix=""):
```

RoPE 把前半和后半维成对旋转，位置零与非零使用不同 sin/cos。
K 与 V 先追加到各自缓存，注意力随后只遍历已提交的前缀。
两个 Q 头共享同一份 K/V 缓存，这正是本例的 GQA。
softmax 先减最大值再指数化，避免直接指数导致无谓溢出。

## 2. GPU 会话和层内执行

### 6. Context 与 arena 创建

`examples/tutorial/reference/user/transformer.c` 第 1–48 行：

```c
#include "transformer.h"
#include "transformer_layout.h"
#include "tu_device_abi.h"

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

static TuS64 call(TuU32 operation, void *argument, TuU32 bytes)
{
    for (TuU32 attempt = 0; attempt < 8192U; ++attempt) {
        TuS64 status = tu_gpu_request(operation, argument, bytes);
        if (status != TU_UAPI_BUSY)
            return status;
        if (tu_user_yield() != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_TIMEOUT;
}

TuS64 tu_transformer_open(TuTransformer *session, TuU32 card,
                          const unsigned char *image, TuU32 image_bytes)
{
    TuRuntimeResolve resolved = {0};
    TuBoCreate bo = {0};
    TuVaReserve reserve = {0};
    TuVmMap map = {0};
    TuModuleLoad module = {0};
    TuFunctionGet function = {0};
    TuS64 status;
    TuU32 phase = 1U;

    if (!session || !image || !image_bytes || (image_bytes & 3U) ||
        card >= 6U)
        return TU_UAPI_INVALID;
    *session = (TuTransformer){0};
    session->card = card;
    status = tu_runtime_set_device(card);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK || resolved.device != card)
        return status == TU_UAPI_OK ? TU_UAPI_STALE : status;
    session->context = resolved.context;
    session->resource_epoch = resolved.resource_epoch;
```

用户函数先选择卡并解析该 Task 的 Primary Context，记录资源代次。
BO 建立之后才预留 VA，随后以读写权限映射完整 arena。
各步失败跳到统一清理，避免把半建成资源遗留给下一次会话。
设备结果尚未生成，CPU 在这里仅负责资源与命令组织。

### 7. Module 上传与失败清理

`examples/tutorial/reference/user/transformer.c` 第 49–96 行：

```c
    phase = 2U;
    header(&bo.header, sizeof(bo));
    bo.context = session->context;
    bo.bytes = TU_TRANSFORMER_ARENA;
    status = call(TU_UAPI_BO_CREATE, &bo, sizeof(bo));
    if (status != TU_UAPI_OK)
        goto failed;
    session->bo = bo.handle;
    phase = 3U;
    header(&reserve.header, sizeof(reserve));
    reserve.context = session->context;
    reserve.address = TU_TRANSFORMER_VA;
    reserve.bytes = TU_TRANSFORMER_ARENA;
    status = call(TU_UAPI_VA_RESERVE, &reserve, sizeof(reserve));
    if (status != TU_UAPI_OK)
        goto failed;
    session->reserved = 1U;
    phase = 4U;
    header(&map.header, sizeof(map));
    map.context = session->context;
    map.address = TU_TRANSFORMER_VA;
    map.bo_handle = bo.handle;
    map.bytes = TU_TRANSFORMER_ARENA;
    map.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    status = call(TU_UAPI_VM_MAP, &map, sizeof(map));
    if (status != TU_UAPI_OK)
        goto failed;
    session->mapped = 1U;
    phase = 5U;
    header(&module.header, sizeof(module));
    module.context = session->context;
    module.image_uva = (TuU64)(unsigned long)image;
    module.image_bytes = image_bytes;
    module.param_bytes = 12U * sizeof(TuU32);
    status = call(TU_UAPI_MODULE_LOAD, &module, sizeof(module));
    if (status != TU_UAPI_OK)
        goto failed;
    session->module = module.module;
    phase = 6U;
    header(&function.header, sizeof(function));
    function.module = module.module;
    function.name[0] = 'm';
    function.name[1] = 'a';
    function.name[2] = 'i';
    function.name[3] = 'n';
    status = call(TU_UAPI_FUNCTION_GET, &function, sizeof(function));
    if (status != TU_UAPI_OK)
        goto failed;
```

Module 包含组合 RV32 程序，而不是为每个算子各加载一个 Module。
统一 12 字参数区使不同 op 共用一条受控提交路径。
函数句柄取得后会话才可执行；失败则清理此前成功分配的对象。
失败阶段码只用于定位构造边界，不参与任何 GPU 数值计算。

### 8. BO 复制和提交封装

`examples/tutorial/reference/user/transformer.c` 第 97–144 行：

```c
    session->function = function.function;
    return TU_UAPI_OK;
failed:
    tu_transformer_close(session);
    session->position = phase; /* Failure-only opening phase for the caller. */
    return status;
}

TuS64 tu_transformer_copy(TuTransformer *session, TuU32 offset,
                          void *host, TuU32 bytes, TuU32 direction)
{
    TuBoCopy request = {0};

    if (!session || !session->context || !session->bo || !host || !bytes ||
        offset >= TU_TRANSFORMER_ARENA ||
        bytes > TU_TRANSFORMER_ARENA - offset ||
        (direction != TU_BO_COPY_H2D && direction != TU_BO_COPY_D2H))
        return TU_UAPI_INVALID;
    header(&request.header, sizeof(request));
    request.context = session->context;
    request.handle = session->bo;
    request.offset = offset;
    request.user_va = (TuU64)(unsigned long)host;
    request.bytes = bytes;
    request.direction = direction;
    return call(TU_UAPI_BO_COPY, &request, sizeof(request));
}

TuS64 tu_transformer_launch(TuTransformer *session, TuU32 operation,
                            const TuU32 *arguments, TuU32 words,
                            TuU32 grid, TuU32 block, TuU32 shared)
{
    TuLaunchSync request = {0};
    TuU32 params[12] = {0};
    TuS64 status;

    if (!session || session->failed || !session->function ||
        operation > TU_TRANSFORMER_ARGMAX || !arguments ||
        words > 11U || !grid || grid > 16U ||
        (block != 32U && block != 128U) || shared > 4096U)
        return TU_UAPI_INVALID;
    params[0] = operation;
    for (TuU32 i = 0; i < words; ++i)
        params[i + 1U] = arguments[i];
    header(&request.header, sizeof(request));
    request.context = session->context;
    request.function = session->function;
    request.params_uva = (TuU64)(unsigned long)params;
```

复制函数限制 offset 与长度在单个 arena 内，方向只接受 H2D 或 D2H。
launch 把 op 放在第一个参数字，其余十一个字由调用者提供。
同步提交返回码会在执行故障后使会话 fail-stop，后续步骤不再消费不确定结果。
位置合法性检查与 GPU 算子不同，是控制流约束。

### 9. 单层参数布局前半

`examples/tutorial/reference/user/transformer.c` 第 145–192 行：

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
    TuU32 out[7] = {TU_T_VA(base + TU_T_WO),
                    TU_T_VA(TU_T_ATTENTION), 0U,
```

第一归一化输出 N1，Q/K/V 三次 GEMV 读取相同 N1 但使用不同权重槽。
旋转参数分别指向 Q、K、sin/cos 与输出区，避免在输入上原地改写。
append 目标按 position 偏移，旧前缀不得重写。
O 投影输入是拼接后的两个 attention head。

### 10. 单层参数布局后半

`examples/tutorial/reference/user/transformer.c` 第 193–240 行：

```c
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

第一残差把 O 与原 x 相加，第二归一化明确读取该残差。
gate 与 up 是两个独立的 GEMV，SwiGLU 之后 down 再投影回八维。
第二残差输出 FINAL，正是下一层的 32 字节隐藏状态。
参数只传递张量地址与形状，GEMV 和残差运算由对应设备核完成。

### 11. 顺序执行与两个查询头

`examples/tutorial/reference/user/transformer.c` 第 241–288 行：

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
    session->failed = 1U;
    return status;
}

TuS64 tu_transformer_embed(TuTransformer *session, TuU32 token)
{
    TuU32 args[3] = {TU_T_VA(TU_T_EMBED), token, TU_T_VA(TU_T_X)};

    if (!session || session->failed || !session->function)
        return TU_UAPI_INVALID;
    if (token >= TU_TRANSFORMER_VOCAB ||
        session->position >= TU_TRANSFORMER_MAX_SEQ) {
        session->failed = 1U;
        return TU_UAPI_INVALID;
    }
    return tu_transformer_launch(session, TU_TRANSFORMER_EMBED,
                                 args, 3U, 1U, 32U, 0U);
}

TuS64 tu_transformer_head(TuTransformer *session)
{
    TuU32 norm[8] = {TU_T_VA(TU_T_FINAL), TU_T_VA(TU_T_GAMMA1),
                     TU_T_VA(TU_T_FINALNORM), TU_T_VA(TU_T_MIDDLE),
                     8U, 0x3727c5acU, 0x41000000U, 0x3f800000U};
    TuU32 lm[7] = {TU_T_VA(TU_T_HEAD), TU_T_VA(TU_T_FINALNORM), 0U,
                   TU_T_VA(TU_T_LOGITS), 8U, 8U, 0U};
    TuU32 argmax[3] = {TU_T_VA(TU_T_LOGITS), TU_T_VA(TU_T_TOKEN), 8U};
    TuS64 status;

    if (!session || session->failed || !session->function ||
        !session->position)
        return TU_UAPI_INVALID;
    status = tu_transformer_launch(session, TU_TRANSFORMER_RMSNORM,
```

RUN 宏的失败分支在任何中间故障后中止本层，不会继续覆盖后续缓存。
head 循环两次，但 K/V 基址不随 head 改变；只有 Q、score、prob 和 attention 切片改变。
softmax 的长度是 position+1，使未来 poison 字永不进入归一化。
position 仅在整个层成功后推进，不能因局部成功提前递增。

## 3. 核函数与验证

### 12. 最终输出与会话收尾

`examples/tutorial/reference/user/transformer.c` 第 289–336 行：

```c
                                   norm, 8U, 1U, 128U, 512U);
    if (status != TU_UAPI_OK)
        goto failed_head;
    status = tu_transformer_launch(session, TU_TRANSFORMER_GEMV,
                                   lm, 7U, 1U, 32U, 0U);
    if (status != TU_UAPI_OK)
        goto failed_head;
    status = tu_transformer_launch(session, TU_TRANSFORMER_ARGMAX,
                                   argmax, 3U, 1U, 32U, 0U);
    if (status != TU_UAPI_OK)
        goto failed_head;
    return TU_UAPI_OK;
failed_head:
    session->failed = 1U;
    return status;
}

TuS64 tu_transformer_close(TuTransformer *session)
{
    TuS64 result = TU_UAPI_OK;
    if (!session)
        return TU_UAPI_INVALID;
    if (session->module) {
        TuModuleUnload request = {0};
        header(&request.header, sizeof(request));
        request.module = session->module;
        if (call(TU_UAPI_MODULE_UNLOAD, &request, sizeof(request)) !=
            TU_UAPI_OK)
            result = TU_UAPI_EXECUTION;
        session->module = 0;
    }
    if (session->context && session->bo) {
        TuVmUnmap unmap = {0};
        TuVaRelease release = {0};
        TuBoDestroy bo = {0};
        header(&unmap.header, sizeof(unmap));
        unmap.context = session->context;
        unmap.address = TU_TRANSFORMER_VA;
        unmap.bytes = TU_TRANSFORMER_ARENA;
        /* The UAPI reports STALE if open failed before map publication. */
        if (session->mapped &&
            call(TU_UAPI_VM_UNMAP, &unmap, sizeof(unmap)) != TU_UAPI_OK)
            result = TU_UAPI_EXECUTION;
        header(&release.header, sizeof(release));
        release.context = session->context;
        release.address = TU_TRANSFORMER_VA;
        release.bytes = TU_TRANSFORMER_ARENA;
        if (session->reserved &&
```

这里的 final head 用于 U52，U51 的层输出仍停在 FINAL。
清理按 Module、映射、VA、BO 的反向依赖顺序执行。
若任一清理步骤失败，返回执行错误而非假称资源已安全释放。
一次失败会话不能被复用，必须重新创建资源并重新上传权重。

### 13. 收尾不变量

`examples/tutorial/reference/user/transformer.c` 第 337–348 行：

```c
            call(TU_UAPI_VA_RELEASE, &release, sizeof(release)) != TU_UAPI_OK)
            result = TU_UAPI_EXECUTION;
        header(&bo.header, sizeof(bo));
        bo.context = session->context;
        bo.handle = session->bo;
        if (call(TU_UAPI_BO_DESTROY, &bo, sizeof(bo)) != TU_UAPI_OK)
            result = TU_UAPI_EXECUTION;
    }
    /* Runtime Primary is Task-owned and reused by later prompt sessions. */
    *session = (TuTransformer){0};
    return result;
}
```

最后一个分支只有在 BO 真正销毁后才清空句柄。
Primary Context 由 Task 生命周期管理，本函数不会擅自销毁共享的主上下文。
这使同一用户 Task 可以在关闭旧会话后重新建会话。
对外返回码同时表达算子和资源收尾是否完整。

### 14. 设备半分式旋转

`examples/tutorial/tests/gpu/rope_half.S` 第 1–54 行：

```asm
/* Half-split RoPE, q[2][4] and k[4], with precomputed sin/cos[2]. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* q input */
    lw      a2, 4(a0)       /* k input */
    lw      a3, 8(a0)       /* sin for position */
    lw      a4, 12(a0)      /* cos for position */
    lw      a5, 16(a0)      /* q output */
    lw      a6, 20(a0)      /* k output */
    csrrs   t0, mhartid, x0
    addi    t4, x0, 4
    bgeu    t0, t4, .Ldone
    andi    t1, t0, 1
    slli    t2, t1, 2
    add     t3, a3, t2
    flw     f1, 0(t3)
    add     t3, a4, t2
    flw     f2, 0(t3)
    srli    t2, t0, 1
    slli    t2, t2, 4       /* four FP32 words per query head */
    slli    t5, t1, 2
    add     t2, t2, t5
    add     t3, a1, t2
    flw     f3, 0(t3)
    flw     f4, 8(t3)
    fmul.s  f5, f3, f2, rne
    fmul.s  f6, f4, f1, rne
    fsub.s  f5, f5, f6, rne
    fmul.s  f6, f4, f2, rne
    fmul.s  f7, f3, f1, rne
    fadd.s  f6, f6, f7, rne
    add     t3, a5, t2
    fsw     f5, 0(t3)
    fsw     f6, 8(t3)
    addi    t4, x0, 2
    bgeu    t0, t4, .Ldone
    slli    t2, t0, 2
    add     t3, a2, t2
    flw     f3, 0(t3)
    flw     f4, 8(t3)
    fmul.s  f5, f3, f2, rne
    fmul.s  f6, f4, f1, rne
    fsub.s  f5, f5, f6, rne
    fmul.s  f6, f4, f2, rne
    fmul.s  f7, f3, f1, rne
    fadd.s  f6, f6, f7, rne
    add     t3, a6, t2
    fsw     f5, 0(t3)
    fsw     f6, 8(t3)
.Ldone:
    ebreak
```

核只从参数读取预计算的 sin/cos，不需要设备端三角函数 ISA。
lane 选择 Q 两个头与 K 一个头的分量，索引以 head_dim 四为界。
前半分量用 cos 与另一半的 sin 构成差，后半构成和。
测试在非零位置检查输出，不能靠位置零的恒等旋转蒙混。

### 15. 中间张量比较

`examples/tutorial/tests/user/u51.c` 第 1–50 行：

```c
#include "transformer.h"
#include "transformer_layout.h"
#include "transformer_oracle_generated.h"

#define POISON 0xdeadbeefU

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static TuTransformer session;
static TuU32 arena_seed[TU_TRANSFORMER_ARENA / 4U];
static TuU32 readback[40];

static int near_fp(TuU32 actual, TuU32 expected)
{
    TuU32 a, b;
    if ((actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    a = actual & 0x80000000U ? ~actual : actual ^ 0x80000000U;
    b = expected & 0x80000000U ? ~expected : expected ^ 0x80000000U;
    return a >= b ? a - b <= 8192U : b - a <= 8192U;
}

static int compare(TuU32 offset, const unsigned int *expected,
                   TuU32 words)
{
    if (words > 40U ||
        tu_transformer_copy(&session, offset, readback, words * 4U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < words; ++i)
        if (!near_fp(readback[i], expected[i]))
            return -1;
    return 0;
}

static int check_scores(TuU32 position)
{
    for (TuU32 head = 0; head < 2U; ++head) {
        if (tu_transformer_copy(&session, TU_T_SCORES + head * 32U,
                                readback, 32U, TU_BO_COPY_D2H) != TU_UAPI_OK)
            return -1;
        for (TuU32 p = 0; p < 8U; ++p)
            if (p <= position ?
                !near_fp(readback[p], tu_t_expected_scores[position][head * 8U + p]) :
                readback[p] != POISON)
                return -1;
        if (tu_transformer_copy(&session, TU_T_PROBS + head * 32U,
                                readback, 32U, TU_BO_COPY_D2H) != TU_UAPI_OK)
            return -1;
```

测试使用生成头中的离线 FP32 位型作为参考。
比较先拒绝非有限结果，再允许受控 ULP 误差，以覆盖设备指数和开方实现的舍入差别。
读回只用于检验，不会写回预言或驱动下一步权重。
每个查询头的 score 与 prob 都有独立区间。

### 16. KV 前缀与未来 poison

`examples/tutorial/tests/user/u51.c` 第 51–100 行：

```c
        for (TuU32 p = 0; p < 8U; ++p)
            if (p <= position ?
                !near_fp(readback[p], tu_t_expected_probs[position][head * 8U + p]) :
                readback[p] != POISON)
                return -1;
    }
    return 0;
}

static int check_cache(TuU32 position)
{
    if (tu_transformer_copy(&session, TU_T_KCACHE, readback,
                            8U * 4U * 4U, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 p = 0; p < 8U; ++p)
        for (TuU32 j = 0; j < 4U; ++j)
            if (p <= position ?
                !near_fp(readback[p * 4U + j], tu_t_expected_kr[p][j]) :
                readback[p * 4U + j] != POISON)
                return -1;
    if (tu_transformer_copy(&session, TU_T_VCACHE, readback,
                            8U * 4U * 4U, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 p = 0; p < 8U; ++p)
        for (TuU32 j = 0; j < 4U; ++j)
            if (p <= position ?
                !near_fp(readback[p * 4U + j], tu_t_expected_v[p][j]) :
                readback[p * 4U + j] != POISON)
                return -1;
    return 0;
}

static int check_layer(TuU32 position)
{
#define CHECK(name, offset, words) \
    if (compare(offset, tu_t_expected_##name[position], words)) return -1
    CHECK(n1, TU_T_N1, 8U);
    CHECK(q, TU_T_Q, 8U);
    CHECK(k, TU_T_K, 4U);
    CHECK(v, TU_T_V, 4U);
    CHECK(qr, TU_T_QR, 8U);
    CHECK(kr, TU_T_KR, 4U);
    CHECK(attention, TU_T_ATTENTION, 8U);
    CHECK(o, TU_T_O, 8U);
    CHECK(resid1, TU_T_RESID1, 8U);
    CHECK(n2, TU_T_N2, 8U);
    CHECK(gate, TU_T_GATE, 12U);
    CHECK(up, TU_T_UP, 12U);
    CHECK(swiglu, TU_T_SWIGLU, 12U);
    CHECK(down, TU_T_DOWN, 8U);
```

缓存检查同时比对已经追加的 K/V 与尚未写入的位置。
未来位置必须保留 poison，因而错误的全序列扫描会暴露出来。
两个头的注意力分数可能不同，但 K/V 的前缀相同。
这个证据比只看最终隐藏向量更能定位注意力掩码错误。

### 17. 层输出逐段验算

`examples/tutorial/tests/user/u51.c` 第 101–150 行：

```c
    CHECK(final, TU_T_FINAL, 8U);
#undef CHECK
    if (check_scores(position) || check_cache(position) ||
        tu_transformer_copy(&session, TU_T_FINAL + 32U,
                            readback, 16U, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < 4U; ++i)
        if (readback[i] != POISON)
            return -1;
    return 0;
}

static int one_card(TuU32 card)
{
    TuU32 bytes = (TuU32)(tu_user_gpu_transformer_bundle_end -
                           tu_user_gpu_transformer_bundle_start);
    int result = 10;
    {
        TuS64 opened = tu_transformer_open(&session, card,
                            tu_user_gpu_transformer_bundle_start, bytes);
        if (opened != TU_UAPI_OK)
            return result + (int)session.position * 10 - (int)opened;
    }
    result = 20;
    for (TuU32 i = 0; i < TU_TRANSFORMER_ARENA / 4U; ++i)
        arena_seed[i] = POISON;
    if (tu_transformer_copy(&session, 0U, arena_seed,
                            TU_TRANSFORMER_ARENA,
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_LAYER_BASE,
                            (void *)tu_t_weights[0],
                            sizeof(tu_t_weights[0]),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_GAMMA1,
                            (void *)tu_t_gamma, sizeof(tu_t_gamma),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_GAMMA2,
                            (void *)tu_t_gamma, sizeof(tu_t_gamma),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_ROPE,
                            (void *)tu_t_rope, sizeof(tu_t_rope),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        goto done;
    for (TuU32 p = 0; p < 2U; ++p) {
        result = 30 + (int)p * 10;
        if (tu_transformer_copy(&session, TU_T_X,
                                (void *)tu_t_embedding[0], 32U,
                                TU_BO_COPY_H2D) != TU_UAPI_OK ||
            tu_transformer_layer(&session, 0U, p) != TU_UAPI_OK)
            goto done;
```

测试按每个可观测中间结果的 arena 偏移读回。
它分别检查归一化、投影、RoPE、注意力、门控和残差，而不是只比较最终八个字。
若一次算子错误被后续算子抵消，逐段验证仍会失败。
输入位置与权重来自独立离线生成头。

### 18. 位置失败与新会话

`examples/tutorial/tests/user/u51.c` 第 151–197 行：

```c
        result += 1;
        if (check_layer(p))
            goto done;
        result += 1;
        if (tu_transformer_step(&session, p) != TU_UAPI_OK)
            goto done;
    }
    result = 60;
    if (tu_transformer_step(&session, 4U) != TU_UAPI_INVALID ||
        tu_transformer_layer(&session, 0U, 2U) != TU_UAPI_INVALID)
        goto done;
    result = 0;
done:
    if (tu_transformer_close(&session) != TU_UAPI_OK)
        result = 70;
    if (!result) {
        if (tu_transformer_open(&session, card,
                                tu_user_gpu_transformer_bundle_start,
                                bytes) != TU_UAPI_OK ||
            session.position != 0U || session.failed ||
            tu_transformer_close(&session) != TU_UAPI_OK)
            result = 80;
    }
    return result;
}

int main(int slot)
{
    TuU32 count = 0;
    TuDeviceQuery request = {0};
    (void)slot;
    request.header.version = TU_UAPI_VERSION;
    request.header.size = sizeof(request);
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &request,
                       sizeof(request)) != TU_UAPI_OK)
        return 1;
    count = request.count;
    if (!count || count > 6U || tu_user_yield() != TU_UAPI_OK)
        return 2;
    for (TuU32 card = 0; card < count; ++card)
        {
            int status = one_card(card);
            if (status)
                return status;
        }
    return 0;
}
```

先运行位置零和位置一，证明 KV 前缀会被下一步真实消费。
跳跃或重复位置使会话进入失败状态，随后 layer 调用不能再继续。
关闭后重新打开会话会从位置零开始，不继承旧缓存。
每张可见卡重复该流程，卡间资源身份不能混用。

### 19. 固定入口

`examples/tutorial/tests/units/u51.c` 第 1–12 行：

```c
#include "tu_test_support.h"

int tu_test_unit51(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card))
            return -1;
    if (tu_run_user_unit(51U))
        return -1;
    tu_puts("TU U51 CHECK module=1 arena=1 layers=1 positions=2 intermediates=all kv-poison=1 recovery=1\n");
    return 0;
}
```

固定入口先把 BO ring 与设备当前 reset generation 对齐，再运行真实 U 态 ELF。
该动作只允许在空闲状态发生，不会重置在途工作。
两份用户 Task 都必须正常退出，固定 marker 才会发布。
结果声明限定为上述固定形状的单层 Transformer。

## 4. 不变量与参照

执行顺序是 RMSNorm → Q/K/V GEMV+bias → half-split RoPE → KV append → QK → stable softmax → PV → O GEMV → residual → RMSNorm → gate/up GEMV → SwiGLU → down GEMV → residual。每个箭头对应一次设备操作，CPU 负责提交与等待。位置 `p` 的注意力读取 `0..p`，未来缓存字保持 poison，分别检验写边界与读边界。任一提交失败则会话 fail-stop，重新打开才获得新的缓存与位置零。

[Qwen2 配置源码](https://github.com/huggingface/transformers/blob/main/src/transformers/models/qwen2/configuration_qwen2.py) 和 [Qwen2 模型源码](https://github.com/huggingface/transformers/blob/main/src/transformers/models/qwen2/modeling_qwen2.py) 提供 GQA、RMSNorm、RoPE 与门控 MLP 的结构参照。本章以固定小形状验收这些关系；[U52](52-autoregressive-generation.md) 将加入 token 输入与 LM head，[U53](53-six-card-sharding.md) 再把六个不同层分到六张卡。
