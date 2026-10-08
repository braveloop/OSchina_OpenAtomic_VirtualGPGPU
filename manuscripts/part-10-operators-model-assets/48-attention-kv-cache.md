# U48：解码 Attention 与逐位置 KV Cache

[U47](47-normalization-reduction.md) 的归约生成一条向量的统计量；U48 开始让多段 GPU 程序沿解码位置交换状态。KV Cache 保存过去 token 的键和值，避免每个新 token 都重算历史投影；QK、softmax 与 PV 依次消费缓存。固定客体程序在私有设备 VRAM 中明确上传、追加、等待和读回，以短序列输入核对状态推进与数值结果。

## 1. 从一个位置到三个位置

解码 Attention 在每个新位置把本 token 的 K、V 追加到缓存，再用当前 Q 与已生效 K 做点积。点积分数乘 scale、经过稳定 softmax，最后与 V 加权求和；四段都在 GPU 上由独立程序完成。固定样本有两条 query head 共用一条 KV head，这就是最小的 grouped query attention（GQA）关系。head dimension 分别取 7 与 33，位置按 0、1、2 顺序增长。

| 阶段 | 输入 | GPU 输出 | 客体断言 |
|---|---|---|---|
| append | 新 K/V、目标位置 | K/V cache | 当前槽准确，未来槽 poison |
| QK/scale | Q、有效 K、0.5 | scores | 0、1、2 的有效前缀 |
| stable softmax | scores、有效长度 | max、denom、probabilities | 有限值、512 ULP、尾部 poison |
| PV | probabilities、有效 V | attention output | 每维相同 oracle、四字 guard |

固定 Q 的首分量为 1、其余为 0，新 K 首分量依次为 0、2、4，故 scale=0.5 后的分数恰为 0、1、2。V 每维依次为 1、3、5，让位置增长带来的输出变化独立可见。这个构造不包含 RoPE、mask、完整 Qwen 层或长上下文分页，它只验证本章的短序列解码核心。

### 四个 GPU 程序与地址窗口

`examples/tutorial/tests/units/u48.c` 中这一段直接实现四个 GPU 程序与地址窗口；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
#include "tu_test_support.h"

#define U48_APPEND_CODE 0xb0000U
#define U48_QK_CODE 0xb1000U
#define U48_SOFT_CODE 0xb2000U
#define U48_PV_CODE 0xb3000U
#define U48_ARGS 0xb4000U
#define U48_Q 0xb5000U
#define U48_NEW_K 0xb6000U
#define U48_NEW_V 0xb7000U
#define U48_K_CACHE 0xb8000U
#define U48_V_CACHE 0xb9000U
#define U48_SCORES 0xba000U
#define U48_PROBS 0xbb000U
#define U48_MIDDLE 0xbc000U
#define U48_OUTPUT 0xbd000U
#define U48_POISON 0xdeadbeefU
#define U48_MAX_D 33U
#define U48_POSITIONS 3U

extern const u8 tu_gpu_attn_append_start[], tu_gpu_attn_append_end[];
extern const u8 tu_gpu_attn_qk_start[], tu_gpu_attn_qk_end[];
extern const u8 tu_gpu_attn_softmax_start[], tu_gpu_attn_softmax_end[];
extern const u8 tu_gpu_attn_pv_start[], tu_gpu_attn_pv_end[];

static TuRing rings[TU_CARD_COUNT];
static u32 query[2U * U48_MAX_D], new_key[U48_MAX_D];
static u32 new_value[U48_MAX_D];
static u32 key_cache[U48_POSITIONS * U48_MAX_D + 4U];
static u32 value_cache[U48_POSITIONS * U48_MAX_D + 4U];
static u32 scores[4U], probs[4U], middle[3U];
static u32 output[U48_MAX_D + 4U];

static const u32 probability_bits[3U][3U] = {
    {0x3f800000U, 0U, 0U},
    {0x3e89b2b1U, 0x3f3b26a8U, 0U},
    {0x3db861f3U, 0x3e7a9a1aU, 0x3f2a4d3bU},
};
static const u32 denom_bits[3U] = {
    0x3f800000U, 0x3faf16acU, 0x3fc06957U};
static const u32 output_bits[3U] = {
    0x3f800000U, 0x401d9354U, 0x4084d03fU};

static u32 integer_bits(u32 number)
{
```

四个代码地址分别拥有追加、QK、softmax 与 PV，数据窗口也互不覆盖。固定测试为两条 query head 留空间，却只维护一份 KV head 缓存，形成 2:1 的 GQA 映射。概率、分数、中间量和最终输出分开存放，便于按阶段检查。每个数组都在派发前初始化，因此旧派发残留不能伪造新位置的结果。

### 位型 oracle 与有限容差

`examples/tutorial/tests/units/u48.c` 中这一段直接实现位型 oracle 与有限容差；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
    u32 top = 0;
    if (!number)
        return 0U;
    while ((number >> (top + 1U)) != 0U)
        ++top;
    return ((top + 127U) << 23) |
           ((number << (23U - top)) & 0x7fffffU);
}

static int near_positive(u32 actual, u32 expected)
{
    if ((actual & 0x80000000U) || (actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    return actual >= expected ? actual - expected <= 512U :
                                expected - actual <= 512U;
}

static int launch(TuRing *ring, DmaBuffer *page, u32 code,
                  const u32 *args, u32 words, u32 grid)
{
    u64 seqno;
    return tu_unit_copy(ring, page, U48_ARGS, (void *)args,
                        words * 4U, false) ||
           tu_dispatch_launch_geometry(ring, code, U48_ARGS,
                                       grid, 32U, 0U, &seqno) ||
           tu_ring_wait(ring, seqno) ? -1 : 0;
}

static int one_shape(TuRing *ring, DmaBuffer *page, u32 dim)
{
    const u32 cache_bytes = (U48_POSITIONS * dim + 4U) * 4U;
    for (u32 head = 0; head < 2U; ++head)
        for (u32 i = 0; i < dim; ++i)
            query[head * dim + i] = i ? 0U : 0x3f800000U;
    for (u32 i = 0; i < U48_POSITIONS * dim + 4U; ++i)
        key_cache[i] = value_cache[i] = U48_POISON;
    if (tu_unit_copy(ring, page, U48_Q, query, 2U * dim * 4U, false) ||
        tu_unit_copy(ring, page, U48_K_CACHE, key_cache,
                     cache_bytes, false) ||
        tu_unit_copy(ring, page, U48_V_CACHE, value_cache,
                     cache_bytes, false))
        return -1;
    for (u32 position = 0; position < U48_POSITIONS; ++position) {
        u32 append_args[5U] = {U48_NEW_K, U48_NEW_V,
            U48_K_CACHE + position * dim * 4U,
```

正数位型的单调次序让客体可以用整数差衡量有限 ULP 误差。`near_positive` 首先拒绝符号错误、无穷大和 NaN，再允许最多 512 个 FP32 位型间隔。概率与 PV 的预期值独立于设备输出预先写入固定数组，覆盖长度一、二、三。该容差绑定本章有限输入范围和主机 `expf` 实现，正式模型由后续独立 oracle 验收。

### 缓存初始状态与新 token

`examples/tutorial/tests/units/u48.c` 中这一段直接实现缓存初始状态与新 token；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
            U48_V_CACHE + position * dim * 4U, dim};
        for (u32 i = 0; i < dim; ++i) {
            new_key[i] = i ? 0U : integer_bits(2U * position);
            new_value[i] = integer_bits(2U * position + 1U);
        }
        if (tu_unit_copy(ring, page, U48_NEW_K, new_key,
                         dim * 4U, false) ||
            tu_unit_copy(ring, page, U48_NEW_V, new_value,
                         dim * 4U, false) ||
            launch(ring, page, U48_APPEND_CODE, append_args, 5U,
                   (dim + 31U) / 32U) ||
            tu_unit_copy(ring, page, U48_K_CACHE, key_cache,
                         cache_bytes, true) ||
            tu_unit_copy(ring, page, U48_V_CACHE, value_cache,
                         cache_bytes, true))
            return -1;
        for (u32 slot = 0; slot < U48_POSITIONS * dim + 4U; ++slot) {
            u32 pos = slot / dim;
            u32 component = slot % dim;
            u32 expected_k = pos <= position && pos < U48_POSITIONS ?
                (component ? 0U : integer_bits(2U * pos)) : U48_POISON;
            u32 expected_v = pos <= position && pos < U48_POSITIONS ?
                integer_bits(2U * pos + 1U) : U48_POISON;
            if (key_cache[slot] != expected_k ||
                value_cache[slot] != expected_v)
                return -1;
        }
        for (u32 head = 0; head < 2U; ++head) {
            u32 qk_args[6U] = {U48_Q + head * dim * 4U, U48_K_CACHE,
                               U48_SCORES, dim, position + 1U,
                               0x3f000000U};
            u32 soft_args[4U] = {U48_SCORES, U48_PROBS,
                                 U48_MIDDLE, position + 1U};
            u32 pv_args[5U] = {U48_PROBS, U48_V_CACHE,
                               U48_OUTPUT, dim, position + 1U};
            for (u32 i = 0; i < 4U; ++i)
                scores[i] = probs[i] = U48_POISON;
            for (u32 i = 0; i < 3U; ++i)
                middle[i] = U48_POISON;
            for (u32 i = 0; i < dim + 4U; ++i)
                output[i] = U48_POISON;
            if (tu_unit_copy(ring, page, U48_SCORES, scores,
                             sizeof(scores), false) ||
                tu_unit_copy(ring, page, U48_PROBS, probs,
                             sizeof(probs), false) ||
```

每次维度试验先把整个 K/V 缓存填成 poison，并上传两条 query。位置从零递增，当前新 K 的首分量为 0、2、4，其余分量为零。V 的每个分量分别为 1、3、5，便于 PV 输出直接检验权重加权。追加由 GPU 内核完成，客体随后读回全部缓存，验证当前槽改变而未来槽和尾 guard 未动。

### QK 与 softmax 的逐阶段检查

`examples/tutorial/tests/units/u48.c` 中这一段直接实现QK 与 softmax 的逐阶段检查；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
                tu_unit_copy(ring, page, U48_MIDDLE, middle,
                             sizeof(middle), false) ||
                tu_unit_copy(ring, page, U48_OUTPUT, output,
                             (dim + 4U) * 4U, false) ||
                launch(ring, page, U48_QK_CODE, qk_args, 6U, 1U) ||
                tu_unit_copy(ring, page, U48_SCORES, scores,
                             sizeof(scores), true))
                return -1;
            for (u32 i = 0; i < 4U; ++i)
                if (scores[i] != (i <= position ? integer_bits(i) :
                                  U48_POISON))
                    return -1;
            if (launch(ring, page, U48_SOFT_CODE, soft_args, 4U, 1U) ||
                tu_unit_copy(ring, page, U48_PROBS, probs,
                             sizeof(probs), true) ||
                tu_unit_copy(ring, page, U48_MIDDLE, middle,
                             sizeof(middle), true))
                return -1;
            if (middle[0] != integer_bits(position) ||
                !near_positive(middle[1], denom_bits[position]) ||
                middle[2] != U48_POISON)
                return -1;
            for (u32 i = 0; i < 4U; ++i)
                if (i <= position ?
                    !near_positive(probs[i], probability_bits[position][i]) :
                    probs[i] != U48_POISON)
                    return -1;
            if (launch(ring, page, U48_PV_CODE, pv_args, 5U,
                       (dim + 31U) / 32U) ||
                tu_unit_copy(ring, page, U48_OUTPUT, output,
                             (dim + 4U) * 4U, true))
                return -1;
            for (u32 i = 0; i < dim + 4U; ++i)
                if (i < dim ?
                    !near_positive(output[i], output_bits[position]) :
                    output[i] != U48_POISON)
                    return -1;
        }
    }
    return 0;
}

int tu_test_unit48(void)
{
    DmaBuffer page = {0};
```

每个 query head 分别启动 QK，输出分数要求恰好为 0、1、2 的有效前缀。接着 GPU softmax 写出最大值、分母和逐位置概率，客体读回后与固定 oracle 比较。未生效的位置仍应保持 poison，防止软最大化越过当前解码长度。两条 query 都指向同一 KV 缓存，这在测试中就是最小 GQA 共享关系。

### PV、尾块与累计结果

`examples/tutorial/tests/units/u48.c` 中这一段直接实现PV、尾块与累计结果；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
    static const struct {
        u32 address;
        const u8 *start;
        const u8 *end;
    } kernels[] = {
        {U48_APPEND_CODE, tu_gpu_attn_append_start, tu_gpu_attn_append_end},
        {U48_QK_CODE, tu_gpu_attn_qk_start, tu_gpu_attn_qk_end},
        {U48_SOFT_CODE, tu_gpu_attn_softmax_start,
         tu_gpu_attn_softmax_end},
        {U48_PV_CODE, tu_gpu_attn_pv_start, tu_gpu_attn_pv_end},
    };
    u32 count = 0, shape = 0;
    int result = -1;

    if (tu_run_user_unit(48U) || dma_alloc_pages(0, &page))
        goto done;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &rings[card];
        ring->card = &tu_devices[card];
        count = card + 1U;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES))
            goto done;
        for (u32 index = 0; index < sizeof(kernels) / sizeof(kernels[0]);
             ++index) {
            u64 bytes = kernels[index].end - kernels[index].start;
            if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
                tu_dispatch_upload(ring, kernels[index].address,
                                   kernels[index].start, (u32)bytes))
                goto done;
        }
        for (shape = 0; shape < 2U; ++shape)
            if (one_shape(ring, &page, shape ? 33U : 7U))
                goto done;
    }
    tu_puts("TU U48 CHECK append=1 qk=1 softmax=1 pv=1 gqa=2:1 positions=3 tails=2\n");
    result = 0;
done:
    if (result) {
        tu_puts("TU U48 DIAG card="); tu_print_dec(count);
        tu_puts(" shape="); tu_print_dec(shape);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) ? -1 : result;
}
```

PV 使用刚计算出的概率与同一位置的 V 缓存，输出所有有效 head dimension。维度 7 和 33 分别覆盖单 Warp 尾部及第二 CTA 的单元素尾部。数值检查后还比较四个保护元素，使过量线程的写入直接可见。所有卡、位置、head 和维度都通过后，固定测试才打印 U48 CHECK。

## 2. 四次 GPU 派发的内存所有权

append 写缓存，QK 只读 K 缓存，softmax 只读 scores，PV 只读概率和 V 缓存。固定程序在同一 Ring 上等待每次派发完成，再读回中间量和发起下一段。这样的顺序把缓存位置与有效长度绑定起来，未来 poison 槽不会被提前纳入 softmax。每个阶段的 GPU 地址都由参数页显式提供，内核不从主机指针猜测 VRAM 布局。

### 真实 GPU 缓存追加

`examples/tutorial/tests/gpu/attn_append.S` 中这一段直接实现真实 GPU 缓存追加；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```text
/* Copy the next key/value vector into the position selected by the caller. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* new K */
    lw      a2, 4(a0)       /* new V */
    lw      a3, 8(a0)       /* K cache position */
    lw      a4, 12(a0)      /* V cache position */
    lw      a5, 16(a0)      /* head dimension */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    slli    t1, t1, 5
    andi    t2, t0, 31
    add     t0, t1, t2
    bgeu    t0, a5, .Ldone
    slli    t0, t0, 2
    add     a1, a1, t0
    add     a2, a2, t0
    add     a3, a3, t0
    add     a4, a4, t0
    flw     f1, 0(a1)
    flw     f2, 0(a2)
    fsw     f1, 0(a3)
    fsw     f2, 0(a4)
.Ldone:
    ebreak
```

内核从 `mhartid` 计算线性维度，越过 head dimension 的线程不读新向量也不写缓存。客体传入已经计算好的目标位置地址，GPU 才把 K 和 V 同时复制到该位置。位置排序由客体的逐次等待保证，而不是由设备隐式猜测。缓存内容在下一次 QK 和 PV 读取前已经通过 Ring 完成。

### 逐位置 QK 点积

`examples/tutorial/tests/gpu/attn_qk.S` 中这一段直接实现逐位置 QK 点积；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```text
/* One lane computes one active cache position for one query head. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* query head */
    lw      a2, 4(a0)       /* K cache head */
    lw      a3, 8(a0)       /* scores */
    lw      a4, 12(a0)      /* head dimension */
    lw      a5, 16(a0)      /* active positions */
    lw      a6, 20(a0)      /* scale FP32 bits */
    csrrs   t0, mhartid, x0
    bgeu    t0, a5, .Ldone
    slli    a7, a4, 2
    add     t1, t0, x0
.Lposition:
    beq     t1, x0, .Lposition_done
    add     a2, a2, a7
    addi    t1, t1, -1
    jal     x0, .Lposition
.Lposition_done:
    add     t2, a1, x0
    add     t3, a2, x0
    add     t4, a4, x0
    fmv.w.x f1, x0
.Ldot:
    flw     f2, 0(t2)
    flw     f3, 0(t3)
    fmul.s  f4, f2, f3, rne
    fadd.s  f1, f1, f4, rne
    addi    t2, t2, 4
    addi    t3, t3, 4
    addi    t4, t4, -1
    bne     t4, x0, .Ldot
    fmv.w.x f2, a6
    fmul.s  f1, f1, f2, rne
    slli    t0, t0, 2
    add     a3, a3, t0
    fsw     f1, 0(a3)
.Ldone:
    ebreak
```

一个 lane 负责一个有效历史位置，沿 head dimension 串行累加 query 与该位置 K 的乘积。每个乘法和加法都用已有 SoftFloat RNE 子集，末尾再乘上传的 scale 位型。测试使用 scale=0.5，生成可精确表示的分数 0、1、2。越过 active positions 的 lane 直接退出，不碰 score 的 poison 后缀。

### 最大值扫描与比较

`examples/tutorial/tests/gpu/attn_softmax.S` 中这一段直接实现最大值扫描与比较；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```text
/* Stable softmax: maximum, host-exp-backed VEXP.S, sum, divide. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* scores */
    lw      a2, 4(a0)       /* probabilities */
    lw      a3, 8(a0)       /* max and denominator */
    lw      a4, 12(a0)      /* active positions */
    csrrs   t0, mhartid, x0
    bne     t0, x0, .Ldone
    flw     f1, 0(a1)
    addi    t0, x0, 1
.Lmax:
    bgeu    t0, a4, .Lmax_done
    slli    t1, t0, 2
    add     t1, a1, t1
    flw     f2, 0(t1)
    flt.s   t2, f1, f2
    beq     t2, x0, .Lmax_next
    fmv.x.w t2, f2
    fmv.w.x f1, t2
.Lmax_next:
    addi    t0, t0, 1
    jal     x0, .Lmax
.Lmax_done:
    fsw     f1, 0(a3)
```

softmax 只让 lane 0 做短序列扫描，因为当前固定窗口最多三个有效位置。`flt.s` 在标准 FP 比较编码中返回整数布尔值，更新最大值时仅搬运原始 FP 位型。先找最大值再做指数可以避免直接对大正分数取指数的放大风险。中间最大值写入独立槽，客体能够判断稳定化是否实际执行。

### 指数与归一化

`examples/tutorial/tests/gpu/attn_softmax.S` 中这一段直接实现指数与归一化；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```text
    fmv.w.x f5, x0
    addi    t0, x0, 0
.Lexp:
    bgeu    t0, a4, .Lexp_done
    slli    t1, t0, 2
    add     t2, a1, t1
    flw     f2, 0(t2)
    fsub.s  f3, f2, f1, rne
    .word   ((0x7c << 25) | (3 << 15) | (4 << 7) | 0x53)
    fadd.s  f5, f5, f4, rne
    add     t2, a2, t1
    fsw     f4, 0(t2)
    addi    t0, t0, 1
    jal     x0, .Lexp
.Lexp_done:
    fsw     f5, 4(a3)
    addi    t0, x0, 0
.Lnorm:
    bgeu    t0, a4, .Ldone
    slli    t1, t0, 2
    add     t2, a2, t1
    flw     f4, 0(t2)
    fdiv.s  f4, f4, f5, rne
    fsw     f4, 0(t2)
    addi    t0, t0, 1
    jal     x0, .Lnorm
.Ldone:
    ebreak
```

每个分数先减去最大值，再送入私有 VEXP.S；该指令由主机 `expf` 软件实现。指数的和成为分母，随后 FDIV.S 把每个指数变成概率。缓存 score 和 probability 使用不同区域，避免原地覆盖尚未读取的分数。概率尾部没有参与循环，因而会保留派发前的 poison。

### 按维度 PV 加权

`examples/tutorial/tests/gpu/attn_pv.S` 中这一段直接实现按维度 PV 加权；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```text
/* One lane owns one output dimension for one query head. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* probabilities */
    lw      a2, 4(a0)       /* V cache head */
    lw      a3, 8(a0)       /* output head */
    lw      a4, 12(a0)      /* head dimension */
    lw      a5, 16(a0)      /* active positions */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    slli    t1, t1, 5
    andi    t2, t0, 31
    add     t0, t1, t2
    bgeu    t0, a4, .Ldone
    slli    t1, t0, 2
    add     a2, a2, t1
    add     a3, a3, t1
    slli    a4, a4, 2
    fmv.w.x f1, x0
.Lsum:
    flw     f2, 0(a1)
    flw     f3, 0(a2)
    fmul.s  f4, f2, f3, rne
    fadd.s  f1, f1, f4, rne
    addi    a1, a1, 4
    add     a2, a2, a4
    addi    a5, a5, -1
    bne     a5, x0, .Lsum
    fsw     f1, 0(a3)
.Ldone:
    ebreak
```

PV 为每个输出维度分配一个线程，沿历史位置读取概率和对应 V 分量。V 指针每轮按 `head_dim*4` 字节跨过一整行缓存，概率指针每轮前进四字节。乘加次序固定，便于把输出与给定的 512 ULP oracle 对比。第 33 个维度落到第二 CTA，额外线程仍由边界分支挡住。

## 3. FLT.S、VEXP.S 与数值容差

稳定 softmax 先取最大分数，再计算 `exp(score-max)`，降低大正数直接指数化的溢出风险。本章为这一步开放标准 FLT.S 与私有 funct7=0x7c 的 VEXP.S，并维持 rs2=0 的编码要求。VEXP.S 沿用主机 `expf` 软件语义，FDIV.S 由 U47 的 SoftFloat 路径提供。概率与 PV 以固定 512 ULP 容差核对。

### SoftFloat 与主机 expf 的分界

`examples/tutorial/reference/device/tu_fp.c` 中这一段直接实现SoftFloat 与主机 expf 的分界；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
#if TU_STAGE >= 23
    case 0x0cU: value = float32_div(make_float32(left),
                                    make_float32(right), &status); break;
    case 0x2cU: value = float32_sqrt(make_float32(left), &status); break;
#endif
    default: return false;
    }
    *result = float32_val(value);
    flags = get_float_exception_flags(&status);
    *riscv_flags = tu_fp_riscv_flags(flags);
    return true;
}

#if TU_STAGE >= 24
bool tu_fp_less(uint32_t left, uint32_t right, uint32_t *result,
                uint32_t *riscv_flags)
{
    float_status status = {0};
    if (!result || !riscv_flags)
        return false;
    tu_fp_status_init(&status);
    *result = float32_lt(make_float32(left), make_float32(right), &status);
    *riscv_flags = tu_fp_riscv_flags(get_float_exception_flags(&status));
    return true;
}

uint32_t tu_fp_exp_host(uint32_t raw)
{
    float input, output;
    uint32_t bits;
    memcpy(&input, &raw, sizeof(input));
    output = expf(input);
    memcpy(&bits, &output, sizeof(bits));
    return bits;
}
#endif
```

FLT.S 调用 SoftFloat 比较并带回标准 flags，保持与新除法和平方根一致的状态约定。VEXP.S 把 FP32 位型复制为主机 float，调用 `expf`，再复制回位型。U48 的固定 oracle 使用有限正值，并按最多 512 ULP 的位型距离验收。换用不同主机数学库时应重新运行这组数值门禁。

### 译码允许的指令集合

`examples/tutorial/reference/device/tu_simt.c` 中这一段直接实现译码允许的指令集合；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
            break;
        case 0x53U: /* RNE FP arithmetic and raw FP/GPR moves. */
            if ((funct3 != 0U &&
                 !(TU_STAGE >= 24 && funct7 == 0x50U && funct3 == 1U)) ||
                (funct7 != 0x00U && funct7 != 0x04U &&
                 funct7 != 0x08U && funct7 != 0x70U &&
                 funct7 != 0x78U &&
                 !(TU_STAGE >= 23 &&
                   (funct7 == 0x0cU || funct7 == 0x2cU)) &&
                 !(TU_STAGE >= 24 &&
                   (funct7 == 0x50U || funct7 == 0x7cU))) ||
                ((funct7 == 0x70U || funct7 == 0x78U ||
                  funct7 == 0x2cU || funct7 == 0x7cU) && rs2 != 0U))
                return false;
            break;
#endif
        case 0x13U: /* ADDI, XORI, ANDI, SLLI, SRLI */
            if (funct3 != 0U && funct3 != 4U && funct3 != 7U &&
                funct3 != 1U && funct3 != 5U)
                return false;
            if ((funct3 == 1U || funct3 == 5U) && funct7 != 0U)
                return false;
            imm = tu_sext(ins >> 20, 12U);
            break;
        case 0x33U: /* ADD or SUB */
            if (funct3 != 0U || (funct7 != 0U && funct7 != 0x20U))
```

OP-FP 只接受当前级别列出的 funct7 与合法 funct3，VEXP.S 还要求 rs2 为零。FLT.S 是本章唯一新增的标准比较形式，不开放整个 FP compare 家族。旧设备级别仍拒绝这些位型，避免 U08 或 U47 在无意中获得新行为。非法编码导致本次派发失败，不生成正常结果。

### 执行时的寄存器目标

`examples/tutorial/reference/device/tu_simt.c` 中这一段直接实现执行时的寄存器目标；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
                              warp->fp_regs[lane][rs2]
#endif
                              TU_MEMORY_ARG);
                writes_integer = false;
                break;
            }
            case 0x53U:
                if (funct7 == 0x78U) {
                    warp->fp_regs[lane][rd] = r[rs1];
                    writes_integer = false;
                } else if (funct7 == 0x70U) {
                    value = warp->fp_regs[lane][rs1];
#if TU_STAGE >= 24
                } else if (funct7 == 0x50U) {
                    uint32_t flags;
                    if (!tu_fp_less(warp->fp_regs[lane][rs1],
                                    warp->fp_regs[lane][rs2],
                                    &value, &flags))
                        return false;
                    stats->fp_flags |= flags;
                } else if (funct7 == 0x7cU) {
                    warp->fp_regs[lane][rd] =
                        tu_fp_exp_host(warp->fp_regs[lane][rs1]);
                    writes_integer = false;
#endif
                } else {
                    uint32_t flags;

                    if (!tu_fp_binary(funct7, warp->fp_regs[lane][rs1],
                                      warp->fp_regs[lane][rs2], &value,
                                      &flags))
```

FLT.S 的目标是整数寄存器，VEXP.S 的目标仍是 FP 寄存器；这一区别影响后面的分支。比较后的 flags 合并到派发统计，而指数没有伪造 SoftFloat 异常位。两个源寄存器都属于同一个活跃 lane，不会跨 head 偷读状态。此处复用解释器既有 OP-FP 分支，未创建第二个设备执行器。

## 4. 累计构建与设备故障边界

所有测试数据从客体静态数组经 DMA 上传，GPU 结果经同一路径读回。一个卡的任一阶段失败就停止该卡后续工作，并复位已启动卡。构建清单固定 U48 的四份 GPU 源和新用户镜像，外层只能在 49 个有序标记全部到齐时输出 RUN PASS。development 的 TODO 源只要求编译闭包，不能用 reference 的数值结果代替其实现。

### DMA 回读的顺序

`examples/tutorial/tests/units/tu_test_support.c` 中这一段直接实现DMA 回读的顺序；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
#include "tu_test_support.h"
#include <rvos/mmio.h>

volatile u32 *tu_unit_reg(const TuRing *ring, u32 offset)
{
    return (volatile u32 *)(ring->card->bar[0].addr + offset);
}

u64 tu_unit_read64(const TuRing *ring, u32 low, u32 high)
{
    u32 first, last, lo;

    do {
        first = *tu_unit_reg(ring, high);
        lo = *tu_unit_reg(ring, low);
        last = *tu_unit_reg(ring, high);
    } while (first != last);
    return ((u64)last << 32) | lo;
}

int tu_unit_copy(TuRing *ring, DmaBuffer *page, u64 vram_offset,
                 void *buffer, u32 bytes, bool from_vram)
{
    u8 *staging, *data = buffer;

    if (!ring || !page || !page->cpu_addr || !buffer || !bytes ||
        bytes > TU_DMA_PAGE_BYTES)
        return -1;
    staging = page->cpu_addr;
    if (!from_vram) {
        for (u32 i = 0; i < bytes; ++i)
            staging[i] = data[i];
    }
    if (tu_dma_transfer(ring, page->phys_addr, vram_offset,
                        bytes, from_vram) != 0)
        return -1;
    if (from_vram) {
        for (u32 i = 0; i < bytes; ++i)
            data[i] = staging[i];
    }
    return 0;
}

int tu_unit_expect_fault(TuRing *ring, u64 seqno, u64 old_completed,
                         u32 error_bits)
```

固定测试通过真实 Copy 命令上传每个阶段的参数和数组。`tu_unit_copy` 读回时先等待 DMA，再把暂存页内容交给客体检查。QK、softmax、PV 三次等待之间的顺序因此可在当前单 Ring 路径上解释。若任一步复制失败，后面的数值判断不会以旧数据继续。

### 失败后的清理

`examples/tutorial/tests/units/tu_test_support.c` 中这一段直接实现失败后的清理；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
{
    u32 error;
    u64 fault, completed;

    if (tu_ring_wait(ring, seqno) == 0)
        return -1;
    mmio_acquire();
    error = *tu_unit_reg(ring, GPGPU_REG_ERROR_STATUS);
    fault = tu_unit_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                          GPGPU_REG_FAULT_SEQ_HI);
    completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                              GPGPU_REG_COMPLETED_SEQ_HI);
    return (error & error_bits) == error_bits && fault == seqno &&
           completed == old_completed ? 0 : -1;
}

int tu_unit_reset_all(TuRing *rings, u32 count, DmaBuffer *page)
{
    bool cleanup_ok = true;

    for (u32 i = 0; i < count; ++i) {
        if (tu_ring_reset(&rings[i]) != 0)
            cleanup_ok = false;
    }
    if (!cleanup_ok) {
        tu_puts("TU UNIT CLEANUP FAIL: DMA page retained\n");
        return -1;
    }
    if (page && page->cpu_addr)
        dma_free_pages(page);
```

本章会反复派发四类内核，异常时统一复位已经初始化的卡。复位成功才释放 DMA 页，防止仍在途的 Copy 使用已释放物理页。任何清理异常都返回失败，不会污染 U49 的累计输入。多卡模式每张卡独立拥有 Ring，其他卡的成功不能覆盖一张卡的失败。

### 用户程序与 GPU blob 闭包

`examples/tutorial/build.py` 中这一段直接实现用户程序与 GPU blob 闭包；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

> **示意片段**：展示累计构建清单如何关联本单元、依赖模块与开发剖面。

```python
                "depends", "development_modules", "provided_extra", "fixed_tests",
                "device_modules", "device_headers", "gpu_tests", "device_counts",
                "assertions"}
    allowed = required | {"fixed_headers", "gpu_fp_tests", "user_tests",
                          "shared_headers", "user_modules", "user_gpu_blobs"}
    for index, item in enumerate(units):
        if (not required <= item.keys() or not item.keys() <= allowed or
                item["document"] != document_by_id[item["id"]] or
                item["depends"] != ([] if index == 0 else [f"{index-1:02d}"])):
            raise SystemExit(f"invalid unit manifest entry {index:02d}")
        headers = item.get("fixed_headers", [])
        fp_tests = item.get("gpu_fp_tests", [])
        user_tests = item.get("user_tests", [])
        user_modules = item.get("user_modules", [])
        user_gpu_blobs = item.get("user_gpu_blobs", {})
        if (not isinstance(headers, list) or
                any(not isinstance(path, str) or
                    not re.fullmatch(r"tests/units/[A-Za-z0-9_]+\.h", path)
                    for path in headers) or
                len(headers) != len(set(headers))):
            raise SystemExit(f"invalid fixed-header list {index:02d}")
        if (not isinstance(fp_tests, list) or
                len(fp_tests) != len(set(fp_tests)) or
                any(path not in item["gpu_tests"] or not path.endswith(".S")
                    for path in fp_tests)):
            raise SystemExit(f"invalid RV32F program list {index:02d}")
        if (not isinstance(user_tests, list) or
                len(user_tests) != len(set(user_tests)) or
                any(not isinstance(path, str) or not re.fullmatch(
                    r"tests/user/u\d{2}\.c", path) for path in user_tests) or
                (index < 10 and user_tests)):
            raise SystemExit(f"invalid RV64 user program list {index:02d}")
        if (not isinstance(user_modules, list) or
                any(not isinstance(path, str) or not re.fullmatch(
                    r"user/[A-Za-z0-9_]+\.(?:c|h)", path)
                    for path in user_modules) or
                len(user_modules) != len(set(user_modules)) or
                (index < 19 and user_modules)):
            raise SystemExit(f"invalid profile user module list {index:02d}")
        if (not isinstance(user_gpu_blobs, dict) or
                (index < 20 and user_gpu_blobs) or
                (item["status"] != "implemented" and user_gpu_blobs)):
            raise SystemExit(f"invalid user GPU blob mapping {index:02d}")
        for program, blobs in user_gpu_blobs.items():
            if (not isinstance(program, str) or program not in user_tests or
                    not isinstance(blobs, list) or not blobs or
                    any(not isinstance(path, str) or not re.fullmatch(
```

清单把固定 GPU 汇编、用户 ELF 与共享测试写进同一源输入集合。U48 新增的四份 `.S` 均选择 RV32F 工具链，但不直接复制生产设备的内核二进制。源码变化会改变指纹，单卡和六卡证据需要按指纹成对比较。缺失用户 ELF 或 GPU blob 会在构建期终止，而不是在运行期伪装成 PASS。

### 累计状态的结构门禁

`examples/tutorial/build.py` 中这一段直接实现累计状态的结构门禁；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```python
                        r"tests/gpu/[A-Za-z0-9_]+\.S", path) or
                        path not in item["gpu_tests"] for path in blobs) or
                    len(blobs) != len(set(blobs))):
                raise SystemExit(f"invalid user GPU blob mapping {index:02d}")
        if item["status"] == "implemented" and index >= 21:
            previous_gpu_blobs = units[index - 1].get("user_gpu_blobs", {})
            if any(user_gpu_blobs.get(program) != blobs
                   for program, blobs in previous_gpu_blobs.items()):
                raise SystemExit(
                    f"missing cumulative user GPU blobs {index:02d}")
        if item["status"] == "implemented":
            if (not isinstance(item["device_level"], int) or
                    isinstance(item["device_level"], bool) or
                    item["device_level"] < 0 or
                    not isinstance(item["device_counts"], list) or
                    not item["device_counts"] or
                    any(type(count) is not int or not 0 <= count <= 6
                        for count in item["device_counts"]) or
                    len(set(item["device_counts"])) != len(item["device_counts"]) or
                    (index == 0 and item["device_counts"] != [0]) or
                    (index > 0 and 0 in item["device_counts"]) or
                    not item["development_modules"] or
                    not item["fixed_tests"] or
                    (any(count > 0 for count in item["device_counts"]) and
                     not item["device_modules"]) or
                    not item["assertions"] or
                    any(not isinstance(marker, str) or not re.fullmatch(
                        r"TU (?:STAGE PASS stage|UNIT PASS unit)=\d{2}", marker)
                        for marker in item["assertions"]) or
                    any(units[int(dep)]["status"] != "implemented"
                        for dep in item["depends"]) or
                    (item["device_level"] < 8 and fp_tests)):
                raise SystemExit(f"implemented unit contract mismatch {index:02d}")
            if index >= 10:
                previous_user_tests = units[index - 1].get("user_tests", [])
                new_user_test = f"tests/user/u{index:02d}.c"
                if (not user_tests or user_tests not in
                        (previous_user_tests,
                         [*previous_user_tests, new_user_test])):
                    raise SystemExit(
                        f"invalid cumulative RV64 user programs {index:02d}")
        elif (item["status"] != "pending" or headers or fp_tests or user_tests or
              user_modules or
              item["device_level"] is not None or
              item["device_counts"] or len(item["fixed_tests"]) != 1 or
              item["fixed_tests"][0] != f"tests/units/u{index:02d}.c" or
              item["development_modules"] or item["device_modules"] or
              item["device_headers"] or item["gpu_tests"]):
            raise SystemExit(f"pending unit contract mismatch {index:02d}")
    return data, {item["id"]: item for item in units}


def selected_unit(unit, stage):
    if unit is not None and stage is not None and unit != stage:
        raise SystemExit("UNIT and STAGE select different programs")
```

`implemented` 单元必须有设备级别、卡数、固定测试与全序断言。U48 继承 U00–U47 的全部源和用户程序，再追加自己的四段路径。这个约束让新的 Attention 实验不能绕过之前的 GEMV 和 RMSNorm。外层运行器还核对实际串口标记的顺序和数量。

### 用户镜像选择

`examples/tutorial/reference/kernel/task.c` 中这一段直接实现用户镜像选择；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
    else if (unit == 46U) {
        start = tu_user_u46_start;
        end = tu_user_u46_end;
    }
#endif
#if TU_UNIT >= 47
    else if (unit == 47U) {
        start = tu_user_u47_start;
        end = tu_user_u47_end;
    }
#endif
#if TU_UNIT >= 48
    else if (unit == 48U) {
        start = tu_user_u48_start;
        end = tu_user_u48_end;
    }
#endif
#if TU_UNIT >= 49
    else if (unit == 49U) {
        start = tu_user_u49_start;
        end = tu_user_u49_end;
    }
#endif
#if TU_UNIT >= 50
    else if (unit == 50U) {
        start = tu_user_u50_start;
```

内核选择精确的 U48 用户 ELF 起止符号，再由既有 Task 调度执行两个槽。这个用户镜像提供累计程序身份和 yield 门禁，数值算子在固定 GPU 内核探针内真实执行。若符号分支遗漏，用户任务会在 GPU 数值探针前失败。这个边界和 U45 曾遇到的选择遗漏相同，但本章已经将入口接入。

### 主入口顺序

`examples/tutorial/support/tu_main.c` 中这一段直接实现主入口顺序；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```c
#endif
#if TU_UNIT >= 47
    status = tu_test_unit47();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=47\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=47\n");
#endif
#if TU_UNIT >= 48
    status = tu_test_unit48();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=48\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=48\n");
#endif
#if TU_UNIT >= 49
    status = tu_test_unit49();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=49\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=49\n");
#endif
#if TU_UNIT >= 50
    status = tu_test_unit50();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=50\n");
        return;
    }
```

U47 的通过是 U48 启动的前提，主入口只在前驱成功后调用本单元。U48 CHECK 在全部位置和 head 核对结束后才出现。失败时只打印本单元 FAIL，外层不会误把部分前缀算成 49 个标记。每一章都有独立固件镜像，不能拼接不同运行的串口行。

## 5. 复现、权威参照与未实现边界

服务器上分别运行 `make -C examples/tutorial UNIT=48 PROFILE=reference DEVICES=1 run` 和 `DEVICES=6 run`，并记录完整 source 指纹和 `TU U48 CHECK` 行。实际验证还应看到 U46、U47 的前驱标记以及本章 49 个累计标记。官方 [Qwen2 pinned config](https://huggingface.co/Qwen/Qwen2-0.5B-Instruct/blob/c540970f9e29518b1d8f06ab8b24cba66ad77b6d/config.json) 给出生产模型的 head 数、KV head 数和 hidden size；[Transformers v4.40.1 Qwen2 源码](https://github.com/huggingface/transformers/blob/v4.40.1/src/transformers/models/qwen2/modeling_qwen2.py) 提供缓存更新、GQA 重复和 Attention 乘法的概念参照。固定样本采用同一种 Q/K/V 顺序，但只有 2:1 head 与三个位置；未复制 RoPE、完整层、分片或生产显卡执行路径。

[CUDA 编程指南](https://docs.nvidia.com/cuda/cuda-programming-guide/02-basics/writing-cuda-kernels.html) 可帮助理解线程与数据索引，[RISC-V F 扩展](https://github.com/riscv/riscv-isa-manual/blob/main/src/unpriv/f-st-ext.adoc) 定义标准比较和除法。私有 VEXP.S 是项目编码，运行结果受主机 `expf` 影响，不能与标准 GPU 特殊函数指令直接等同。下一章将消费同一 GEMV 和指数能力拼接门控 MLP。

### 归一化的前驱算法

`examples/tutorial/tests/gpu/rmsnorm_fp32.S` 中这一段直接实现归一化的前驱算法；保持源码行序可以核对参数从哪个阶段产生并由谁消费。

```text
.Lskip:
    .word   0x0000002b
    srli    t2, t2, 1
    bne     t2, x0, .Lreduce
    addi    t4, x0, 0
    .word   ((29 << 15) | (1 << 12) | (28 << 7) | 0x2b)
    fmv.w.x f1, t3
    fmv.w.x f2, a7
    fdiv.s  f3, f1, f2, rne
    fmv.w.x f4, a6
    fadd.s  f4, f3, f4, rne
    fsqrt.s f5, f4, rne
    lw      t3, 28(a0)      /* FP32 one, supplied as raw bits */
    fmv.w.x f6, t3
    fdiv.s  f6, f6, f5, rne
    bne     t0, x0, .Loutput
    fsw     f3, 0(a4)
    fsw     f5, 4(a4)
    fsw     f6, 8(a4)
.Loutput:
    add     t1, t0, x0
.Lout_loop:
    bgeu    t1, a5, .Ldone
    slli    t2, t1, 2
    add     t5, a1, t2
    flw     f1, 0(t5)
    add     t5, a2, t2
    flw     f2, 0(t5)
    fmul.s  f1, f1, f2, rne
    fmul.s  f1, f1, f6, rne
    add     t5, a3, t2
    fsw     f1, 0(t5)
    addi    t1, t1, 128
    jal     x0, .Lout_loop
.Ldone:
    ebreak
```

U48 复用 U47 引入的除法语义，但并不复用 RMSNorm 的共享归约代码。这里的片段展示 FDIV.S 与 FSQRT.S 已在私有设备存在，softmax 只需要其中的 FDIV.S。前驱测试继续在 U48 镜像里执行，保证新增 FLT.S/VEXP.S 没有改坏 U47 数值。两种归约的并行形状不同，不能把 one-CTA RMSNorm 等同于逐 head 短序列 softmax。

## 6. 如何理解通过和失败

单卡通过要求每个位置先追加再计算两条 query head，六卡则要求每张卡独立完成同一矩阵。任何中间值或 poison 断言失败，固定程序都不会打印 U48 CHECK；外层也不会输出 49 个标记的 RUN PASS。512 ULP 只约束本章的小范围正值、当前主机指数实现和指定求和顺序。[U49](49-gated-mlp.md) 将复用 GEMV 与 VEXP.S，并用五次派发和中间数组核对门控层数据流。
