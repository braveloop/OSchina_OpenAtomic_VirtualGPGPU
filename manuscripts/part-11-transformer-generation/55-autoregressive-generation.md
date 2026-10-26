# 第55章：自回归生成实现

配套程序：U54；运行时使用 `UNIT=54`。

[U53](54-transformer-block.md) 已验证固定单层前向，U54 接入 embedding gather、最终 RMSNorm、LM-head GEMV 和 GPU argmax，使提示产生下一个 token。模型保持确定性 H=8、vocab=8 验证形状；两个不同提示都先逐 token prefill，再做多步 decode。自然 EOS、预算、容量与非法输入各有停止原因，程序核对生成顺序和停止状态，本章不计 tok/s。

```bash
make -C examples/tutorial run UNIT=54 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=54 PROFILE=reference DEVICES=6
make -C examples/tutorial build UNIT=54 PROFILE=development DEVICES=1
```

参考运行应包含 `TU UNIT PASS unit=54`，累计 marker 为 55。U54 沿用设备等级 24、每卡一个组合 Module 和一个 64 KiB arena。主机负责 token 控制流与数值核对，embedding、head 和 argmax 的算术及访存由设备执行。

## 1. 可复现数据与接口

以下片段均为当前文件的连续源码；每段后给出它在数据流或失败路径中的作用。

### 1. 离线位型契约

`examples/tutorial/transformer_oracle.py` 第 1–48 行：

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
```

输入常量先变为 F32 位型，再由生成器写入头文件。
整数词表大小只有八，但 token 到向量的关系仍通过显式 embedding 表表达。
每层参数有独立槽位，U54 只使用第一层。
生成器从不导入设备日志或读回文件，保证预言独立。

### 2. 数值参考路径

`examples/tutorial/transformer_oracle.py` 第 49–96 行：

```python
                words[0x600 // 4 + row * H + row] = bits(factor)
        for col in range(H):
            words[0x780 // 4 + col] = bits(0.125)
        for col in range(D):
            words[0x7a0 // 4 + col] = bits(0.25)
            words[0x7b0 // 4 + col] = bits(0.5)
        for col in range(F):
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
```

GEMV 的 bias、乘法和加法顺序与设备核对齐。
RMSNorm 的 epsilon 放在平方均值之后、开方之前。
浮点位型比较由测试另行完成，不以 Python double 精度直接要求设备逐位相同。
此处的函数也为 U53 中间张量提供共同参考。

### 3. 缓存与层输出

`examples/tutorial/transformer_oracle.py` 第 97–135 行：

```python
        return output
    e["qr"], e["kr"] = rotate(e["q"]), rotate(e["k"])
    k_cache.append(e["kr"])
    v_cache.append(e["v"])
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

layer_step 每次收到一个位置与当前 token 向量。
RoPE 使用该位置的 sin/cos，而不是把整段提示一次性旋转。
K/V append 后才计算可见前缀，未来 token 对当前概率没有贡献。
返回字典保留所有中间结果，使生成错误能回溯到单层步骤。

### 4. 提示与自然 EOS

`examples/tutorial/transformer_oracle.py` 第 136–180 行：

```python
    out = [f"static const unsigned int {name}{suffix} = {{"]
    def flatten(items):
        for item in items:
            if isinstance(item, list):
                yield from flatten(item)
            else:
                yield item
    flat = list(flatten(values))
    for at in range(0, len(flat), 8):
        out.append("    " + ", ".join(f"0x{value:08x}U" for value in flat[at:at + 8]) + ",")
    out.append("};")
    return out


def generate(path):
    words = weight_table()
    rope = [[0.0, 0.0, 1.0, 1.0], [1.0, 1.0, 0.0, 0.0],
            [0.0, 0.0, -1.0, -1.0], [-1.0, -1.0, 0.0, 0.0]] * 2
    embedding = [[1.0 if j == token else 0.0 for j in range(H)]
                 for token in range(VOCAB)]
    cache_k, cache_v = [], []
    expected = [layer_step(words[0], embedding[0], p, cache_k, cache_v, rope)
                for p in range(2)]
    head = [0] * (H * VOCAB)
    next_by_input = [1, 7, 3, 7, 5, 7, 6, 7]
    for row, next_token in enumerate(next_by_input):
        head[row * VOCAB + next_token] = bits(2.0)
    prompts = [[4, 0], [5, 2]]
    generated, generated_logits, generated_hidden = [], [], []
    for prompt in prompts:
        keys, values = [], []
        for position, token in enumerate(prompt):
            current = layer_step(words[0], embedding[token], position,
                                 keys, values, rope)
        tokens, logits_list, hidden_list = [], [], []
        for number in range(2):
            hidden = norm(current["final"])
            logits = gemv(head, 0, hidden, VOCAB)
            token = max(range(VOCAB), key=lambda i: logits[i])
            tokens.append(token)
            logits_list.append([bits(v) for v in logits])
            hidden_list.append([bits(v) for v in hidden])
            if token == 7 or number == 1:
                break
            current = layer_step(words[0], embedding[token],
```

两个提示分别是 [4,0] 与 [5,2]，不是同一提示的重复执行。
head 矩阵使第一步生成非 EOS，下一步自然得到 EOS token 7。
每次生成都先计算最终归一化与 logits，再按最大值取 token。
预言只由权重和提示确定，没有使用 GPU 返回的 token 作为下一轮参考。

## 2. 生成操作与数据组织

### 5. 发布可复现预言

`examples/tutorial/transformer_oracle.py` 第 181–234 行：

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
                            [[bits(value) for value in item[field]] for item in expected],
                            f"[2][{length}]")
    lines += ["#endif", ""]
    path.write_text("\n".join(lines))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--header", required=True, type=Path)
    generate(parser.parse_args().header)
```

六层参考数据另有独立 head，仅供 U55 使用，不影响 U54 的两个提示。
生成头显式写出权重、RoPE 表、提示、每步 logits 与 token。
离线断言要求两步后恰好自然 EOS，防止未来改权重时测试悄悄退化。
构建命令每次重生该头，因此固定程序消费的是当前源代码推导的数据。

### 6. 嵌入与输出头

嵌入阶段读取当前 token 的向量，最终输出头再把隐藏状态变为候选 logits；两者的实现见 `examples/tutorial/reference/user/transformer.c` 第 255–300 行：

```c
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
```

embedding 核以 token 为索引把八维行搬到 X，不由 CPU 直接拼出隐藏状态。
head 路径顺序为最终 RMSNorm、LM-head GEMV、设备 argmax。
token 越界或无剩余位置立即使会话失败。
最终 logits 保存在 arena 中，测试可以与离线预言逐字比较。

### 7. 失败与收尾

`examples/tutorial/reference/user/transformer.c` 第 301–348 行：

```c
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

任一 head 算子失败都设置会话失败位，不能沿用上一步 logits。
Module 卸载发生在映射与 BO 回收前，因为代码与参数工作区依赖 Context。
若清理未完全成功，函数返回执行错误。
关闭后资源句柄清零，新提示必须重新打开独立会话。

### 8. 设备 embedding gather

`examples/tutorial/tests/gpu/embedding_gather.S` 第 1–21 行：

```asm
/* 8-token, 8-component private embedding; one lane writes one component. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* embedding table */
    lw      a2, 4(a0)       /* token ID */
    lw      a3, 8(a0)       /* output */
    csrrs   t0, mhartid, x0
    addi    t3, x0, 8
    bgeu    t0, t3, .Ldone
    slli    t1, a2, 5
    slli    t2, t0, 2
    add     t1, t1, t2
    add     t1, a1, t1
    flw     f1, 0(t1)
    add     t2, a3, t2
    fsw     f1, 0(t2)
.Ldone:
    ebreak
```

lane 从 token 对应行加载一个 F32 字，写入隐藏向量。
CPU 只把 token 值作为参数提交，不能用 host 表查找代替这次访存。
词表与宽度固定后，越界 token 在会话层先被拒绝。
这个核保持与组合程序相同的入口参数约定。

### 9. 设备argmax规则

`examples/tutorial/tests/gpu/argmax_fp32.S` 第 1–30 行：

```asm
/* Strict greater-than keeps the first token on an FP32 tie. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* logits */
    lw      a2, 4(a0)       /* output token */
    lw      a3, 8(a0)       /* vocab, bounded by host API */
    csrrs   t0, mhartid, x0
    bne     t0, x0, .Ldone
    flw     f1, 0(a1)
    addi    t1, x0, 1
    addi    t2, x0, 0
.Lloop:
    bgeu    t1, a3, .Lstore
    addi    a1, a1, 4
    flw     f2, 0(a1)
    flt.s   t3, f1, f2
    beq     t3, x0, .Lnext
    fmv.x.w t3, f2
    fmv.w.x f1, t3
    add     t2, t1, x0
.Lnext:
    addi    t1, t1, 1
    jal     x0, .Lloop
.Lstore:
    sw      t2, 0(a2)
.Ldone:
    ebreak
```

比较在 GPU lane 中进行，最大 logits 决定下一个 token。
值相等时较小的 token 索引保持胜出，因此 tie 规则是确定的。
token 写入单独输出字，后续检查只读回该字。
测试额外制造并列 logits，不能只依赖自然生成路径。

### 10. 独立提示准备

`examples/tutorial/tests/user/u54.c` 第 1–47 行：

```c
#include "transformer.h"
#include "transformer_layout.h"
#include "transformer_oracle_generated.h"

#define POISON 0xdeadbeefU
#define EOS 7U

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static TuTransformer session;
static TuU32 arena_seed[TU_TRANSFORMER_ARENA / 4U];
static TuU32 output[8];

static int near_fp(TuU32 actual, TuU32 expected)
{
    TuU32 a, b;
    if ((actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    a = actual & 0x80000000U ? ~actual : actual ^ 0x80000000U;
    b = expected & 0x80000000U ? ~expected : expected ^ 0x80000000U;
    return a >= b ? a - b <= 8192U : b - a <= 8192U;
}

static int seed(TuU32 card)
{
    TuU32 bytes = (TuU32)(tu_user_gpu_transformer_bundle_end -
                           tu_user_gpu_transformer_bundle_start);
    if (tu_transformer_open(&session, card,
                            tu_user_gpu_transformer_bundle_start,
                            bytes) != TU_UAPI_OK)
        return -1;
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
```

用户测试从生成头读取固定提示和独立预言，设备输出只进入后续比较。
arena 初始化时仍保留 guard 与 poison。
每个提示从新会话和空 KV 缓存开始，避免提示间状态泄漏。
加载的权重是私有确定性 fixture，不属于 Qwen 文件。

## 3. 停止条件和固定检验

### 11. prefill 与 decode

`examples/tutorial/tests/user/u54.c` 第 48–94 行：

```c
        tu_transformer_copy(&session, TU_T_ROPE,
                            (void *)tu_t_rope, sizeof(tu_t_rope),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_EMBED,
                            (void *)tu_t_embedding, sizeof(tu_t_embedding),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_HEAD,
                            (void *)tu_t_head, sizeof(tu_t_head),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    return 0;
}

static int check_vector(TuU32 offset, const unsigned int *expected)
{
    if (tu_transformer_copy(&session, offset, output, 32U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < 8U; ++i)
        if (!near_fp(output[i], expected[i]))
            return -1;
    return 0;
}

static int run_prompt(TuU32 card, TuU32 prompt, TuU32 budget)
{
    TuU32 generated = 0, token = POISON;
    int result = -1;
    if (seed(card))
        goto done;
    for (TuU32 p = 0; p < 2U; ++p)
        if (tu_transformer_embed(&session, tu_t_prompts[prompt][p]) !=
                TU_UAPI_OK ||
            tu_transformer_layer(&session, 0U, p) != TU_UAPI_OK ||
            tu_transformer_step(&session, p) != TU_UAPI_OK)
            goto done;
    while (generated < budget) {
        if (tu_transformer_head(&session) != TU_UAPI_OK ||
            check_vector(TU_T_FINALNORM,
                         tu_t_generated_hidden[prompt][generated]) ||
            check_vector(TU_T_LOGITS,
                         tu_t_generated_logits[prompt][generated]) ||
            tu_transformer_copy(&session, TU_T_TOKEN, &token, 4U,
                                TU_BO_COPY_D2H) != TU_UAPI_OK ||
            token != tu_t_generated[prompt][generated])
            goto done;
        ++generated;
```

prefill 可以逐 token 运行，但每个位置必须经过真实 embedding 与完整层。
先得到提示末端 logits 才产生第一个新 token，这消除了常见的 off-by-one 错误。
若不是 EOS，生成 token 重新走 embedding 与层路径以推进 KV。
每一步读回的 logits、隐藏态、token 都与离线预言核对。

### 12. EOS 与预算边界

`examples/tutorial/tests/user/u54.c` 第 95–140 行：

```c
        if (token == EOS)
            break;
        if (generated == budget || session.position == TU_TRANSFORMER_MAX_SEQ)
            break;
        if (tu_transformer_embed(&session, token) != TU_UAPI_OK ||
            tu_transformer_layer(&session, 0U,
                                 session.position) != TU_UAPI_OK ||
            tu_transformer_step(&session, session.position) != TU_UAPI_OK)
            goto done;
    }
    if (generated != budget ||
        token != (budget == 2U ? EOS : tu_t_generated[prompt][0]) ||
        session.position != (budget == 2U ? 3U : 2U))
        goto done;
    /* EOS is selected from GPU logits; it is not embedded or appended. */
    if (budget == 2U &&
        tu_transformer_copy(&session, TU_T_KCACHE + 3U * 16U,
                            output, 16U, TU_BO_COPY_D2H) != TU_UAPI_OK)
        goto done;
    if (budget == 2U)
        for (TuU32 i = 0; i < 4U; ++i)
            if (output[i] != POISON)
                goto done;
    result = 0;
done:
    if (session.context && tu_transformer_close(&session) != TU_UAPI_OK)
        result = -1;
    return result;
}

static int invalid_and_capacity(TuU32 card)
{
    static TuU32 tied[8] = {0x3f800000U, 0x3f800000U,
                            0x3f800000U, 0x3f800000U,
                            0x3f800000U, 0x3f800000U,
                            0x3f800000U, 0x3f800000U};
    TuU32 argmax[3] = {TU_T_VA(TU_T_LOGITS), TU_T_VA(TU_T_TOKEN), 8U};
    TuU32 tied_token = POISON;
    int result = -1;
    if (seed(card))
        goto done;
    if (tu_transformer_copy(&session, TU_T_LOGITS, tied, sizeof(tied),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_launch(&session, TU_TRANSFORMER_ARGMAX,
                              argmax, 3U, 1U, 32U, 0U) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_TOKEN, &tied_token, 4U,
```

自然 EOS 来源于 logits 最大值，不是达到预算后人工插入。
预算一限制只执行一次生成，并与正常两步路径区分。
容量边界固定为八个位置，最后合法位置之后不得 append。
测试把这些控制条件和数值结果分开检查，避免把停机原因混为一谈。

### 13. 非法 token 与新会话

`examples/tutorial/tests/user/u54.c` 第 141–182 行：

```c
                            TU_BO_COPY_D2H) != TU_UAPI_OK || tied_token)
        goto done;
    if (tu_transformer_embed(&session, 8U) != TU_UAPI_INVALID ||
        tu_transformer_embed(&session, 0U) != TU_UAPI_INVALID)
        goto done;
    if (tu_transformer_close(&session) != TU_UAPI_OK || seed(card))
        goto done;
    for (TuU32 p = 0; p < 8U; ++p)
        if (tu_transformer_embed(&session, 6U) != TU_UAPI_OK ||
            tu_transformer_layer(&session, 0U, p) != TU_UAPI_OK ||
            tu_transformer_step(&session, p) != TU_UAPI_OK)
            goto done;
    if (session.position != 8U ||
        tu_transformer_embed(&session, 6U) != TU_UAPI_INVALID ||
        tu_transformer_head(&session) != TU_UAPI_INVALID)
        goto done;
    result = 0;
done:
    if (session.context && tu_transformer_close(&session) != TU_UAPI_OK)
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
        !query.count || query.count > 6U ||
        tu_user_yield() != TU_UAPI_OK)
        return 1;
    for (TuU32 card = 0; card < query.count; ++card)
        if (run_prompt(card, 0U, 2U) ||
            run_prompt(card, 1U, 2U) ||
            (card == 0U &&
             (run_prompt(card, 0U, 1U) || invalid_and_capacity(card))))
            return 2;
    return 0;
}
```

越界 token 要立即返回 INVALID，并把当前会话置为失败。
失败会话不允许继续 head 或 layer，以免读到上一轮残留 logits。
关闭后重开应恢复位置零与空缓存。
所有可见卡都运行两组提示，检查卡独立性。

### 14. 固定入口与 marker

`examples/tutorial/tests/units/u54.c` 第 1–12 行：

```c
#include "tu_test_support.h"

int tu_test_unit54(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card))
            return -1;
    if (tu_run_user_unit(54U))
        return -1;
    tu_puts("TU U54 CHECK prompts=2 prefill=2 decode=2 eos=natural budget=1 capacity=8 argmax=gpu\n");
    return 0;
}
```

固定程序在 U 态运行同一用户 ELF，而不是在内核里替它计算 token。
运行前只在设备空闲时重基准 BO ring 的 reset generation。
两个用户 Task 都成功退出后才发布 U54 marker。
单卡和六卡门禁分别期望累计 53 个 PASS。

### 15. 生成头的构建路径

`examples/tutorial/build.py` 第 650–685 行：

> **示意片段**：说明 U54 生成头由固定 oracle 输入生成并参加构建。

```python
    object_map = []
    kernel_flags = [*FLAGS, f"-DTU_STAGE={stage['device_level']}"]
    if stage["id"] in ("44", "45"):
        kernel_flags.append(f"-DTU_TRACE={trace_mode(stage['id'])}")
    if stage.get("user_tests", []):
        kernel_flags += [f"-DTU_UNIT={int(stage['id'])}",
                         "-msmall-data-limit=0", "-mno-relax"]
    kernel_includes = [f"-I{OS / 'include'}", f"-I{HERE / 'support'}"]
    if int(stage["id"]) >= 50:
        command(sys.executable, HERE / "test_model_import.py")
        command(sys.executable, HERE / "model_import.py",
                "--fixture-header", work / "u52_fixture_generated.h")
        kernel_includes.append(f"-I{work}")
    if int(stage["id"]) >= 51:
        command(sys.executable, HERE / "transformer_oracle.py",
                "--header", work / "transformer_oracle_generated.h")
        if f"-I{work}" not in kernel_includes:
            kernel_includes.append(f"-I{work}")
    if stage.get("user_tests", []):
        kernel_includes.append(f"-I{HERE / profile / 'kernel'}")
    for index, source in enumerate(kernel_sources):
        target = objects / f"{index:03d}-{source.stem}.o"
        args = [CROSS + "gcc", *kernel_flags,
                *kernel_includes,
                "-c", source, "-o", target]
        command(*args)
        object_map.append({"source": str(source.relative_to(ROOT)),
                           "sha256": digest(source), "object": str(target),
                           "object_sha256": digest(target), "command": list(map(str, args))})
    gpu_objects, gpu_artifacts = build_gpu_blobs(stage, work)
    object_map.extend(gpu_objects)
    object_map.extend(build_user_blobs(stage, profile, work, gpu_artifacts))
    (work / "kernel-objects.json").write_text(
        json.dumps(object_map, ensure_ascii=False, indent=2) + "\n")
    elf = work / "os.elf"
    link_flags = [*kernel_flags, "-Wl,--gc-sections,--build-id=none"]
```

构建先执行 U52 的严格小资产测试，再生成独立的 Transformer oracle 头。
头路径位于服务器构建工作区，客体源码只在编译时包含它。
没有把 Qwen 权重偷换成私有 fixture，也没有从 GPU trace 反推出答案。
多次构建若源代码变化，摘要与生成头都会随之变化。

## 4. 生成位置和资产边界

位置 `p` 的输入 token 先经 embedding 与单层，随后 head 从当前隐藏状态产生 logits；`argmax(logits)` 才是新 token。若新 token 非 EOS，下一次层计算使用位置 `p+1`，K/V 只追加这一个位置。自然 EOS 立即停止，不再把 EOS 写进 KV；预算不足与容量耗尽也不虚构额外位置。非法 token、重复位置和失败状态均拒绝复用旧会话。

[Qwen2 模型源码](https://github.com/huggingface/transformers/blob/main/src/transformers/models/qwen2/modeling_qwen2.py) 提供 embedding、最终归一化、LM head 和缓存推进的结构参照。[U52 的导入路径](../part-10-operators-model-assets/53-model-import.md) 在累计构建中验证微型 Safetensors，U54 的固定 fixture 则由独立 oracle 生成。[U55](56-six-card-sharding.md) 将用此 token 与 logits 合同，对照单卡六层和六卡逐层交接。
