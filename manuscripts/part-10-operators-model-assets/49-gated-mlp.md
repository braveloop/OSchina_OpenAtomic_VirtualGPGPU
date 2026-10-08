# U49：门控 MLP 的五段 GPU 数据流

[U48](48-attention-kv-cache.md) 已把多个 GPU 程序串为 Attention；U49 将每段的输入、输出和完成点推进到门控 MLP。固定程序先做 gate 与 up 两个 GEMV，再做逐元素 SwiGLU，随后 down GEMV，最后与 skip 向量相加。五段都由客体通过既有 ring 派发，独立中间窗口使每一步的数值和尾界可被检查。

## 1. 数据形状、布局与所有权

输入维度固定为 7，隐层分别取 31 和 33，输出维度为 7。三个权重矩阵都是行主序：gate/up 的形状为 7×hidden，down 的形状为 hidden×7；矩阵第一行填入非零值，其余行为零，让预期值易于独立计算。gate 输出为 1，up 输出为 2，因此 SwiGLU 的每个有效元素为 `2/(1+exp(-1))`；down 仅取隐层第一个元素，残差再加 3。这个构造同时检查列尾 31 和跨 warp 的 33，不能用“只跑一条标量公式”代替设备派发。

客体持有源数组、参数字和用于读回的缓冲；VRAM 持有每段的独立窗口。每个 DMA 与 dispatch 都通过等待序号形成可观察的先后关系。所有中间数组先写入 `0xdeadbeef`，检查有效范围和四字尾部；因而未写、越界写、错误复用都会露出。输出只允许有限正数 512 ULP 的差，NaN、无穷大和负号直接失败。

| 阶段 | 输出窗口 | 预期有效值 | 错误暴露方式 |
|---|---|---|---|
| gate GEMV | gate[hidden] | 1.0 | 逐元素位型与尾部 |
| up GEMV | up[hidden] | 2.0 | 逐元素位型与尾部 |
| SwiGLU | mid[hidden] | 约 1.462117 | 512 ULP 与尾部 |
| down GEMV | down[7] | 约 1.462117 | 512 ULP 与尾部 |
| residual | out[7] | 约 4.462117 | 512 ULP 与尾部 |

## 2. 固定客体怎样组织数据

### 五次派发与逐段 oracle

`examples/tutorial/tests/units/u49.c` 第 1 至 35 行的连续源码如下。

```c
#include "tu_test_support.h"

#define U49_GEMV 0xb0000U
#define U49_SWIGLU 0xb1000U
#define U49_RESIDUAL 0xb2000U
#define U49_ARGS 0xb3000U
#define U49_X 0xb4000U
#define U49_WG 0xb5000U
#define U49_WU 0xb6000U
#define U49_WD 0xb7000U
#define U49_GATE 0xb8000U
#define U49_UP 0xb9000U
#define U49_MID 0xba000U
#define U49_DOWN 0xbb000U
#define U49_SKIP 0xbc000U
#define U49_OUT 0xbd000U
#define U49_POISON 0xdeadbeefU

extern const u8 tu_gpu_gemv_fp32_start[], tu_gpu_gemv_fp32_end[];
extern const u8 tu_gpu_swiglu_fp32_start[], tu_gpu_swiglu_fp32_end[];
extern const u8 tu_gpu_residual_add_start[], tu_gpu_residual_add_end[];

static TuRing rings[TU_CARD_COUNT];
static u32 input[7U], weight_gate[7U * 33U], weight_up[7U * 33U];
static u32 weight_down[33U * 7U];
static u32 gate[33U + 4U], up[33U + 4U], mid[33U + 4U];
static u32 down[7U + 4U], skip[7U], output[7U + 4U];

static int near_positive(u32 actual, u32 expected)
{
    if ((actual & 0x80000000U) || (actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    return actual >= expected ? actual - expected <= 512U :
                                expected - actual <= 512U;
}
```

固定地址宏给程序、参数和数组各留独立 VRAM 窗口。
三个链接符号对稍后提供程序的实际长度。
静态客体数组持有输入、三张权重和各段读回值。
所有数组都先由客体拥有，DMA 才把副本送到设备。
poison 是尚未由有效 lane 写入的可观察状态。
near_positive 在计算 ULP 距离前排除负值和非有限结果。

`examples/tutorial/tests/units/u49.c` 第 37 至 58 行的连续源码如下。

```c
static int launch(TuRing *ring, DmaBuffer *page, u32 code,
                  const u32 *args, u32 words, u32 grid)
{
    u64 seqno;
    return tu_unit_copy(ring, page, U49_ARGS, (void *)args,
                        words * 4U, false) ||
           tu_dispatch_launch_geometry(ring, code, U49_ARGS,
                                       grid, 32U, 0U, &seqno) ||
           tu_ring_wait(ring, seqno) ? -1 : 0;
}

static int one_shape(TuRing *ring, DmaBuffer *page, u32 hidden)
{
    u32 gate_args[7U] = {U49_WG, U49_X, 0U, U49_GATE,
                         7U, hidden, 0U};
    u32 up_args[7U] = {U49_WU, U49_X, 0U, U49_UP,
                       7U, hidden, 0U};
    u32 silu_args[5U] = {U49_GATE, U49_UP, U49_MID, hidden,
                         0x3f800000U};
    u32 down_args[7U] = {U49_WD, U49_MID, 0U, U49_DOWN,
                         hidden, 7U, 0U};
    u32 residual_args[4U] = {U49_DOWN, U49_SKIP, U49_OUT, 7U};
```

launch 把本次参数字复制到 U49_ARGS 并用给定 grid 派发。
seqno 等待完成后调用者才能消费上游输出。
DMA、派发或等待出错会返回失败。
one_shape 把 hidden 填进五段的参数。
gate 与 up 的 K 为 7，而 down 的 K 为 hidden。
skip 固定为 3，输入只有首元素为 1。

`examples/tutorial/tests/units/u49.c` 第 60 至 79 行的连续源码如下。

```c
    for (u32 i = 0; i < 7U; ++i) {
        input[i] = i ? 0U : 0x3f800000U;
        skip[i] = 0x40400000U;
        down[i] = output[i] = U49_POISON;
    }
    for (u32 i = 7U; i < 11U; ++i)
        down[i] = output[i] = U49_POISON;
    for (u32 i = 0; i < hidden + 4U; ++i)
        gate[i] = up[i] = mid[i] = U49_POISON;
    for (u32 row = 0; row < 7U; ++row)
        for (u32 col = 0; col < hidden; ++col) {
            weight_gate[row * hidden + col] =
                row ? 0U : 0x3f800000U;
            weight_up[row * hidden + col] =
                row ? 0U : 0x40000000U;
        }
    for (u32 row = 0; row < hidden; ++row)
        for (u32 col = 0; col < 7U; ++col)
            weight_down[row * 7U + col] =
                row ? 0U : 0x3f800000U;
```

隐层窗口和结果窗口先装入 poison，保证漏写会被发现。
gate 第一行权重为 1，up 第一行为 2。
down 只让第一隐层行权重为 1，其余行都为零。
DMA 分别上传输入和三张矩阵，尺寸随 hidden 改变。
中间窗口上传时包含四个 guard，但程序只接收有效长度。
任一复制失败都阻止后面的派发。

`examples/tutorial/tests/units/u49.c` 第 80 至 99 行的连续源码如下。

```c
    if (tu_unit_copy(ring, page, U49_X, input, sizeof(input), false) ||
        tu_unit_copy(ring, page, U49_WG, weight_gate,
                     7U * hidden * 4U, false) ||
        tu_unit_copy(ring, page, U49_WU, weight_up,
                     7U * hidden * 4U, false) ||
        tu_unit_copy(ring, page, U49_WD, weight_down,
                     hidden * 7U * 4U, false) ||
        tu_unit_copy(ring, page, U49_GATE, gate,
                     (hidden + 4U) * 4U, false) ||
        tu_unit_copy(ring, page, U49_UP, up,
                     (hidden + 4U) * 4U, false) ||
        tu_unit_copy(ring, page, U49_MID, mid,
                     (hidden + 4U) * 4U, false) ||
        tu_unit_copy(ring, page, U49_DOWN, down,
                     sizeof(down), false) ||
        tu_unit_copy(ring, page, U49_SKIP, skip,
                     sizeof(skip), false) ||
        tu_unit_copy(ring, page, U49_OUT, output,
                     sizeof(output), false))
        return -1;
```

DMA 按 hidden 的实际大小复制输入、三张矩阵和所有中间窗口。
gate、up、mid 的上传范围包含四个 guard，而程序参数仅包含有效长度。
down、skip 与 out 拥有独立窗口，避免原地覆盖掩盖顺序错误。
任何复制失败都让 one_shape 返回，设备不会消费不完整的一组输入。
poison 在派发前已进入 VRAM，漏写的有效元素仍可在读回时识别。

`examples/tutorial/tests/units/u49.c` 第 100 至 121 行的连续源码如下。

```c
    if (launch(ring, page, U49_GEMV, gate_args, 7U,
               (hidden + 31U) / 32U) ||
        launch(ring, page, U49_GEMV, up_args, 7U,
               (hidden + 31U) / 32U) ||
        tu_unit_copy(ring, page, U49_GATE, gate,
                     (hidden + 4U) * 4U, true) ||
        tu_unit_copy(ring, page, U49_UP, up,
                     (hidden + 4U) * 4U, true))
        return -1;
    for (u32 i = 0; i < hidden + 4U; ++i)
        if (gate[i] != (i < hidden ? 0x3f800000U : U49_POISON) ||
            up[i] != (i < hidden ? 0x40000000U : U49_POISON))
            return -1;
    if (launch(ring, page, U49_SWIGLU, silu_args, 5U,
               (hidden + 31U) / 32U) ||
        tu_unit_copy(ring, page, U49_MID, mid,
                     (hidden + 4U) * 4U, true))
        return -1;
    for (u32 i = 0; i < hidden + 4U; ++i)
        if (i < hidden ? !near_positive(mid[i], 0x3fbb26a8U) :
                         mid[i] != U49_POISON)
            return -1;
```

gate 与 up 先各自派发并读回，所有有效元素分别要求精确的 1 和 2。
两个窗口的尾部仍须为 poison，矩阵布局错误会在非线性步骤之前失败。
SwiGLU 只消费这两个已验证的设备输出。
mid 的约 1.462117 使用有限正值 512 ULP 门限。
指数符号错误或漏乘 up 会首先在这一关暴露。

`examples/tutorial/tests/units/u49.c` 第 122 至 139 行的连续源码如下。

```c
    if (launch(ring, page, U49_GEMV, down_args, 7U, 1U) ||
        tu_unit_copy(ring, page, U49_DOWN, down,
                     sizeof(down), true))
        return -1;
    for (u32 i = 0; i < 11U; ++i)
        if (i < 7U ? !near_positive(down[i], 0x3fbb26a8U) :
                     down[i] != U49_POISON)
            return -1;
    if (launch(ring, page, U49_RESIDUAL, residual_args, 4U, 1U) ||
        tu_unit_copy(ring, page, U49_OUT, output,
                     sizeof(output), true))
        return -1;
    for (u32 i = 0; i < 11U; ++i)
        if (i < 7U ? !near_positive(output[i], 0x408ec9aaU) :
                     output[i] != U49_POISON)
            return -1;
    return 0;
}
```

down GEMV 把 mid 投影回七个输出，数值应维持约 1.462117。
该输出的四个 guard 也必须保留 poison。
residual 再读取独立 skip 窗口，最终值约为 4.462117。
最终输出和四个尾字逐一检查，任何一步失败都返回 -1。
成功返回只代表当前卡和当前 hidden 形状。

`examples/tutorial/tests/units/u49.c` 第 141 至 188 行的连续源码如下。

```c
int tu_test_unit49(void)
{
    DmaBuffer page = {0};
    static const struct {
        u32 address;
        const u8 *start;
        const u8 *end;
    } kernels[] = {
        {U49_GEMV, tu_gpu_gemv_fp32_start, tu_gpu_gemv_fp32_end},
        {U49_SWIGLU, tu_gpu_swiglu_fp32_start,
         tu_gpu_swiglu_fp32_end},
        {U49_RESIDUAL, tu_gpu_residual_add_start,
         tu_gpu_residual_add_end},
    };
    u32 count = 0, shape = 0;
    int result = -1;

    if (tu_run_user_unit(49U) || dma_alloc_pages(0, &page))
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
            if (one_shape(ring, &page, shape ? 33U : 31U))
                goto done;
    }
    tu_puts("TU U49 CHECK launches=5 gate=1 up=1 swiglu=1 down=1 residual=1 tails=2\n");
    result = 0;
done:
    if (result) {
        tu_puts("TU U49 DIAG card="); tu_print_dec(count);
        tu_puts(" shape="); tu_print_dec(shape);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) ? -1 : result;
}
```

测试入口先运行用户 ELF 并分配 DMA 页。
每张卡建立自己的 ring，三份 GPU blob 均核对长度及对齐后上传。
31 与 33 两种 hidden 形状依序运行，覆盖单 warp 与跨 warp 的尾线程。
全部卡与形状通过才打印 U49 CHECK。
失败诊断输出当前卡与形状，统一 reset 保留原先失败返回值。

## 3. 三个 GPU 程序和指数边界

### 复用的行主序 GEMV

`examples/tutorial/tests/gpu/gemv_fp32.S` 的连续源码如下。

```text
/* Row-major W[K,N], x[K], optional bias[N], y[N]. One lane owns a column. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* W */
    lw      a2, 4(a0)       /* x */
    lw      a3, 8(a0)       /* bias */
    lw      a4, 12(a0)      /* y */
    lw      a5, 16(a0)      /* K */
    lw      a6, 20(a0)      /* N */
    lw      a7, 24(a0)      /* bias enabled */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    slli    t1, t1, 5
    andi    t2, t0, 31
    add     t1, t1, t2
    bgeu    t1, a6, .Ldone
    slli    t2, t1, 2
    add     a1, a1, t2
    add     a4, a4, t2
    slli    a6, a6, 2       /* bytes between consecutive W rows */
    fmv.w.x f1, x0
    beq     a7, x0, .Lloop
    add     a3, a3, t2
    flw     f1, 0(a3)
.Lloop:
    flw     f2, 0(a1)
    flw     f3, 0(a2)
    fmul.s  f4, f2, f3, rne
    fadd.s  f1, f1, f4, rne
    add     a1, a1, a6
    addi    a2, a2, 4
    addi    a5, a5, -1
    bne     a5, x0, .Lloop
    fsw     f1, 0(a4)
.Ldone:
    ebreak
```

入口从参数区读取 W、x、可选 bias、y、K 和 N。
mhartid 换算成输出列索引，越界 lane 立即结束。
有效 lane 按 N×4 字节走到矩阵的下一行。
每个 K 元素依序执行 FP32 乘法和加法。
U49 的三次 GEMV 只更换参数与矩阵窗口。
权重布局若误作 N×K，固定首行样本会产生错误数值。

### SiLU 乘上 up 分支

`examples/tutorial/tests/gpu/swiglu_fp32.S` 的连续源码如下。

```text
/* SiLU(gate) * up; neither GEMV nor residual is hidden in this kernel. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* gate */
    lw      a2, 4(a0)       /* up */
    lw      a3, 8(a0)       /* intermediate */
    lw      a4, 12(a0)      /* length */
    lw      a5, 16(a0)      /* FP32 one bits */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    slli    t1, t1, 5
    andi    t2, t0, 31
    add     t0, t1, t2
    bgeu    t0, a4, .Ldone
    slli    t0, t0, 2
    add     a1, a1, t0
    add     a2, a2, t0
    add     a3, a3, t0
    flw     f1, 0(a1)
    flw     f2, 0(a2)
    fmv.w.x f3, x0
    fsub.s  f3, f3, f1, rne
    .word   ((0x7c << 25) | (3 << 15) | (4 << 7) | 0x53)
    fmv.w.x f5, a5
    fadd.s  f4, f5, f4, rne
    fdiv.s  f1, f1, f4, rne
    fmul.s  f1, f1, f2, rne
    fsw     f1, 0(a3)
.Ldone:
    ebreak
```

程序读 gate、up、mid 和 hidden，并在访存前排除无效 lane。
有效 lane 对 gate 取负后执行私有 VEXP.S。
指数结果与 FP32 one 相加形成分母。
除法后再乘 up，结果写入 mid。
这个顺序决定固定 golden 的舍入。
错传 hidden 会造成有效元素漏写或 guard 被覆盖。

### down 与残差相加

`examples/tutorial/tests/gpu/residual_add.S` 的连续源码如下。

```text
/* Final residual addition, separate from down GEMV. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* down projection */
    lw      a2, 4(a0)       /* residual */
    lw      a3, 8(a0)       /* final output */
    lw      a4, 12(a0)      /* length */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    slli    t1, t1, 5
    andi    t2, t0, 31
    add     t0, t1, t2
    bgeu    t0, a4, .Ldone
    slli    t0, t0, 2
    add     a1, a1, t0
    add     a2, a2, t0
    add     a3, a3, t0
    flw     f1, 0(a1)
    flw     f2, 0(a2)
    fadd.s  f3, f1, f2, rne
    fsw     f3, 0(a3)
.Ldone:
    ebreak
```

residual 独立读取 down 和 skip，写到另一个输出窗口。
它先把 block 和 lane 编成线性索引。
索引达到七时在访存之前结束。
有效 lane 只做一次 RNE FP32 加法。
down 预期约 1.462117，skip 为精确的 3。
输出和四个 guard 的读回能识别少写或越界。

## 4. 累计前驱、译码与用户入口

### GEMV 前驱固定向量

`examples/tutorial/tests/units/u46.c` 的连续源码如下。

```c
#include "tu_test_support.h"

#define U46_CODE 0xb0000U
#define U46_ARGS 0xb1000U
#define U46_W 0xb2000U
#define U46_X 0xb5000U
#define U46_B 0xb6000U
#define U46_Y 0xb7000U
#define U46_MAX_N 65U
#define U46_MAX_K 33U
#define U46_POISON 0xdeadbeefU

extern const u8 tu_gpu_gemv_fp32_start[], tu_gpu_gemv_fp32_end[];

static TuRing rings[TU_CARD_COUNT];
static u32 weights[U46_MAX_K * U46_MAX_N];
static u32 input[U46_MAX_K];
static u32 bias[U46_MAX_N];
static u32 output[U46_MAX_N + 4U];

static int copy_span(TuRing *ring, DmaBuffer *page, u32 addr,
                     void *data, u32 bytes, bool from_vram)
{
    u8 *cursor = data;
    for (u32 at = 0; at < bytes;) {
        u32 part = bytes - at;
        if (part > TU_DMA_PAGE_BYTES)
            part = TU_DMA_PAGE_BYTES;
        if (tu_unit_copy(ring, page, addr + at, cursor + at,
                         part, from_vram) != 0)
            return -1;
        at += part;
    }
    return 0;
}

/* q denotes exact integer quarters; the fixture never needs CPU floating point. */
static u32 quarter_bits(u32 q)
{
    u32 top = 0, mantissa;
    if (!q)
        return 0;
    while ((q >> (top + 1U)) != 0U)
        ++top;
    mantissa = (q << (23U - top)) & 0x7fffffU;
    return ((top + 125U) << 23) | mantissa;
}
```

U46 定义共享 GEMV 的窗口与最大矩阵尺寸。
copy_span 把大型权重 DMA 切成不超过一页的连续片段。
片段复制失败会阻止派发。
quarter_bits 在客体用整数构造精确的 FP32 位型。
这个 helper 只覆盖固定正数四分之一样本。
U49 因而可引用已运行的 GEMV 前驱而无需另一套矩阵程序。

`examples/tutorial/tests/units/u46.c` 的连续源码如下。

```c
static int one_shape(TuRing *ring, DmaBuffer *page, u32 k, u32 n,
                     u32 with_bias, u32 card)
{
    u32 args[7] = {U46_W, U46_X, U46_B, U46_Y, k, n, with_bias};
    u64 seqno;
    for (u32 row = 0; row < k; ++row) {
        input[row] = row % 3U == 0U ? 0x3f800000U :
                     row % 3U == 1U ? 0x40000000U : 0x40400000U;
        for (u32 col = 0; col < n; ++col)
            weights[row * n + col] =
                quarter_bits((col + card) % 5U + 1U);
    }
    for (u32 col = 0; col < n; ++col)
        bias[col] = quarter_bits(2U * (col % 3U));
    for (u32 col = 0; col < n + 4U; ++col)
        output[col] = U46_POISON;
    if (tu_unit_copy(ring, page, U46_ARGS, args, sizeof(args), false) ||
        copy_span(ring, page, U46_W, weights, k * n * 4U, false) ||
        tu_unit_copy(ring, page, U46_X, input, k * 4U, false) ||
        tu_unit_copy(ring, page, U46_B, bias, n * 4U, false) ||
        tu_unit_copy(ring, page, U46_Y, output, (n + 4U) * 4U, false) ||
        tu_dispatch_launch_geometry(ring, U46_CODE, U46_ARGS,
                                    (n + 31U) / 32U, 32U, 0U, &seqno) ||
        tu_ring_wait(ring, seqno) ||
        tu_unit_copy(ring, page, U46_Y, output, (n + 4U) * 4U, true))
        return -1;
    for (u32 col = 0; col < n; ++col) {
        u32 q = with_bias ? 2U * (col % 3U) : 0U;
        for (u32 row = 0; row < k; ++row)
            q += ((col + card) % 5U + 1U) * (row % 3U + 1U);
        if (output[col] != quarter_bits(q)) {
            tu_puts("TU U46 NUMERIC FAIL col="); tu_print_dec(col);
            tu_puts(" actual="); tu_print_hex(output[col]);
            tu_puts(" expected="); tu_print_hex(quarter_bits(q));
            tu_puts("\n");
            return -1;
        }
    }
    for (u32 col = n; col < n + 4U; ++col)
        if (output[col] != U46_POISON)
            return -1;
    return 0;
}
```

one_shape 把 k、n、bias 开关写进七字参数。
矩阵按 row*n+col 填值，输入循环 1、2、3。
输出先填 poison 再连同权重和参数上传。
派发完成后读回 n+4 个字。
oracle 用整数 q 重放乘加和可选偏置。
有效列逐位比较，尾四字必须保持原状。

`examples/tutorial/tests/units/u46.c` 的连续源码如下。

```c
int tu_test_unit46(void)
{
    DmaBuffer page = {0};
    static const u32 shapes[][2] = {{1U, 1U}, {7U, 31U},
                                     {7U, 33U}, {33U, 65U}};
    u32 count = 0;
    int result = -1;
    u64 bytes = tu_gpu_gemv_fp32_end - tu_gpu_gemv_fp32_start;

    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        tu_run_user_unit(46U) || dma_alloc_pages(0, &page))
        goto done;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &rings[card];
        ring->card = &tu_devices[card];
        count = card + 1U;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) ||
            tu_dispatch_upload(ring, U46_CODE,
                               tu_gpu_gemv_fp32_start, (u32)bytes))
            goto done;
        for (u32 shape = 0; shape < sizeof(shapes) / sizeof(shapes[0]);
             ++shape)
            for (u32 enabled = 0; enabled < 2U; ++enabled)
                if (one_shape(ring, &page, shapes[shape][0],
                              shapes[shape][1], enabled, card))
                    goto done;
    }
    tu_puts("TU U46 CHECK gemv=1 shapes=4 bias=2 guards=1\n");
    result = 0;
done:
    if (result) {
        tu_puts("TU U46 DIAG card="); tu_print_dec(count);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) ? -1 : result;
}
```

U46 登记四种形状，包含 7×31 和 7×33。
每种形状分别运行 bias 开启和关闭。
程序 blob 大小不合法时不建立测试结果。
每张卡独立初始化 ring 并上传 GEMV。
全部组合成功才打印 U46 CHECK。
U49 累计镜像会先经过该前驱，但其通过不证明门控公式正确。

### 指数的软件数值边界

`examples/tutorial/reference/device/tu_fp.c` 的连续源码如下。

```c
uint32_t tu_fp_exp_host(uint32_t raw)
{
    float input, output;
    uint32_t bits;
    memcpy(&input, &raw, sizeof(input));
    output = expf(input);
    memcpy(&bits, &output, sizeof(bits));
    return bits;
}
```

tu_fp_exp_host 以 memcpy 把原始位转成 float。
host expf 计算后再复制回 uint32_t 位型。
该函数不在 RV64 客体运行，也不选择 GPU lane。
其误差可能随 host 数学库变化。
固定样本因此只要求有限正值落在 512 ULP 之内。
更广输入范围与异常标志不由这个样本证明。

### 私有指令的合法性与执行

`examples/tutorial/reference/device/tu_simt.c` 中 opcode 0x53 的合法性分支如下。

```c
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
```

funct3 通常为零，阶段 24 的比较指令另允许特定值。
funct7=0x7c 的 VEXP.S 仅在阶段 24 起合法。
该一元指令要求 rs2 为零。
旧阶段或字段错误会在执行前返回 false。
这段是指令白名单，不是整数寄存器依赖分析。
SwiGLU 的 .word 编码依赖这条私有门禁。

`examples/tutorial/reference/device/tu_simt.c` 的 FP 执行分支按已验编码更新当前 lane 状态。

```c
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
                        return false;
                    warp->fp_regs[lane][rd] = value;
                    stats->fp_flags |= flags;
                    writes_integer = false;
                }
```

0x7c 分支从本 lane 的 FP 源寄存器取原始位。
tu_fp_exp_host 的结果写回 FP 目标寄存器。
writes_integer 清零，避免误写通用寄存器。
普通二元 FP 运算则交给 tu_fp_binary 并累计 flags。
指数分支按数值容差验收；`FP_FLAGS` 在此只累计二元 FP 运算的异常。
后续 fadd、fdiv 与 fmul 消费的是同一 lane 的指数结果。

### 用户 ELF 累计身份

`examples/tutorial/tests/user/u49.c` 的连续源码如下。

```c
#include "operators.h"

int main(int slot)
{
    (void)slot;
    return tu_user_yield() == TU_UAPI_OK ? 0 : 1;
}
```

用户程序调用 tu_user_yield 并将状态变为退出码。
它证明 U49 有独立的客体调度门禁。
数值探针位于固定测试入口。
该入口直接派发五段 GPU 程序。
它没有调用后文的 GEMV 参数验证器。
用户任务失败会阻断 U49 CHECK。

## 5. 为什么保留五个可见阶段

一次门控 MLP 在数学上可写成一行表达式，但一行表达式隐藏了三种不同的错误来源。第一类是矩阵布局错误：若 gate/up 权重被误看作 hidden×7，非零的第一行会落到错误的输出列。第二类是中间函数错误：即使 GEMV 都正确，指数的符号、分母中的 1 或 up 分支相乘次序也可能错。第三类是生命周期错误：后段在前段完成前读取、复用错误地址或越过尾部写入，都可能得到看似合理的最终数字。

因此固定客体在每一段完成后读回一次，而不只在最终 residual 之后读回。gate 与 up 用完全精确的 1.0、2.0 位型检查，先排除矩阵布局和 GEMV 的舍入因素。mid 是第一次经过 exp/div 的结果，单独采用有限 512 ULP 门限；down 仍应保留同一值，因为权重只取第一个隐层元素。最后 residual 必须比 down 增加 3，既检验加法，也证明 skip 窗口确被读取。

### 固定数值的手算路径

对每个有效隐层列，输入只有第零个元素等于 1，gate 和 up 的第一行分别写入 1 与 2。于是两个 GEMV 的累加序列分别是 “1×1 加六个零” 与 “1×2 加六个零”，不依赖长链舍入。SiLU(1) 等于 1/(1+exp(-1))，与 up=2 相乘得到约 1.462117。down 的每个输出列只取 mid[0]，再加 skip=3 形成约 4.462117。

固定 golden 在源码中用 FP32 原始位型表示，客体以整数比较，适配当前 RV64 客体构建的 ABI。FMUL、FADD、FDIV、VEXP 在私有 GPU 解释器中执行，结果经 D2H 回传。gate/up 的精确值须逐位相等；exp 影响的值在已定义正数范围内允许最多 512 ULP。若样本扩到负值、NaN 或极端指数，oracle 与容差需按新输入范围重定。

### 尾线程与中间缓冲

hidden=31 时只需要一个 32-lane block，最后一条 lane 必须退出；hidden=33 时需要两个 block，第二个 block 的其余 31 条 lane 必须退出。gate/up/mid 每个缓冲都额外留四字 sentinel，down/out 也各留四字 sentinel。固定客体在读回时逐字检查这些 sentinel，所以错误的 grid 或错误的长度参数不会被最终标量值掩盖。这里没有 CTA 级共享归约：每条 lane 只计算一个输出列或一个逐元素结果，故不需要 barrier。

三个 GEMV 的权重窗口彼此独立，down 的矩阵方向也与 gate/up 相反。参数中的 K、N 是实际元素个数而非字节数；地址计算才把索引左移两位。若把 hidden 错传为 32，31 的 sentinel 会被覆盖；若把 33 错传为 31，第二个 block 的有效元素留着 poison。两种形状恰好把“多写”和“少写”都变成可观察失败。

若某一次 DMA 读回返回错误，后续数值比较不会运行。
这类错误属于数据搬运或等待链，不能归因于指数精度。
若 DMA 成功但有效值错误，前一段的检查位置可缩小出错程序范围。
尾部变化则优先指向长度、grid 或地址计算。

U49 的三个 GPU 程序没有在同一派发中融合。
它们共享的只是参数约定、ring 和已经验证的 GEMV 程序。
独立完成点使中间状态可以被客体观察。
因此客体可在每个完成点读取中间态，分别定位 gate、up 或 down 的错误。

### 共享 GEMV 的调用前置条件

`examples/tutorial/reference/user/operators.c` 的连续源码如下。

```c
#include "operators.h"

static int span_valid(TuOperatorSpan span, TuU32 needed)
{
    return span.address && !(span.address & 3U) &&
           span.bytes >= needed && needed &&
           (TuU64)span.address + span.bytes <= 0x100000000ULL;
}

static int disjoint(TuOperatorSpan first, TuOperatorSpan second)
{
    return (TuU64)first.address + first.bytes <= second.address ||
           (TuU64)second.address + second.bytes <= first.address;
}

TuS64 tu_operator_gemv_validate(const TuGemvShape *shape)
{
    TuU32 weights, vector, result;

    if (!shape || !shape->k || shape->k > 1024U ||
        !shape->n || shape->n > 128U || shape->with_bias > 1U ||
        shape->k * shape->n > 16384U)
        return TU_UAPI_INVALID;
    weights = shape->k * shape->n * 4U;
    vector = shape->k * 4U;
    result = shape->n * 4U;
    if (!span_valid(shape->weight, weights) ||
        !span_valid(shape->input, vector) ||
        !span_valid(shape->output, result) ||
        (shape->with_bias && !span_valid(shape->bias, result)) ||
        !disjoint(shape->weight, shape->input) ||
        !disjoint(shape->weight, shape->output) ||
        !disjoint(shape->input, shape->output))
        return TU_UAPI_INVALID;
    if (shape->with_bias &&
        (!disjoint(shape->weight, shape->bias) ||
         !disjoint(shape->input, shape->bias) ||
         !disjoint(shape->bias, shape->output)))
        return TU_UAPI_INVALID;
    return TU_UAPI_OK;
}
```

span_valid 检查非零地址、四字对齐和字节范围。
shape 上限先约束 k、n 及乘积，再换算各跨度。
disjoint 禁止结果与输入或权重别名。
可选 bias 只在开启时纳入验证。
这个 API 返回参数是否可接受，但不上传 GPU 程序。
U49 固定探针直接构造已知参数并派发，实际上不调用此验证器。

## 6. 失败路径、复现与外部参照

形状 31 会令最后一个 warp 留一个无效列，形状 33 会令第二个 warp 仅有一个有效列。若 tail guard 被覆盖、上游值不对、指数出现非有限值、五次派发任何一环出错或 DMA 等待失败，`one_shape` 返回失败，且 U49 CHECK 不会打印。若某卡失败，诊断行包含卡序与 shape 序；六卡运行要求六份相同而独立的结果。本章 CHECK 的输入范围为固定形状与固定权重，长序列和正式权重由后续章节验收。

在 WSL2 服务器使用 `make -C examples/tutorial UNIT=49 PROFILE=reference DEVICES=1 run`，再用 `DEVICES=6` 重复；最终应看到 `TU U49 CHECK launches=5` 与累计 `markers=50`。本文对 development 剖面只验证构建，其 TODO 完成后的运行结果需要独立验收。U46 至 U48 会先行运行，任何前驱 FAIL 都会阻断本章；验收日志需与当次源码指纹配对。

[Qwen2 的 pinned 建模源码](https://github.com/huggingface/transformers/blob/v4.40.1/src/transformers/models/qwen2/modeling_qwen2.py) 给出 gate/up/down 与 SiLU 组合的参照，[CUTLASS 3.x 设计](https://docs.nvidia.com/cutlass/latest/media/docs/cpp/cutlass_3x_design.html) 说明 GEMM 的线程块与数据流组织。本章按私有 ISA、CTA 容量和驱动接口实现门控公式；[U50](50-model-import.md) 将以固定小资产检验权重从外部文件进入 GEMV 的路径。
