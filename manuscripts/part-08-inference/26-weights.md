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
