# 第29章　六卡分层与跨卡传输

单卡运行时，24 层权重都在同一张卡上。六卡运行时，每张卡保留连续 4 层。前一张卡处理完自己的层，把 896 个浮点数交给下一张卡。下面跟踪一次从卡 0 到卡 5 的计算，看看哪些数据需要转交，哪些留在原来的卡上。

## 1. 权重怎么分

[分片脚本](../../scripts/model/prepare-qwen-shards.sh) 先核对完整文件长度和 SHA-256。再按起点和长度，从同一份 FP32 文件中分别取出六段。

[`prepare-qwen-shards.sh`](../../scripts/model/prepare-qwen-shards.sh) · 第 7–9 行

```bash
EXPECTED_SIZE=2520669696
OFFSETS=(0 783136768 1021734912 1260333056 1498931200 1737529344)
SIZES=(783136768 238598144 238598144 238598144 238598144 783140352)
```

- **卡 0**　词嵌入和第 0～3 层。一次词嵌入加四层各 9 项，共执行 37 个算子。
- **卡 1～4**　各负责接下来的四层。每份权重占 238598144 字节，每卡计算 36 项。
- **卡 5**　第 20～23 层、最终归一化和词表投影。需要输出 ID 的位置执行 38 项。

三部分相加是 `37 + 4 × 36 + 38 = 219`。若本机已有分片，脚本还用 `cmp` 对照原文件的对应区间。这样即使中间四份长度相同，拿错文件也能发现。

[`prepare-qwen-shards.sh`](../../scripts/model/prepare-qwen-shards.sh) · 第 15–24 行

```bash
for card in {0..5}; do
    target="$ROOT/model-assets/qwen2-0.5b-fp32.card${card}.bin"
    offset=${OFFSETS[$card]}
    size=${SIZES[$card]}
    if test -e "$target"; then
        test -f "$target"
        test "$(stat -c %s "$target")" = "$size"
        cmp -s -n "$size" -i "$offset:0" "$SOURCE" "$target"
        continue
    fi
```

## 2. 卡 1 怎样读到卡 0 刚算出的结果

### 2.1 先看每轮循环的入口

`forward` 在客体 Linux 进程的栈上准备 `hidden[896]`，整个循环共用这一个主存数组。每张卡都先更新位置和输入 ID。卡 0 自己计算词嵌入，从卡 1 开始才需要额外上传 `hidden`。

[`qwen.c`](../../tests/linux/qwen.c) · 第 133–145 行

```c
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
```

### 2.2 再看一张卡结束后做什么

[`qwen.c`](../../tests/linux/qwen.c) · 第 159–171 行

```c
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
```

1. 卡 0 向默认流提交计算，再把同步 D2H 放在这批计算后面。返回成功，`hidden` 才包含第 3 层的完整结果。
2. 循环进入卡 1，用卡 1 的 Context 上传这份数组。上传完成后开始第 4 层。卡 1 使用自己的 GPU 地址，卡 0 的地址只在原来的地址空间里有意义。
3. 重复到卡 5。各层 KV 缓存都留在原卡。需要输出时，末卡只回读一个 ID，检查它是否在词表范围内。

两张卡对主存数组的先写后读由同步拷贝的完成顺序保证。IOMMU 负责各卡能访问哪些主存页。若改成并发提交，必须另外表达数据依赖，否则下一张卡可能提前读到旧内容。

### 2.3 一个位置要搬多少数据

每次交接的有效数据为 `896 × 4 = 3584` 字节。五次交接共 17920 字节，下载和上传分别算一次 DMA 则为 35840 字节，还没计入状态上传和最后的 ID 回读。后面的层需要等待前面的层产出，单请求延迟可能随卡数增加。

### 2.4 以第 12 号位置为例，卡 1 应该从哪里读起

卡 1 负责全模型的第 4～7 层。它的分片从第 4 层直接开始，文件头不再重复词嵌入。因而同一个 `prepare()` 在卡 0 上会把 `w` 往后移，在卡 1 上则会直接把模型起点当作本地第 0 层。

1. **权重**　完整文件中的第 4 层从 `544538624 + 4 × 59649536 = 783136768` 字节处开始。这正好是卡 0 分片的长度。卡 1 取 Q 权重时再跳过本层开头的 3584 字节。
2. **输入**　卡 0 用位置 12 和输入 ID 104455 计算完前四层，把结果下载到 `hidden`。卡 1 收到同一组状态，再把 `hidden` 上传到自己工作区的偏移 `65536`。它接着处理第 4 层，无需重新计算词嵌入。
3. **历史数据**　卡 1 读自己的 K、V 缓存。第 4 层在这张卡上的本地层号为 0，K 从工作区偏移 `131072` 开始，V 从 `131072 + 4 × 65536 = 393216` 开始。位置 12 的写入方式见[上一轮解码的缓存地址](27-decode.md)。
4. **输出**　处理完第 7 层，卡 1 把新的 896 个数写回 `hidden`。这时卡 1 的上传已经完成，主存数组可供下一次交接使用。最后只有卡 5 回读 `9909`。

如果单卡正确、六卡出错，可以先读权重分片的同一个位置。下面的命令要在已经生成分片的宿主机上执行。

```bash
python3 - <<'PY'
from pathlib import Path
def read_q(suffix, start):
    path = Path("model-assets") / ("qwen2-0.5b-fp32" + suffix + ".bin")
    with path.open("rb") as f:
        f.seek(start + 3584)
        return f.read(4)
full = read_q("", 783136768)
card1 = read_q(".card1", 0)
print(full.hex(" "), card1.hex(" "))
assert len(full) == 4 and full == card1
PY
```

本次两边都读到 `00 00 26 bd`。这个位置相同后，还要用本章开头的 `cmp` 确认整段相同。若分片一致，再在卡 0 下载结束和卡 1 上传结束后分别比较这 3584 字节。两端数据一致才继续查卡 1 的本地层号和第 12 号缓存位置。

## 3. 复现单卡和六卡结果

完成[环境构建](../part-01-boot/01-first-run.md)和[模型校验](26-weights.md)后，在宿主仓库根目录选择一条命令。默认第一条就会运行单卡和六卡。沿用旧构建时先核对 QEMU 和内核版本，必要时执行 `make qemu kernel`。

```bash
make bench
# 旧版「为什么天空是蓝色」长测例，单卡，29 个输入 token
TGPU_QWEN_PROFILE=challenge TGPU_QWEN_LAYOUT=1 make bench
# 旧版「你好」短测例，单卡，20 个输入 token
TGPU_QWEN_PROFILE=regression TGPU_QWEN_LAYOUT=1 make bench
# 保持默认提示词，改用逐算子提交做对照
TGPU_QWEN_SUBMIT=single TGPU_QWEN_LAYOUT=1 make bench
# 试用较小的 AVX2 GEMV 分块
TGPU_FAST_TILING=compact TGPU_QWEN_LAYOUT=1 make bench
```

`TGPU_QWEN_LAYOUT` 取 `1`、`6` 或 `both`。`TGPU_QWEN_SUBMIT` 的 `batch` 和 `single` 控制算子如何提交，推理请求批大小始终为 1。

原始日志在 `build/linux-stack/bench/test-logs/qwen-<卡数>-<测例>-<提交方式>-<分块>.log`。[宿主程序](../../tests/linux/check.py) 逐项比较生成 ID，再核对算子数和门铃数。参考 ID 只在宿主验收时使用。确认 `PASS all greedy token IDs match the reference` 后再比较速度。
