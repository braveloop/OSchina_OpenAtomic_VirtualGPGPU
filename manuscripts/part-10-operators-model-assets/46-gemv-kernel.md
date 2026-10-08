# U46：行优先 FP32 GEMV 与可拒绝的形状边界

[U45 的 Cycle Trace](../part-09-multicard-observability/45-cycle-tracing.md) 已经能解释固定 CTA 的模型周期；U46 开始让私有 RV32 SIMT 做向量矩阵计算。GEMV 把矩阵每一列与输入向量逐项相乘并累加，常见于解码的小批量线性层；本章先解决行优先布局、尾块和数值验算。正文沿客体固定测试、用户形状检查、GPU 汇编、SoftFloat 解释器和构建清单追踪同一批字节。

## 1. 输入、布局与可验算的值

GEMV 把一个长度 K 的向量与 K×N 的矩阵相乘，得到长度 N 的输出。这里的 W 采用行优先布局：第 k 行、第 n 列位于 `W[k*N+n]`，输入 `x[k]` 与可选偏置 `bias[n]` 都是 FP32 原始位型。U46 固定程序选取 K=1、7、33 和 N=1、31、33、65 的组合，跨过 Warp 和 CTA 边界。CPU 端只拼装整数位型并比较结果，不需要 RV64 浮点运行库。

| 名称 | 元素数 | 所有者 | 越界观察 |
|---|---:|---|---|
| W | K×N | 固定测试静态数组，上传到 VRAM | 超短段或地址回绕拒绝 |
| x | K | 固定测试，GPU 只读 | 与其他 Span 别名拒绝 |
| bias | N 或关闭 | 固定测试，GPU 只读 | 关闭时不读取 |
| y | N 加四个 guard | 固定测试，GPU 写前 N 项 | 后四项必须保持 poison |

一个输出线程按 `bias[n] + Σ_k W[k,n]×x[k]` 计算。乘法和加法各自按 RNE 舍入，当前实现逐次执行 MUL/ADD。固定向量都能用整数的四分之一单位精确表示，因此这批结果可以逐位比较。该逐位断言针对这组固定输入；一般 FP32 输入沿用数值容差验收。

### 形状入口与固定布局

`examples/tutorial/tests/units/u46.c` 中这一段直接承担形状入口与固定布局；下面保留当前源码行序，便于与本地文件逐项核对。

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
```

这些常量把代码、参数、权重、输入、偏置与输出放在互不重叠的 VRAM 窗口。静态数组由固定测试拥有，因而每次派发前都能重新写入已知值。分段复制只在 4096 字节 DMA 页边界拆开传输，地址仍按原张量连续增长。若任一段失败，调用者停止派发并由统一清理路径复位设备。

### 确定性四分之一单位 oracle

`examples/tutorial/tests/units/u46.c` 中这一段直接承担确定性四分之一单位 oracle；下面保留当前源码行序，便于与本地文件逐项核对。

```c
        ++top;
    mantissa = (q << (23U - top)) & 0x7fffffU;
    return ((top + 125U) << 23) | mantissa;
}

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
```

这一段把输入限制为可精确表示的整数和四分之一单位，避免 RV64 客体依赖浮点运行库。`quarter_bits` 从整数 q 构造 IEEE 754 单精度位型，检查值不由待测 GPU 反算。输出先写入 poison，之后逐列与独立公式比较。尾部四个字不能被多余线程修改，故能识别 N=33 与 N=65 的越界写。

### 逐卡派发和失败收口

`examples/tutorial/tests/units/u46.c` 中这一段直接承担逐卡派发和失败收口；下面保留当前源码行序，便于与本地文件逐项核对。

```c
            return -1;
    return 0;
}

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

每张卡先初始化自己的 Ring，再上传同一份 RV32 代码。四种形状各跑有偏置和无偏置两次，使单列、Warp 边界与跨 CTA 尾块都被覆盖。成功标记只在所有卡和所有形状完成后打印。异常路径会复位已初始化的卡并释放唯一的 DMA 暂存页。

## 2. RV32 列线程如何走过行优先权重

GPU 程序一开始只拿到参数页的地址，所有数据地址由客体先上传到这页。`mhartid` 的 CTA 位与 lane 位被组合成线性列号，跨出 N 的尾线程在读取矩阵前返回。对有效列，权重指针每轮增加 `N*4`，输入指针每轮增加四字节。两份指针的推进不同，正是行优先布局下常见的索引错误来源。

### 列线程取址

`examples/tutorial/tests/gpu/gemv_fp32.S` 中这一段直接承担列线程取址；下面保留当前源码行序，便于与本地文件逐项核对。

```asm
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

`mhartid` 在这个私有解释器里编码 CTA、Warp 和 lane，代码将它映射为输出列。对行优先 W 而言，固定列跨行的地址步幅是 N×4 字节，因此一个线程在 K 次循环中不需要整数乘法。偏置位决定初始累加值，循环严格执行先 FMUL.S 再 FADD.S 的顺序。越过 N 的线程直接结束，不读权重也不写输出保护区。

## 3. 地址合同与用户拒绝路径

用户侧接口只表达一个形状和四段地址，并不偷偷分配第二套资源。检查顺序从整数范围到跨度长度、再到成对别名，保证后续计算 `K*N*4` 有界。可选 bias 的 Span 只有启用时才需要有效；这让无偏置派发不必制造假地址。用户负例与内核数值探针分别覆盖拒绝和执行两种边界。

### 用户侧形状合同

`examples/tutorial/reference/user/operators.h` 中这一段直接承担用户侧形状合同；下面保留当前源码行序，便于与本地文件逐项核对。

```c
#ifndef RVOS_TUTORIAL_OPERATORS_H
#define RVOS_TUTORIAL_OPERATORS_H

#include "runtime.h"

typedef struct TuOperatorSpan {
    TuU32 address;
    TuU32 bytes;
} TuOperatorSpan;

typedef struct TuGemvShape {
    TuU32 k;
    TuU32 n;
    TuU32 with_bias;
    TuOperatorSpan weight;
    TuOperatorSpan input;
    TuOperatorSpan bias;
    TuOperatorSpan output;
} TuGemvShape;

TuS64 tu_operator_gemv_validate(const TuGemvShape *shape);

#endif
```

Span 同时携带 GPU 地址与已分配字节数，形状不从裸指针反推。`with_bias` 是唯一可选输入，关闭时 bias Span 不参与读写。声明只定义私有参考接口，没有改变公共 UAPI 结构。固定测试与用户程序可以分别检验执行结果和拒绝条件。

### 整数范围与别名检查

`examples/tutorial/reference/user/operators.c` 中这一段直接承担整数范围与别名检查；下面保留当前源码行序，便于与本地文件逐项核对。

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

验证从维度上限开始，先确保 K×N 不会溢出再计算所需字节。每个启用的 Span 必须四字节对齐、足够长且在 32 位地址空间内结束。任意两个实际使用的张量不能重叠，防止循环在写输出时覆盖后续输入。返回 INVALID 时不会创建 BO、复制数据或发布 GPU 命令。

### 用户负例路径

`examples/tutorial/tests/user/u46.c` 中这一段直接承担用户负例路径；下面保留当前源码行序，便于与本地文件逐项核对。

```c
#include "operators.h"

int main(int slot)
{
    TuGemvShape shape = {
        .k = 7U, .n = 33U, .with_bias = 1U,
        .weight = {0x40000U, 7U * 33U * 4U},
        .input = {0x50000U, 7U * 4U},
        .bias = {0x60000U, 33U * 4U},
        .output = {0x70000U, 33U * 4U},
    };

    (void)slot;
    if (tu_user_yield() != TU_UAPI_OK ||
        tu_operator_gemv_validate(&shape) != TU_UAPI_OK)
        return 1;
    shape.output.bytes -= 4U;
    if (tu_operator_gemv_validate(&shape) != TU_UAPI_INVALID)
        return 2;
    shape.output.bytes += 4U;
    shape.output.address = shape.input.address;
    if (tu_operator_gemv_validate(&shape) != TU_UAPI_INVALID)
        return 3;
    shape.output.address = 0x70002U;
    if (tu_operator_gemv_validate(&shape) != TU_UAPI_INVALID)
        return 4;
    shape.output.address = 0x70000U;
    shape.weight.address = 0xffffff00U;
    if (tu_operator_gemv_validate(&shape) != TU_UAPI_INVALID)
        return 5;
    shape.weight.address = 0x40000U;
    shape.k = 0U;
    if (tu_operator_gemv_validate(&shape) != TU_UAPI_INVALID)
        return 6;
    return 0;
}
```

用户程序先通过有效形状，再逐一缩短输出、制造别名、破坏对齐、制造地址回绕和清零 K。每个负例要求精确 INVALID 返回值，以区分入口拒绝和执行期故障。两个 Task 都调用 yield，保留累计调度门禁；同章固定 GPU 派发负责 GEMV 数值运行与读回。

## 4. 复制、资源寿命与失败收口

固定程序通过现有 Ring 和 DMA 页把参数、权重和向量交给私有设备。超过一页的权重分段传输，每段保持原始连续地址。设备完成后执行 D2H，客体把读回数组与 oracle 比较。任一步失败均进入复位与资源释放的汇合点。

### Ring 复制的所有权

`examples/tutorial/tests/units/tu_test_support.c` 中这一段直接承担Ring 复制的所有权；下面保留当前源码行序，便于与本地文件逐项核对。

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

```

`tu_unit_copy` 从客体页把源字节拷到 DMA 暂存页，再通过真实 Copy 路径搬到 VRAM。反向读取时顺序相反，只有 DMA 成功才把暂存页内容交给检查数组。单次请求不能超过 4096 字节，所以 GEMV 的大权重必须由上面的分段帮助函数处理。这条边界同时解释为何短缓冲检查应在派发前完成。

### 失败后的 Ring 复位

`examples/tutorial/tests/units/tu_test_support.c` 中这一段直接承担失败后的 Ring 复位；下面保留当前源码行序，便于与本地文件逐项核对。

```c
int tu_unit_expect_fault(TuRing *ring, u64 seqno, u64 old_completed,
                         u32 error_bits)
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

复位把本次测试可能留下的错误状态和 Ring 接纳窗口收口。只有所有已触及卡都复位成功，暂存页才归还客体分配器。固定测试在 `done` 汇合，因此早期加载失败不会跳过清理。复位失败本身会覆盖计算结果，不能打印成功标记。

### 用户 Runtime 的设备选择

`examples/tutorial/reference/user/runtime.c` 中这一段直接承担用户 Runtime 的设备选择；下面保留当前源码行序，便于与本地文件逐项核对。

```c
#include "runtime.h"

static void tu_runtime_header(TuUapiHeader *header, TuU32 bytes)
{
    header->version = TU_UAPI_VERSION;
    header->size = bytes;
    header->reserved[0] = 0;
    header->reserved[1] = 0;
}

TuS64 tu_runtime_set_device(TuU32 device)
{
    TuPrimaryDevice request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.device = device;
    return tu_gpu_request(TU_UAPI_RUNTIME_SET_DEVICE, &request,
                          sizeof(request));
}

TuS64 tu_runtime_resolve(TuRuntimeResolve *resolved)
{
    TuRuntimeResolve request = {0};
    TuS64 status;

    if (!resolved)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    status = tu_gpu_request(TU_UAPI_RUNTIME_RESOLVE, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        resolved->header.version = request.header.version;
        resolved->header.size = request.header.size;
        resolved->header.reserved[0] = request.header.reserved[0];
        resolved->header.reserved[1] = request.header.reserved[1];
        resolved->device = request.device;
        resolved->reserved = request.reserved;
        resolved->context = request.context;
        resolved->resource_epoch = request.resource_epoch;
    }
    return status;
}

static TuS64 tu_runtime_check(const TuRuntimeBuffer *buffer)
{
```

Runtime 包装公共请求时写入版本、大小和保留字段，调用者不用在每一步重复填头。设备选择只改变当前 Task 的 Primary 解析结果，不会创建 GEMV 专用上下文。U46 新增的形状检查在此层之外，沿用这些既有资源身份规则。用户侧指针与 GPU 地址的含义因此保持分离。

### Runtime BO 创建及复制

`examples/tutorial/reference/user/runtime.c` 中这一段直接承担Runtime BO 创建及复制；下面保留当前源码行序，便于与本地文件逐项核对。

```c
    TuRuntimeResolve resolved;
    TuS64 status;

    if (!buffer || !buffer->bo || !buffer->context ||
        !buffer->resource_epoch)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    return resolved.context == buffer->context &&
           resolved.resource_epoch == buffer->resource_epoch ?
           TU_UAPI_OK : TU_UAPI_STALE;
}

TuS64 tu_runtime_malloc(TuU64 bytes, TuRuntimeBuffer *buffer)
{
    TuRuntimeResolve resolved;
    TuBoCreate request = {0};
    TuS64 status;

    if (!buffer || !bytes)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    request.bytes = bytes;
    status = tu_gpu_request(TU_UAPI_BO_CREATE, &request,
                            sizeof(request));
    if (status != TU_UAPI_OK)
        return status;
    buffer->context = resolved.context;
    buffer->bo = request.handle;
    buffer->resource_epoch = resolved.resource_epoch;
    buffer->bytes = bytes;
    return TU_UAPI_OK;
}

TuS64 tu_runtime_copy(const TuRuntimeBuffer *buffer, TuU64 offset,
                      void *user, TuU64 bytes, TuU32 direction)
{
    TuBoCopy request = {0};
    TuS64 status = tu_runtime_check(buffer);

```

BO 创建将 context、resource epoch 与句柄一并交给缓冲对象保存。复制之前先核对当前 Primary 身份和字节范围，失败不会触及设备。这段现成机制适合未来把已验算的操作数上传到用户 BO。当前固定数值探针则通过内核拥有的 DMA 页与 Ring 完成上传。

### Runtime 释放边界

`examples/tutorial/reference/user/runtime.c` 中这一段直接承担Runtime 释放边界；下面保留当前源码行序，便于与本地文件逐项核对。

```c
    if (status != TU_UAPI_OK)
        return status;
    if (!user || !bytes || offset > buffer->bytes ||
        bytes > buffer->bytes - offset)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = buffer->context;
    request.handle = buffer->bo;
    request.offset = offset;
    request.user_va = (TuU64)(unsigned long)user;
    request.bytes = bytes;
    request.direction = direction;
    return tu_gpu_request(TU_UAPI_BO_COPY, &request, sizeof(request));
}

TuS64 tu_runtime_free(TuRuntimeBuffer *buffer)
{
    TuBoDestroy request = {0};
    TuS64 status = tu_runtime_check(buffer);

    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = buffer->context;
    request.handle = buffer->bo;
    status = tu_gpu_request(TU_UAPI_BO_DESTROY, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        buffer->context = 0;
        buffer->bo = 0;
        buffer->resource_epoch = 0;
        buffer->bytes = 0;
    }
    return status;
}

#if TU_UNIT >= 28
TuS64 tu_runtime_stream_create(TuU64 *stream)
{
    TuRuntimeResolve resolved;
```

释放动作先验证缓冲仍属于当前资源代，然后向 UAPI 请求销毁。成功后句柄字段被清空，避免重复释放时把旧身份当成新对象。这里的资源寿命与 GEMV 算法分开，算法只消费已经存在的地址跨度。若 Task 改选设备，旧资源会按 STALE 处理。

### Runtime 缓冲类型

`examples/tutorial/reference/user/runtime.h` 中这一段直接承担Runtime 缓冲类型；下面保留当前源码行序，便于与本地文件逐项核对。

```c
#ifndef RVOS_TUTORIAL_RUNTIME_H
#define RVOS_TUTORIAL_RUNTIME_H

#include "tu_userlib.h"

typedef struct TuRuntimeBuffer {
    TuU64 context;
    TuU64 bo;
    TuU64 resource_epoch;
    TuU64 bytes;
} TuRuntimeBuffer;

_Static_assert(sizeof(TuRuntimeBuffer) == 32 &&
               _Alignof(TuRuntimeBuffer) == 8,
               "private runtime buffer layout");

TuS64 tu_runtime_set_device(TuU32 device);
TuS64 tu_runtime_resolve(TuRuntimeResolve *resolved);
TuS64 tu_runtime_malloc(TuU64 bytes, TuRuntimeBuffer *buffer);
TuS64 tu_runtime_copy(const TuRuntimeBuffer *buffer, TuU64 offset,
                      void *user, TuU64 bytes, TuU32 direction);
TuS64 tu_runtime_free(TuRuntimeBuffer *buffer);
#if TU_UNIT >= 28
TuS64 tu_runtime_stream_create(TuU64 *stream);
TuS64 tu_runtime_stream_destroy(TuU64 stream);
TuS64 tu_runtime_stream_query(TuU64 stream);
TuS64 tu_runtime_stream_sync(TuU64 stream);
TuS64 tu_runtime_stream_wait_event(TuU64 stream, TuU64 event);
TuS64 tu_runtime_event_create(TuU64 *event);
TuS64 tu_runtime_event_destroy(TuU64 event);
TuS64 tu_runtime_event_record(TuU64 event, TuU64 stream);
TuS64 tu_runtime_event_query(TuU64 event);
TuS64 tu_runtime_event_sync(TuU64 event);
#if TU_UNIT >= 36
TuS64 tu_runtime_graph_begin(TuU64 stream);
TuS64 tu_runtime_graph_end(TuU64 stream, TuU64 *graph);
TuS64 tu_runtime_graph_destroy(TuU64 graph);
TuS64 tu_runtime_graph_instantiate(TuU64 graph, TuU64 *exec);
TuS64 tu_runtime_graph_launch(TuU64 exec, TuU64 stream);
TuS64 tu_runtime_graph_exec_update(TuU64 exec, TuU64 graph);
TuS64 tu_runtime_graph_exec_destroy(TuU64 exec);
#endif
#endif

#endif
```

缓冲对象固定为 32 字节，包含 Context、BO、代际与大小四项。静态断言把布局错误转为编译错误，而不是运行时数据错位。U46 不新增第二套分配器或缓存表。后面的用户操作数导入继续使用同一对象生命周期。

## 5. SoftFloat 与解释器的数值边界

U46 的 RV32F 子集沿用 U08 的 SoftFloat 状态约定；这一章没有增加新的浮点指令。译码先过滤非法指令，执行时逐 lane 更新 FP 寄存器与派发 flags。官方 [RISC-V F 扩展](https://github.com/riscv/riscv-isa-manual/blob/main/src/unpriv/f-st-ext.adoc) 解释了 RNE、FDIV/FSQRT 和异常位的规范语义，本私有解释器只实现章节需要的有限子集。若以后扩展输入到非精确分数，应另设固定误差准则，不能沿用本章逐位断言。

### FP 状态的既有边界

`examples/tutorial/reference/device/tu_fp.c` 中这一段直接承担FP 状态的既有边界；下面保留当前源码行序，便于与本地文件逐项核对。

```c
#include "qemu/osdep.h"
#include "fpu/softfloat.h"
#include "tu_fp.h"
#if TU_STAGE >= 24
#include <math.h>
#endif

static void tu_fp_status_init(float_status *status)
{
    set_float_rounding_mode(float_round_nearest_even, status);
    set_float_detect_tininess(false, status);
    set_flush_inputs_to_zero(false, status);
    set_flush_to_zero(false, status);
    set_default_nan_mode(true, status);
    set_float_default_nan_pattern(0x40, status);
}

static uint32_t tu_fp_riscv_flags(int flags)
{
    return ((flags & float_flag_inexact) ? 1U : 0U) |
           ((flags & float_flag_underflow) ? 2U : 0U) |
           ((flags & float_flag_overflow) ? 4U : 0U) |
           ((flags & float_flag_divbyzero) ? 8U : 0U) |
           ((flags & float_flag_invalid) ? 16U : 0U);
}

bool tu_fp_binary(uint32_t funct7, uint32_t left, uint32_t right,
                  uint32_t *result, uint32_t *riscv_flags)
{
    float_status status = {0};
    float32 value;
    int flags;

    if (!result || !riscv_flags)
        return false;
    tu_fp_status_init(&status);

    switch (funct7) {
    case 0x00U: value = float32_add(make_float32(left),
                                    make_float32(right), &status); break;
    case 0x04U: value = float32_sub(make_float32(left),
                                    make_float32(right), &status); break;
    case 0x08U: value = float32_mul(make_float32(left),
                                    make_float32(right), &status); break;
#if TU_STAGE >= 23
```

解释器每条浮点算术指令建立独立的 SoftFloat 状态，并设定 RNE 舍入。现有 FADD、FSUB、FMUL 在 U46 级别已经可用，GEMV 只用 FMUL 和 FADD。异常位按 RISC-V fflags 的 NV、DZ、OF、UF、NX 位置折算。U47 以后才允许除法与平方根，旧单元不会因新代码改变可接受指令集。

### 后续级别的 FP 门禁

`examples/tutorial/reference/device/tu_fp.c` 中这一段直接承担后续级别的 FP 门禁；下面保留当前源码行序，便于与本地文件逐项核对。

> **示意片段**：说明 GEMV 依赖的 FP 操作按 opcode 分派到 SoftFloat 实现。

```c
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

同一文件里的编译级别守卫限定各阶段进入设备镜像的算术扩展。U48 私有指数走主机 `expf` 软件路径，按本项目的数值容差验收；U46 的 oracle 使用精确的二进制分数，因此可逐位检查。阅读这一段时按所选 `TU_STAGE` 判断实际编入的分支和允许指令。

### RV32F 指令验收

`examples/tutorial/reference/device/tu_simt.c` 中这一段直接承担RV32F 指令验收；下面保留当前源码行序，便于与本地文件逐项核对。

```c
        switch (opcode) {
        case 0x03U: /* LW */
        case 0x23U: /* SW */
            if (funct3 != 2U)
                return false;
            imm = opcode == 0x03U ? tu_sext(ins >> 20, 12U) :
                tu_sext(((ins >> 25) << 5) | ((ins >> 7) & 31U), 12U);
            break;
#if TU_STAGE >= 8
        case 0x07U: /* FLW */
        case 0x27U: /* FSW */
            if (funct3 != 2U)
                return false;
            imm = opcode == 0x07U ? tu_sext(ins >> 20, 12U) :
                tu_sext(((ins >> 25) << 5) | ((ins >> 7) & 31U), 12U);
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

译码器在执行前检查 FLW、FSW 和 OP-FP 的编码，非法组合立即使该派发失败。U46 只用 RNE 的乘加和原始位型搬运，不要求 CPU 侧浮点扩展。`funct7` 列表的级别门禁防止旧程序静默接受 U47、U48 才引入的操作。有效指令仍需通过下一层地址翻译和逐 lane 执行。

### 逐 lane FP 数据流

`examples/tutorial/reference/device/tu_simt.c` 中这一段直接承担逐 lane FP 数据流；下面保留当前源码行序，便于与本地文件逐项核对。

```c
#endif
                tu_write_word(vram, at,
#if TU_STAGE >= 19
                              memory_value[lane]
#else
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
                        return false;
                    warp->fp_regs[lane][rd] = value;
                    stats->fp_flags |= flags;
                    writes_integer = false;
                }
```

每个活跃 lane 有自己的 FP 寄存器，解码后从同 lane 的源寄存器取值。结果位型写回 FP 寄存器，flags 合并到本次派发统计里。`fmv.w.x` 和 `fmv.x.w` 只搬位，不做数值转换。GEMV 的列线程因而互不覆盖寄存器状态，但共享同一已上传权重数组。

## 6. 构建闭包、重现与外部参照

U46 清单继承前面 46 个累计标记并追加自己的单元，构建时由同一源码指纹生成固件和私有设备。服务器上可分别运行 `make -C examples/tutorial UNIT=46 PROFILE=reference DEVICES=1 run` 与 `DEVICES=6 run`；development 只要求按本章源位置补实现并构建，不能把 reference 的结果算作自己的通过。成功时固定测试打印 `TU U46 CHECK gemv=1 shapes=4 bias=2 guards=1`，外层应有 47 个有序标记。记录日志中的 source 指纹、固件哈希和卡数，比较不同结果前先确认它们属于同一镜像。

[CUTLASS 3.x 设计文档](https://docs.nvidia.com/cutlass/latest/media/docs/cpp/cutlass_3x_design.html) 把线程布局和数据布局作为独立而可组合的概念；本章先固定行优先矩阵布局，再把输出列映射到 RV32 SIMT lane。[CUDA 编程指南](https://docs.nvidia.com/cuda/cuda-programming-guide/02-basics/writing-cuda-kernels.html) 提供线程块与全局内存访问的概念参照。本章数值程序在 QEMU 私有解释器中执行，生产 Qwen 则沿正式 Runtime/KMD/设备路径运行；两者分别由自己的门禁验收。

### 清单的源闭包检查

`examples/tutorial/build.py` 中这一段直接承担清单的源闭包检查；下面保留当前源码行序，便于与本地文件逐项核对。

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

构建脚本把每章所需的固定测试、GPU 程序和用户源列为显式输入。若用户 blob 被另一个源悄悄替换，累计映射检查会在编译前停止。U46 的 GEMV 程序以 RV32F 构建，用户验证模块以 RV64 无标准库形式构建。源码哈希进入指纹，使单卡与六卡日志可以回到确切字节。

### 实现状态和累计标记

`examples/tutorial/build.py` 中这一段直接承担实现状态和累计标记；下面保留当前源码行序，便于与本地文件逐项核对。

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

`implemented` 不是只给导航看的标签，它还要求设备级别、卡数、前驱与断言完整。U46 继承 U00–U45 的所有固定测试，再追加自己的 GPU 数值探针和用户拒绝测试。脚本会拒绝缺失前驱用户程序或静默减少 GPU blob 的清单。由此一个 U46 PASS 表示本次新镜像重新通过前面全部累计标记。

### 客体最终入口

`examples/tutorial/support/tu_main.c` 中这一段直接承担客体最终入口；下面保留当前源码行序，便于与本地文件逐项核对。

```c
#if TU_UNIT >= 44
    status = tu_test_unit44();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=44\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=44\n");
#endif
#if TU_UNIT >= 45
    status = tu_test_unit45();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=45\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=45\n");
#endif
#if TU_UNIT >= 46
    status = tu_test_unit46();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=46\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=46\n");
#endif
#if TU_UNIT >= 47
    status = tu_test_unit47();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=47\n");
        return;
```

`os_main` 在前驱返回零后进入下一单元，失败则打印编号并停止成功序列。U46 的固定测试完成 GEMV 数值和边界断言后打印 CHECK。外层 `run.py` 核对全序列和设备 BDF；前驱回归或本章失败都会阻止新的 `TU RUN PASS`。

## 7. 结果判读与下一章输入

一次单卡 PASS 要同时有前驱 U00–U45 的有序标记、U46 的 CHECK 行、客体 `TU UNIT PASS unit=46` 与外层 `TU RUN PASS unit=46`。六卡运行还要求每张卡都经过四组形状和两种 bias 模式。CPU 端精确位型 oracle 独立验证 GPU 结果；[U47](47-normalization-reduction.md) 会沿用数值派发与等待合同，增加跨 lane 的共享归约。
