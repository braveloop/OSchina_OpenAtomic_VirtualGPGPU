# 第26章　Qwen 权重与显存布局

运行推理前，一份权重要经过三个地方。宿主机把原始模型转换为连续的 FP32 文件，QEMU 在启动时把它放入本卡显存，Linux 驱动再把对应页面映射给推理程序。下面先确认文件，再顺着地址找到程序实际读到的那一页。

## 1. 宿主机上准备哪些文件

- **来源**　工程使用 [Qwen2-0.5B-Instruct 固定快照](https://huggingface.co/Qwen/Qwen2-0.5B-Instruct/tree/c540970f9e29518b1d8f06ab8b24cba66ad77b6d)，仓库保留[模型许可](../../model-assets/LICENSE.Qwen2-0.5B-Instruct)和[文件摘要](../../model-assets/SHA256SUMS)。
- **作用**　权重提供每层计算用的参数，正余弦表提供旋转位置编码所需的数据。分词器用于处理文本与 ID，标准测速程序已内置输入 ID。
- **检查方法**　在宿主仓库根目录执行 `python3 scripts/model/prepare-qwen-assets.py --check`。看到 `QWEN_ASSETS_PASS` 就可以继续。

缺文件时需准备 C 编译器和 NumPy。已有快照选第一条，没有快照再用第二条。

```bash
# 使用已有的固定版本快照
python3 scripts/model/prepare-qwen-assets.py --snapshot /path/to/snapshot
# 或者安装 huggingface_hub 后联网下载
python3 scripts/model/prepare-qwen-assets.py
```

[准备脚本](../../scripts/model/prepare-qwen-assets.py) 调用[转换工具](../../scripts/model/dump_weights.py)导出权重，并用 [C 程序](../../scripts/model/generate-qwen-sincos.c) 生成 524288 字节的正余弦表。第一次运行 `make bench` 还会创建六份分片，额外需要约 2.35 GiB 磁盘空间。

## 2. 权重文件为什么是 2520669696 字节

看 `qwen.c` 里约定的词表行数、隐藏维度和层数。本项目每个数按 FP32 保存，占 4 字节。

[`qwen.c`](../../tests/linux/qwen.c) · 第 13–20 行

```c
enum {
    H = 896, FF = 4864, VOCAB = 151936, LAYERS = 24, SEQ = 128,
    HEADS = 14, KV_HEADS = 2, DIM = H / HEADS, KV = KV_HEADS * DIM,
    EMB_BYTES = VOCAB * H * 4, LAYER_BYTES = 59649536, KV_BYTES = SEQ * KV * 4,
    RMS_INV_D = 0x3a924925, EPS = 0x358637bd, SCALE = 0x3e000000,
    HIDDEN_OFFSET = 65536, CACHE_OFFSET = 2 * HIDDEN_OFFSET,
    MAX_OPS = 9 * LAYERS + 3, MAX_NEW = 48
};
```

一个 token 的隐藏向量有 896 个元素，合计 3584 字节。词嵌入需要为词表中的 151936 行各保留一份这样的向量。按文件中各段的顺序可以算出以下长度。

| 数据 | 长度的来源 | 字节数 |
| --- | --- | ---: |
| 输入词嵌入 | `151936 × 896 × 4` | 544,538,624 |
| 24 层 Transformer | `24 × 59,649,536` | 1,431,588,864 |
| 末尾归一化权重 | `896 × 4` | 3,584 |
| 词表投影 | `151936 × 896 × 4` | 544,538,624 |

四段相加就是完整权重的长度。推理时产生的 KV 缓存按本次请求另行分配。若文件在中途被截断，可先按各段累计长度定位丢失的位置。

## 3. 权重如何进入 GPU 地址空间

### 3.1 QEMU 预载和驱动预留

[启动脚本](../../platform/qemu/virt.sh) 只在推理配置下给相应的卡指定文件。权重放在本卡显存偏移 `0x10000000`，正余弦表在 `0x0f000000`。[驱动初始化](../../linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) 会检查区间对齐、容量和重叠，再把这些页从普通分配器的空闲范围里扣掉。

### 3.2 应用取得两个只读地址

测速程序创建 Context，调用 `tgpuMapModel` 取得本卡模型信息，核对层数对应的文件大小，另行分配可写的参数、隐藏向量和缓存空间。

[`qwen.c`](../../tests/linux/qwen.c) · 第 61–70 行

```c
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
```

驱动要求进程具备 `CAP_SYS_RAWIO`。它在当前 Context 内找一段连续的 GPU 虚拟地址，把权重页和正余弦表页依次映射为只读。应用得到地址和长度，没有可以用 `tgpuFree` 或 `tgpuVmBind` 改动这些共享模型页的普通句柄。

[`tgpu_gpuvm.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) · 第 51–80 行

```c
int tgpu_map_model(struct tgpu_ctx *c, struct tgpu_request *r)
{
    struct tgpu_card *d = c->card;
    u32 weights = DIV_ROUND_UP_ULL(d->weights.bytes, PAGE64);
    u32 table = DIV_ROUND_UP_ULL(d->sincos.bytes, PAGE64);
    u32 pages = weights + table, i, start;

    if (!weights || !table)
        return -ENODATA;
    if (!c->model_va) {
        start = bitmap_find_next_zero_area(c->used, SZ_4G / PAGE64, 0, pages, 0);
        if (start >= SZ_4G / PAGE64)
            return -ENOSPC;
        bitmap_set(c->used, start, pages);
        c->model_va = start * PAGE64;
        for (i = 0; i < pages; i++) {
            u32 phys = i < weights ? d->weights.phys + i * PAGE64 :
                       d->sincos.phys + (i - weights) * PAGE64;

            tgpu_pte(c, c->model_va + i * PAGE64, phys | GPGPU_VM_PTE_VALID |
                     GPGPU_VM_PTE_LEAF | GPGPU_VM_PTE_READ);
        }
        tgpu_flush(c);
    }
    r->gpu_va = c->model_va;
    r->size = d->weights.bytes;
    r->offset = c->model_va + weights * PAGE64;
    r->other = d->sincos.bytes;
    return 0;
}
```

单卡权重填满 38462 个 64 KiB 页，最后还剩 24064 字节，实际需要 38463 页。正余弦表再占 8 页。于是 `model.sincos` 应等于 `model.weights + 38463 × 65536`。直接加文件长度会落在权重末页内。两个 GPU 地址相邻排列，背后的显存偏移却来自两个不同的区域。

如果向量加能跑，`tgpuMapModel` 却返回 `-ENODATA`，先检查是否启动了 `build/linux-stack/bench/` 下的推理环境，以及当前卡是否同时加载了这两份文件。

### 3.3 跟踪第 0 层 Q 矩阵的第一个数

权重进入显存后，程序怎么知道去哪里读 Q 矩阵？以单卡为例，打包文件和 `prepare()` 按同样的顺序排列各段。程序从模型的起始 GPUVA 往后走，途中只移动指针，无需重新拷贝矩阵。

[`qwen.c`](../../tests/linux/qwen.c) · 第 91–100 行

```c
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
```

1. **跳过词嵌入**　`w` 最初等于 `model.weights`。嵌入表用掉 `151936 × 896 × 4 = 544538624` 字节。越过它，`w` 正好指向第 0 层开头。
2. **跳过本层的归一化参数**　前 896 个浮点数用于 RMSNorm，占 3584 字节。于是 `q_weight` 对应文件偏移 `544542208`。这里的 `w` 按字节计数。
3. **查 GPU 页表**　驱动返回的权重起点按 64 KiB 对齐。这个数位于从 0 开始数的第 8309 页，页内偏移 `0xe00`。在当前 Context 中访问 `model.weights + 544542208`，最终读到本卡显存偏移 `0x30750e00`。
4. **换到下一层**　循环每轮把 `w` 增加 `59649536`。只在进入第 0 层之前越过一次嵌入表。若每次都多加一次嵌入表大小，从第 1 层起就会读错。

在仓库根目录直接读取这个数，既不用开机，也不用把整份权重读进内存。

```bash
python3 - <<'PY'
import struct
offset = 151936 * 896 * 4 + 896 * 4
with open("model-assets/qwen2-0.5b-fp32.bin", "rb") as f:
    f.seek(offset)
    raw = f.read(4)
print(offset, raw.hex(" "), struct.unpack("<f", raw)[0])
PY
```

项目这份 FP32 文件读出 `544542208 00 00 20 bb -0.00244140625`。这个检查只核对一个位置。完整性仍以整份文件的 SHA-256 为准。若文件内容正确而计算错误，下一步按上面的偏移检查算子参数和本卡的映射。
