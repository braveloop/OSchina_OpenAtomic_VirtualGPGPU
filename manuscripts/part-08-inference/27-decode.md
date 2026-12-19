# 第27章　从输入 token 到下一次解码

标准输入“什么是人工智能？”连同 ChatML 标记共 12 个 token。程序处理完第 12 个输入时就拿到了第一个输出。后面每生成一个 token，再用上一个输出执行一次前向计算。下面按准备参数、计算一个位置、循环生成三步展开。

## 1. 启动推理前先准备参数

### 1.1 每个位置都要修改的三个数

`prepare` 给每张参与计算的卡创建 Context 和工作区。工作区最前面一个 64 字节槽留给状态。偏移 0 存当前位置，偏移 4 存输入 ID，偏移 8 存输出 ID。每次 `forward` 先上传这三个整数，其中输出先填 `UINT32_MAX`。

[`qwen.c`](../../tests/linux/qwen.c) · 第 72–90 行

```c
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
```

### 1.2 为什么第一个算子的参数从偏移 64 开始

`ops[0]` 是第一项算子，`args[0]` 已经留给状态，所以词嵌入的参数放在 `args[1]`。它从 `state + 4` 取输入 ID，查出对应的 896 个数写到工作向量。后续算子也把固定地址写进各自的参数槽。整张表只需在准备阶段上传一次。

## 2. 一个位置怎么经过 24 层

每层进入时拿到上一层的隐藏向量。这里按实际提交次数统计，融合在同一算子里的计算算一次。

| 每层的算子顺序 | 次数 | 数据变化 |
| --- | ---: | --- |
| RMSNorm、QKV 投影 | 2 | 归一化隐藏向量，计算查询、键和值 |
| 分别对 Q、K 应用 RoPE | 2 | 加入本次位置信息 |
| KV_APPEND、ATTN_DECODE | 2 | 把本次 K、V 写入缓存，结合此前位置计算注意力 |
| 输出投影、RMSNorm、融合 MLP | 3 | 完成注意力输出和前馈计算，把残差交给下一层 |

### 2.1 注意力怎样使用前面位置的内容

以 `pos=12` 为例。`KV_APPEND` 通过 `position_address` 取得 12，把本层计算出的 K 和 V 保存到第 12 号位置。紧接着的注意力算子读取同一个位置值，本次就可以使用 0～12 的历史数据。

[`qwen.c`](../../tests/linux/qwen.c) · 第 101–112 行

```c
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
```

每层有 2 个 KV 头，每头 64 个 FP32 元素，最多保留 128 个位置。单独一份 K 就需要 `128 × 2 × 64 × 4 = 65536` 字节，V 也一样大。这些缓存保存在负责该层的卡上，下一次输入时可以直接使用。

#### 2.1.1 第 12 号位置究竟写在缓存的哪个地方

先看 K。每层的 K 缓存是一张按头编号分区的表，每个头有 128 行，每行存 64 个浮点数。V 在另一块等大的区域里使用同样的布局。设备取出 `current_position` 后才计算目的地址。

[`gpgpu_fast.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_fast.c) · 第 2081–2089 行

```c
size_t row_bytes = (size_t)args->head_dimension * sizeof(float);
for (uint32_t head = 0; head < args->kv_heads; head++) {
    uint64_t input_row = (uint64_t)head * args->head_dimension;
    uint64_t cache_row =
        ((uint64_t)head * args->max_sequence +
         current_position) * args->head_dimension;
    memmove(key_cache + cache_row, key_input + input_row, row_bytes);
    memmove(value_cache + cache_row, value_input + input_row, row_bytes);
}
```

假设正在处理输入 `{12, 104455, UINT32_MAX}`。程序已经拿到第一个输出，现在要计算第二个输出。

1. 先看输入。`key_input` 中的前 64 个数属于头 0，后 64 个数属于头 1。本次只需把这两行分别复制到相应头的第 12 号位置。
2. 头 0 从 K 缓存起点往后数 `12 × 256 = 3072` 字节。头 1 先越过头 0 的全部 128 行，再往后数 12 行，得到 `(128 + 12) × 256 = 35840` 字节。
3. 写 V 时沿用这两个偏移，基址换成 `value_cache`。每次 `memmove` 只覆盖 256 字节。前面 12 个位置的内容仍留着。
4. 注意力计算有 14 个查询头。每 7 个查询头共用一组 K、V。读取第 12 号位置时可见 13 行，后面尚未生成的位置不参与计算。

**常见错误**　把 `cache_row` 直接当成字节数会把数据写到目标偏移的四分之一处。代码中 `key_cache` 是 `float *`，加法以浮点数为单位。用调试器按字节查显存时才需要把下标乘 4。

### 2.2 最后一层如何选出一个 ID

[`qwen.c`](../../tests/linux/qwen.c) · 第 121–131 行

```c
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
```

经过最终 RMSNorm 和词表投影、Argmax 后，设备把选出的 ID 写到 `state + 8`。一次需要输出的前向计算包括一次词嵌入、24 层各 9 项、末尾 2 项，总计 `1 + 24 × 9 + 2 = 219` 项。

## 3. 为什么生成 32 个 token 只计 31 次解码

[`qwen.c`](../../tests/linux/qwen.c) · 第 239–251 行

```c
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
```

1. 先预热一次，正式计时从位置 0 重新开始。前 11 个输入位置只需建立后面要用的状态，每次跳过最后两个算子。
2. 第 12 个输入位置需要输出 ID。样本中第一个结果是 104455。到这里统计首个输出耗时。
3. 进入下一轮，上传 `{12, 104455, UINT32_MAX}`。计算后第三个数应变为 9909。若首项正确、第二项开始偏离，先看这三个数和 KV 写入位置。
4. 继续用输出作为输入，达到长度上限或遇到停止标记时退出。

标准测例实际生成 32 个 token 时，共做 43 次前向计算。扣掉最初 11 次省略的末尾算子，计数器应增加 `43 × 219 − 11 × 2 = 9395`。逐个提交和批量提交都要得到同一个数。

### 3.1 第一项正确，第二项开始不一致，先查哪里

标准输入最后一个 ID 是换行符 `198`。用 [bench()](../../tests/linux/qwen.c) 的循环变量把两轮调用分开，就能看出哪一轮要回读，下一轮又该写什么。

| 进入 forward 时的 pos | 本轮输入 ID | 最后一张卡的动作 | 退出后的结果 |
| --- | --- | --- | --- |
| 10 | 77091 | 写各层 KV，省去末尾两项 | 不回读 ID |
| 11 | 198 | 归一化、词表投影并取最大值 | `ids[0] = 104455` |
| 12 | 104455 | 继续使用此前的 KV，按新位置追加一行 | `ids[1] = 9909` |
| 13 | 9909 | 同样更新位置和缓存 | `ids[2] = 9286` |

若第一项相同，先确认第 12 号位置收到的是 `104455`，再按 2.1.1 查看两组缓存。若回读仍为 `UINT32_MAX`，`forward()` 会因该值超过词表范围返回 `-ERANGE`。这时应查最后一张卡的输出地址 `state + 8` 和回读，而非继续把这个数送入嵌入表。

这里的前 11 个位置省略两项计算是 `standard` 的特定优化。`regression` 和 `challenge` 每个输入位置都会请求输出，复算算子数时要保留这两项。
