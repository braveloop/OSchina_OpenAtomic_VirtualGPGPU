# U47：CTA 共享归约与 RMSNorm

[U46](46-gemv-kernel.md) 让一个 lane 沿行优先权重累计一个输出列；U47 要解决输出之间共享的统计量。RMSNorm 需要整条向量的平方均值，单个线程无法独立取得它。固定程序在私有 RV32 设备上使用 CTA 共享内存和屏障归约，再以 FDIV.S、FSQRT.S 完成归一化。正文沿固定输入、GPU 汇编、SoftFloat、SIMT 译码和前驱回归说明这一计算链。

## 1. 为什么需要 CTA 归约

RMSNorm 先计算 `mean(x²)`，再对每个元素应用 `x_i * gamma_i / sqrt(mean(x²)+epsilon)`。一个输出线程可独立完成最后乘法，但均方依赖全向量，因此 U47 让 128 个线程先各自累加部分平方，再通过 CTA 共享内存合并。CTA 是同一线程块，Warp 是其中 32 个 lane 的执行组；本私有设备每 CTA 最多四个 Warp。共享字节只在同一 CTA 生命周期内有效，不能跨派发保存模型状态。

| 参数 | U47 固定值 | 为什么存在 |
|---|---:|---|
| block | 128 线程 | 四个 Warp 覆盖共享树的初始 128 槽 |
| shared | 512 字节 | 128×4 字节，低于既有 4096 字节上限 |
| 长度 | 1、7、31、32、33、65、129、896 | 跨单 lane、Warp 与多轮步长 |
| epsilon | 0 或 3 | 让根号结果分别精确为 1 与 2 |
| gamma | 1、2 交替 | 同时验证广播倒数后的逐元素乘法 |

`length=1` 是屏障参与条件的最小输入：127 个线程无有效数据，但仍必须写零并到达全部屏障。`length=896` 则要求每线程七次局部平方，防止内核只处理第一批 128 项。两个端点之间的长度检验不完整 Warp 尾块和跨 Warp 边界。

### 长度和缓冲的固定边界

`examples/tutorial/tests/units/u47.c` 的以下源码处理长度和缓冲的固定边界，它与前后的参数及失败路径共同组成一次真实派发。

```c
#include "tu_test_support.h"
#include <rvos/mmio.h>

#define U47_CODE 0xb0000U
#define U47_ARGS 0xb1000U
#define U47_X 0xb2000U
#define U47_G 0xb3000U
#define U47_Y 0xb4000U
#define U47_M 0xb5000U
#define U47_MAX 896U
#define U47_POISON 0xdeadbeefU

extern const u8 tu_gpu_rmsnorm_fp32_start[], tu_gpu_rmsnorm_fp32_end[];
static TuRing rings[TU_CARD_COUNT];
static u32 input[U47_MAX], gamma[U47_MAX], output[U47_MAX + 4U];
static u32 middle[4U];

static u32 integer_float_bits(u32 value)
{
    u32 top = 0;
    while ((value >> (top + 1U)) != 0U)
        ++top;
    return ((top + 127U) << 23) |
           ((value << (23U - top)) & 0x7fffffU);
}

static int one_length(TuRing *ring, DmaBuffer *page, u32 length,
                      u32 epsilon)
{
    u32 args[8] = {U47_X, U47_G, U47_Y, U47_M, length,
                   epsilon ? 0x40400000U : 0U,
                   integer_float_bits(length), 0x3f800000U};
    u64 seqno;
    for (u32 i = 0; i < length; ++i) {
        input[i] = 0x3f800000U;
        gamma[i] = (i & 1U) ? 0x40000000U : 0x3f800000U;
    }
    for (u32 i = 0; i < length + 4U; ++i)
        output[i] = U47_POISON;
    for (u32 i = 0; i < 4U; ++i)
        middle[i] = U47_POISON;
    if (tu_unit_copy(ring, page, U47_ARGS, args, sizeof(args), false) ||
```

最大长度 896 对应已固定的 Qwen hidden size，同时覆盖不足一个 Warp 和跨多轮线程步长的情况。输入、gamma、输出与中间量各占独立 VRAM 页，写入前都由客体数组明确赋值。`integer_float_bits` 只构造正整数的 FP32 位型，不让客体编译器生成软浮点辅助调用。`U47_POISON` 为尾部和未写中间槽提供可见证据。

### 归一化输入与派发

`examples/tutorial/tests/units/u47.c` 的以下源码处理归一化输入与派发，它与前后的参数及失败路径共同组成一次真实派发。

```c
        tu_unit_copy(ring, page, U47_X, input, length * 4U, false) ||
        tu_unit_copy(ring, page, U47_G, gamma, length * 4U, false) ||
        tu_unit_copy(ring, page, U47_Y, output,
                     (length + 4U) * 4U, false) ||
        tu_unit_copy(ring, page, U47_M, middle, sizeof(middle), false) ||
        tu_dispatch_launch_geometry(ring, U47_CODE, U47_ARGS,
                                    1U, 128U, 512U, &seqno) ||
        tu_ring_wait(ring, seqno) ||
        tu_unit_copy(ring, page, U47_Y, output,
                     (length + 4U) * 4U, true) ||
        tu_unit_copy(ring, page, U47_M, middle, sizeof(middle), true))
        return -1;
    for (u32 i = 0; i < length; ++i) {
        u32 expected = epsilon ?
            ((i & 1U) ? 0x3f800000U : 0x3f000000U) : gamma[i];
        if (output[i] != expected)
            return -1;
    }
    for (u32 i = length; i < length + 4U; ++i)
        if (output[i] != U47_POISON)
            return -1;
    if (middle[0] != 0x3f800000U ||
        middle[1] != (epsilon ? 0x40000000U : 0x3f800000U) ||
        middle[2] != (epsilon ? 0x3f000000U : 0x3f800000U) ||
        middle[3] != U47_POISON)
        return -1;
    mmio_acquire();
    return *tu_unit_reg(ring, TU_REG_FP_FLAGS) == 0U ? 0 : -1;
}

int tu_test_unit47(void)
{
    DmaBuffer page = {0};
    static const u32 lengths[] = {1U, 7U, 31U, 32U, 33U,
                                  65U, 129U, 896U};
    u32 count = 0, length_index = 0, epsilon = 0;
    int result = -1;
    u64 bytes = tu_gpu_rmsnorm_fp32_end - tu_gpu_rmsnorm_fp32_start;

    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
```

输入统一为 1，gamma 在 1 与 2 间交替，因而平方和应当等于真实长度。epsilon 选择 0 或 3，令根号内分别为 1 或 4，使输出也有精确的二进制位型。启动参数把长度的整数表示与 FP32 表示分开，RV32 不需要整数转浮点指令。512 字节共享内存恰好容纳 128 个 FP32 局部和，未分配共享内存会在首个 STS.W 处触发 Kernel Fault。

### 中间结果与标志位

`examples/tutorial/tests/units/u47.c` 的以下源码处理中间结果与标志位，它与前后的参数及失败路径共同组成一次真实派发。

```c
        tu_run_user_unit(47U) || dma_alloc_pages(0, &page))
        goto done;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &rings[card];
        ring->card = &tu_devices[card];
        count = card + 1U;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) ||
            tu_dispatch_upload(ring, U47_CODE,
                               tu_gpu_rmsnorm_fp32_start, (u32)bytes))
            goto done;
        for (length_index = 0;
             length_index < sizeof(lengths) / sizeof(lengths[0]);
             ++length_index)
            for (epsilon = 0; epsilon < 2U; ++epsilon)
                if (one_length(ring, &page, lengths[length_index],
                               epsilon)) {
                    tu_puts("TU U47 VALUES mid0="); tu_print_hex(middle[0]);
                    tu_puts(" mid1="); tu_print_hex(middle[1]);
                    tu_puts(" mid2="); tu_print_hex(middle[2]);
                    tu_puts(" y0="); tu_print_hex(output[0]);
                    tu_puts(" error=");
                    tu_print_hex(*tu_unit_reg(ring, GPGPU_REG_ERROR_STATUS));
                    tu_puts(" flags=");
                    tu_print_hex(*tu_unit_reg(ring, TU_REG_FP_FLAGS));
                    tu_puts("\n");
                    goto done;
                }
    }
    tu_puts("TU U47 CHECK shared=1 barrier=1 lengths=8 epsilon=2 flags=0\n");
    result = 0;
done:
    if (result) {
        tu_puts("TU U47 DIAG card="); tu_print_dec(count);
        tu_puts(" length-index="); tu_print_dec(length_index);
        tu_puts(" epsilon="); tu_print_dec(epsilon);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) ? -1 : result;
}
```

输出先核对每个有效元素，再核对四个尾 guard。三个中间槽依次保存均方、平方根和倒数，第四槽必须保持 poison。因为所选值的除法和根号结果均可精确表示，派发后的 FP flags 必须为零。失败诊断打印长度索引、epsilon 与设备状态，且只有全部卡通过才打印 CHECK。

## 2. GPU 共享树与尾线程

每个线程先按 `tid+128j` 访问自己的输入，所有局部和写入共享槽后，首个 barrier 才能释放。树的跨度从 64 依次减半，每轮只更新低半部分槽；但高半部分线程也要执行 barrier。对端槽地址与本槽地址分别存入两个整数寄存器，真实机器码明确从对端取值再从本槽取值。最后的均方、根号、倒数写到中间数组，逐元素输出另走一个按 128 递增的循环。

### 每线程平方和

`examples/tutorial/tests/gpu/rmsnorm_fp32.S` 的以下源码处理每线程平方和，它与前后的参数及失败路径共同组成一次真实派发。

```text
/* One 128-thread CTA reduces squared inputs in shared memory. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* x */
    lw      a2, 4(a0)       /* gamma */
    lw      a3, 8(a0)       /* y */
    lw      a4, 12(a0)      /* mean, root, reciprocal */
    lw      a5, 16(a0)      /* length */
    lw      a6, 20(a0)      /* epsilon FP32 bits */
    lw      a7, 24(a0)      /* length FP32 bits */
    csrrs   t0, mhartid, x0
    add     t1, t0, x0
    fmv.w.x f1, x0
.Lsum:
    bgeu    t1, a5, .Lsum_done
    slli    t2, t1, 2
    add     t2, a1, t2
    flw     f2, 0(t2)
    fmul.s  f2, f2, f2, rne
    fadd.s  f1, f1, f2, rne
    addi    t1, t1, 128
    jal     x0, .Lsum
.Lsum_done:
    fmv.x.w t3, f1
    slli    t4, t0, 2
    .word   ((28 << 20) | (29 << 15) | (2 << 12) | 0x2b)
    .word   0x0000002b
    addi    t2, x0, 64
.Lreduce:
    bgeu    t0, t2, .Lskip
    add     t5, t0, t2
    slli    t5, t5, 2
    .word   ((30 << 15) | (1 << 12) | (31 << 7) | 0x2b)
    fmv.w.x f2, t6
    .word   ((29 << 15) | (1 << 12) | (28 << 7) | 0x2b)
    fmv.w.x f1, t3
    fadd.s  f1, f1, f2, rne
```

一个 CTA 固定有 128 个线程，每个线程处理索引 `tid, tid+128, ...`。长度 896 时每线程恰好处理七项，长度 1 时只有 thread 0 读取输入。无数据的线程仍把零写入自己的共享槽，随后与其他线程一同参加屏障。这样尾线程不提前退出，CTA 不会因缺少参与者停在 barrier。

### 七轮共享树归约

`examples/tutorial/tests/gpu/rmsnorm_fp32.S` 的以下源码处理七轮共享树归约，它与前后的参数及失败路径共同组成一次真实派发。

```text
    fmv.x.w t3, f1
    .word   ((28 << 20) | (29 << 15) | (2 << 12) | 0x2b)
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

第一轮跨度 64，之后依次减半至 1；每轮只让低半部分读取高半部分的槽并写回。第一个 LDS.W 必须以 `t5` 的对端地址为基址，第二个才读 `t4` 的本槽地址。每轮 STS.W 后所有 128 个线程到达同一个 barrier，再进入下一跨度。最后每个线程读取共享槽 0 的总平方和，继续计算自己的输出元素。

## 3. 指令与浮点异常

U08 提供 FADD.S、FSUB.S、FMUL.S 与原始位搬运；U47 为 RMSNorm 增加 FDIV.S 和 FSQRT.S。官方 [RISC-V F 扩展](https://github.com/riscv/riscv-isa-manual/blob/main/src/unpriv/f-st-ext.adoc) 给出两条标准指令及五种 flags 的语义，私有设备按当前 SoftFloat 约定接入。本章使用显式 RNE 和现有 FP_FLAGS 观察口，`TU_STAGE` 让旧级别继续拒绝新编码。

### SoftFloat 设置与算术分派

`examples/tutorial/reference/device/tu_fp.c` 的以下源码处理SoftFloat 设置与算术分派，它与前后的参数及失败路径共同组成一次真实派发。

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
```

设备端对每条 FP 指令独立设置 RNE、tininess 和 NaN 处理状态，防止上一条指令残留 flags。U47 仅新增标准 RV32F 的 FDIV.S 与 FSQRT.S，实际运算仍由 QEMU SoftFloat 执行。累积 flags 按 RISC-V 的五个位映射到 MMIO 统计。旧设备级别的编译分支看不到两个新 case。

### 比较和主机指数的后继边界

`examples/tutorial/reference/device/tu_fp.c` 的以下源码处理比较和主机指数的后继边界，它与前后的参数及失败路径共同组成一次真实派发。

> **示意片段**：说明 RMSNorm 后续 Attention 所需比较与 VEXP 扩展点。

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

这段后半部分还有 U48 才需要的 FLT.S 与私有 VEXP.S，不能把它们算成 U47 能力。VEXP.S 调用主机 `expf`，所以其数值语义不同于本章的 SoftFloat 除法和平方根。U47 的测试固定要求 flags 为零，若换成一般输入，NX 等状态就可能被合法设置。分层编译使老章节的编码拒绝行为保持可复现。

### 译码阶段的级别守卫

`examples/tutorial/reference/device/tu_simt.c` 的以下源码处理译码阶段的级别守卫，它与前后的参数及失败路径共同组成一次真实派发。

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

OP-FP 先检查 funct3 舍入字段，再检查 funct7 属于当前级别允许的集合。FSQRT.S 还要求 rs2 为零，带错误操作数字段的位型不能被当成近似的有效指令。FDIV.S 与 FSQRT.S 只在 `TU_STAGE >= 23` 可达，U08 的旧镜像会拒绝它们。合法译码之后，显存访问仍需通过同一地址翻译与权限检查。

### 逐 lane 写回和 flags

`examples/tutorial/reference/device/tu_simt.c` 的以下源码处理逐 lane 写回和 flags，它与前后的参数及失败路径共同组成一次真实派发。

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

解释器按当前活跃 lane 的 FP 寄存器读源数值，再把 SoftFloat 的结果位型写回该 lane。所有 lane 的异常位按或合并进一次派发统计，而不是覆盖先前位。U47 的 `fdiv.s` 与 `fsqrt.s` 沿既有 `tu_fp_binary` 路径，所以没有新建第二套 FP 状态机。若算术 helper 拒绝编码，派发会失败且不会生成正常完成 Fence。

## 4. 屏障容量与前驱回归

共享内存由一次 CTA 派发持有，BAR 使参与者在本代屏障位置交换已写入的值。U06 定义 STS.W、LDS.W 和 BAR 的私有 custom-1 子集，U47 用它表达树归约。固定测试同时运行 U08 的 FP 断言与 U06 的屏障断言，再检查 RMSNorm 数值；任一前驱失败都会停止 U47 成功标记。

### CTA 初始化和槽范围

`examples/tutorial/reference/device/tu_cta.c` 的以下源码处理CTA 初始化和槽范围，它与前后的参数及失败路径共同组成一次真实派发。

```c
#include "qemu/osdep.h"
#include "tu_cta.h"

void tu_cta_init(TuCta *cta, uint32_t shared_size, uint32_t warp_count)
{
    memset(cta, 0, sizeof(*cta));
    cta->shared_size = shared_size;
    cta->warp_count = warp_count;
}

static bool tu_cta_word_valid(const TuCta *cta, uint32_t at)
{
    return !(at & 3U) && cta->shared_size >= 4U &&
           at <= cta->shared_size - 4U;
}

bool tu_cta_load(const TuCta *cta, uint32_t at, uint32_t *value)
{
    if (!tu_cta_word_valid(cta, at))
        return false;
    *value = (uint32_t)cta->shared[at] |
             ((uint32_t)cta->shared[at + 1U] << 8) |
             ((uint32_t)cta->shared[at + 2U] << 16) |
             ((uint32_t)cta->shared[at + 3U] << 24);
    return true;
}

bool tu_cta_store(TuCta *cta, uint32_t at, uint32_t value)
{
    if (!tu_cta_word_valid(cta, at))
        return false;
    cta->shared[at] = (uint8_t)value;
    cta->shared[at + 1U] = (uint8_t)(value >> 8);
    cta->shared[at + 2U] = (uint8_t)(value >> 16);
    cta->shared[at + 3U] = (uint8_t)(value >> 24);
    return true;
}

bool tu_cta_arrive(TuCta *cta, uint32_t pc, uint32_t warp,
                   uint32_t issue_mask)
{
    if (warp >= cta->warp_count || !issue_mask ||
        (cta->arrived[warp] & issue_mask))
        return false;
    if (cta->barrier_active && cta->barrier_pc != pc)
```

CTA 在派发开始时清空共享字节并记录本次请求的容量与 Warp 数。LDS.W、STS.W 都要求四字节对齐并位于容量之内，U47 使用的 512 字节足够覆盖 128 个槽。barrier 用 PC 与代际记住所有 Warp 的 lane 到达位图。当前代际未凑齐全员时，任何线程都不能把下一轮读写当作已同步。

### 屏障完成条件

`examples/tutorial/reference/device/tu_cta.c` 的以下源码处理屏障完成条件，它与前后的参数及失败路径共同组成一次真实派发。

> **示意片段**：说明 CTA 屏障仅在全部参与 Warp 到达后释放等待者。

```c
        return false;
    if (!cta->barrier_active) {
        cta->barrier_active = true;
        cta->barrier_pc = pc;
    }
    cta->arrived[warp] |= issue_mask;
    return true;
}

bool tu_cta_release_if_complete(TuCta *cta)
{
    for (uint32_t warp = 0; warp < cta->warp_count; ++warp) {
        if (cta->arrived[warp] != UINT32_MAX)
            return false;
    }
    for (uint32_t warp = 0; warp < cta->warp_count; ++warp)
        cta->arrived[warp] = 0;
    cta->barrier_active = false;
    cta->generation++;
    return true;
}

bool tu_cta_has_waiters(const TuCta *cta)
{
    for (uint32_t warp = 0; warp < cta->warp_count; ++warp) {
        if (cta->arrived[warp])
            return true;
    }
    return false;
}

```

每个 Warp 必须贡献完整的 32 位到达掩码，四个 Warp 才能共同释放这一代。释放会清空到达位图并推进 generation，允许下一轮在新的 PC 汇合。若内核在结束时仍有等待者，解释器返回失败，不会伪造数值成功。U47 的所有尾线程先写零再进屏障，正是满足这个完整到达条件。

### 旧 FP 测试的独立 oracle

`examples/tutorial/tests/units/u08.c` 的以下源码处理旧 FP 测试的独立 oracle，它与前后的参数及失败路径共同组成一次真实派发。

```c
#include "tu_test_support.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_fp_arith_start[], tu_gpu_fp_arith_end[];
extern const u8 tu_gpu_fp_probe_start[], tu_gpu_fp_probe_end[];

#define TU_U08_ARITH_CODE  0xb0000U
#define TU_U08_PROBE_CODE  0xb1000U
#define TU_U08_ARGS        0xb2000U
#define TU_U08_INPUT_A     0xb3000U
#define TU_U08_INPUT_B     0xb4000U
#define TU_U08_ADD_OUT     0xb5000U
#define TU_U08_SUB_OUT     0xb6000U
#define TU_U08_MUL_OUT     0xb7000U
#define TU_U08_RAW_OUT     0xb8000U
#define TU_U08_INT_OUT     0xb9000U
#define TU_U08_BAD_CODE    0xba000U
#define TU_U08_MAX_THREADS 128U

/* All four pairs are binary-exact: host-side checking needs only raw u32. */
static const u32 tu_u08_normal[][4] = {
    {0x3fc00000U, 0x40700000U, 0xbf400000U, 0x40580000U},
    {0x40000000U, 0x40880000U, 0xbe800000U, 0x40900000U},
    {0x40200000U, 0x40980000U, 0x3e800000U, 0x40b40000U},
    {0x40400000U, 0x40a80000U, 0x3f400000U, 0x40d80000U},
};

typedef struct {
    u32 a, b, result, flags, multiply;
} TuFpCase;

static const TuFpCase tu_u08_cases[] = {
    {0x3f800000U, 0x33800000U, 0x3f800000U, 1U, 0U},
    {0x00800000U, 0x3f000000U, 0x00400000U, 0U, 1U},
    {0x00000001U, 0x3f000000U, 0x00000000U, 3U, 1U},
    {0x7f7fffffU, 0x40000000U, 0x7f800000U, 5U, 1U},
    {0x7f800000U, 0xff800000U, 0x7fc00000U, 16U, 0U},
    {0x7f800001U, 0x3f800000U, 0x7fc00000U, 16U, 0U},
    {0x7fc12345U, 0x3f800000U, 0x7fc00000U, 0U, 0U},
    {0x80000000U, 0x40000000U, 0x80000000U, 0U, 1U},
};

static TuRing tu_u08_rings[TU_CARD_COUNT];

```

U08 的原始位型用例是前驱 FP 语义的独立证据，不由 U47 新 kernel 生成预期值。它覆盖舍入、次正规、溢出和 NaN 等 U47 精确向量未覆盖的区域。扩展 `tu_fp_binary` 后复跑 U08 可以识别旧三条算术指令的意外变化。保留这组断言比只看 U47 的零 flags 更能说明回归范围。

### flags 和加载计数检查

`examples/tutorial/tests/units/u08.c` 的以下源码处理flags 和加载计数检查，它与前后的参数及失败路径共同组成一次真实派发。

```c
static void tu_u08_diag(const char *what, u32 card, u32 block,
                        u32 round, u32 lane, u32 expected, u32 actual)
{
    tu_puts("TU U08 DIAG ");
    tu_puts(what);
    tu_puts(" card=");
    tu_print_dec(card);
    tu_puts(" block=");
    tu_print_dec(block);
    tu_puts(" round=");
    tu_print_dec(round);
    tu_puts(" lane=");
    tu_print_dec(lane);
    tu_puts(" expected=");
    tu_print_hex(expected);
    tu_puts(" actual=");
    tu_print_hex(actual);
    tu_puts("\n");
}

static int tu_u08_check_regs(TuRing *ring, u32 flags, u32 loads,
                             u32 card, u32 block, u32 round)
{
    u32 actual_flags, actual_loads;

    mmio_acquire();
    actual_flags = *tu_unit_reg(ring, TU_REG_FP_FLAGS);
    actual_loads = *tu_unit_reg(ring, TU_REG_LOAD_COMPLETIONS);
    if (actual_flags == flags && actual_loads == loads &&
        !(actual_flags & 8U))
        return 0;
    tu_u08_diag("flags", card, block, round, 0U, flags,
                actual_flags);
    tu_u08_diag("integer-loads", card, block, round, 0U, loads,
                actual_loads);
    return -1;
}

static int tu_u08_arithmetic(TuRing *ring, DmaBuffer *page, u32 card,
                             u32 block, u32 round)
{
    u32 args[5] = {TU_U08_INPUT_A, TU_U08_INPUT_B, TU_U08_ADD_OUT,
                   TU_U08_SUB_OUT, TU_U08_MUL_OUT};
    u32 a[TU_U08_MAX_THREADS], b[TU_U08_MAX_THREADS];
```

U08 同时检查 MMIO flags 与整数加载完成数，因为 FP 增量不能破坏既有记分牌统计。状态读取前使用 MMIO acquire 保证观察顺序。新的除法和根号只改变新级别允许的指令，不应改变 U08 数据路径。若这组门禁失败，先比较源码指纹与原始位型，而不是调宽 U47 的数值期望。

### U08 原始测试输入

`examples/tutorial/tests/units/u08.c` 的以下源码处理U08 原始测试输入，它与前后的参数及失败路径共同组成一次真实派发。

```c
    u32 add[TU_U08_MAX_THREADS], sub[TU_U08_MAX_THREADS];
    u32 mul[TU_U08_MAX_THREADS];
    u64 seqno;

    for (u32 lane = 0; lane < block; ++lane) {
        u32 row = (card + round + lane) & 3U;

        a[lane] = tu_u08_normal[row][0];
        b[lane] = 0x40100000U;
        add[lane] = sub[lane] = mul[lane] = 0xdeadbeefU;
    }
    if (tu_unit_copy(ring, page, TU_U08_ARGS, args,
                     sizeof(args), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_INPUT_A, a,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_INPUT_B, b,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_ADD_OUT, add,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_SUB_OUT, sub,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_MUL_OUT, mul,
                     block * sizeof(u32), false) != 0 ||
        tu_dispatch_launch_geometry(ring, TU_U08_ARITH_CODE,
                                    TU_U08_ARGS, 1U, block, 0U,
                                    &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0 ||
        tu_u08_check_regs(ring, 0U, 5U * block,
                          card, block, round) != 0 ||
        tu_unit_copy(ring, page, TU_U08_ADD_OUT, add,
                     block * sizeof(u32), true) != 0 ||
        tu_unit_copy(ring, page, TU_U08_SUB_OUT, sub,
                     block * sizeof(u32), true) != 0 ||
        tu_unit_copy(ring, page, TU_U08_MUL_OUT, mul,
                     block * sizeof(u32), true) != 0)
        return -1;
    for (u32 lane = 0; lane < block; ++lane) {
        u32 row = (card + round + lane) & 3U;
        const u32 *expected = tu_u08_normal[row];

        if (add[lane] != expected[1] || sub[lane] != expected[2] ||
            mul[lane] != expected[3]) {
            tu_u08_diag("add", card, block, round, lane,
                        expected[1], add[lane]);
```

这个片段把 GPU 运算所需的输入、输出和参数分别上传。数组中的固定值会逐 lane 检查，既不依赖主机数学库也不从被测输出反推。U47 在同一累计镜像里先执行 U08，因而实际运行的 U47 PASS 已经包含这些旧输入。对旧级别的明确拒绝还应通过编译级别和非法编码负例验证。

### 共享内存原有合同

`examples/tutorial/tests/units/u06.c` 的以下源码处理共享内存原有合同，它与前后的参数及失败路径共同组成一次真实派发。

```c
#include "tu_test_support.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_shared_barrier_start[], tu_gpu_shared_barrier_end[];
extern const u8 tu_gpu_barrier_probe_start[], tu_gpu_barrier_probe_end[];

#define TU_U06_SHARED_CODE 0x90000U
#define TU_U06_SHARED_ARGS 0x91000U
#define TU_U06_INPUT       0x92000U
#define TU_U06_OUTPUT      0x93000U
#define TU_U06_PROBE_CODE  0x94000U
#define TU_U06_PROBE_ARGS  0x95000U
#define TU_U06_PROBE_OUT   0x96000U
#define TU_U06_BAD_CODE    0x97000U
#define TU_U06_MAX_THREADS 128U

static TuRing tu_u06_rings[TU_CARD_COUNT];

static void tu_u06_diag(u32 card, u32 block, u32 round, u32 item,
                        u32 expected, u32 actual)
{
    tu_puts("TU U06 DIAG card=");
    tu_print_dec(card);
    tu_puts(" block=");
    tu_print_dec(block);
    tu_puts(" round=");
    tu_print_dec(round);
    tu_puts(" item=");
    tu_print_dec(item);
    tu_puts(" expected=");
    tu_print_hex(expected);
    tu_puts(" actual=");
    tu_print_hex(actual);
    tu_puts("\n");
}

static int tu_u06_shared(TuRing *ring, DmaBuffer *page, u32 card,
                         u32 block, u32 round)
{
    u32 args[3] = {TU_U06_INPUT, TU_U06_OUTPUT, block / 32U};
    u32 input[TU_U06_MAX_THREADS], output[TU_U06_MAX_THREADS];
    u32 warps = block / 32U;
    u64 seqno;

    for (u32 tid = 0; tid < block; ++tid) {
```

U06 的固定测试先定义了 CTA 容量、Warp 数与共享数据的参数解释。U47 没有改掉该合同，只在现有 4096 字节上限内请求 512 字节。多 Warp 程序早已验证同一 CTA 的 LDS.W、STS.W 与 barrier 语义。把这些先前记录放在一条累计链中可识别归约新增代码是否破坏共享机制。

### 原有 barrier 测试

`examples/tutorial/tests/units/u06.c` 的以下源码处理原有 barrier 测试，它与前后的参数及失败路径共同组成一次真实派发。

```c
        input[tid] = card * 10000U + round * 317U +
                     (tid / 32U) * 97U + (tid & 31U) * 3U;
        output[tid] = 0xdeadbeefU;
    }
    if (tu_unit_copy(ring, page, TU_U06_SHARED_ARGS, args,
                     sizeof(args), false) != 0 ||
        tu_unit_copy(ring, page, TU_U06_INPUT, input,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U06_OUTPUT, output,
                     block * sizeof(u32), false) != 0 ||
        tu_dispatch_launch_geometry(ring, TU_U06_SHARED_CODE,
                     TU_U06_SHARED_ARGS, 1U, block,
                     2U * block * sizeof(u32), &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0 ||
        tu_unit_copy(ring, page, TU_U06_OUTPUT, output,
                     block * sizeof(u32), true) != 0)
        return -1;
    for (u32 tid = 0; tid < block; ++tid) {
        u32 warp = tid / 32U, lane = tid & 31U;
        u32 next = (warp + 1U) % warps;
        u32 expected = input[next * 32U + lane] + input[tid];

        if (output[tid] != expected) {
            tu_u06_diag(card, block, round, tid, expected, output[tid]);
            return -1;
        }
    }
    return 0;
}

static int tu_u06_probe(TuRing *ring, DmaBuffer *page, u32 card,
                        u32 block, u32 round)
{
    u32 bias = card * 1000U + round * 71U + block;
    u32 args[3] = {TU_U06_PROBE_OUT, bias, block / 32U};
    u32 output[TU_U06_MAX_THREADS];
    u32 warps = block / 32U;
    u64 seqno;

    for (u32 tid = 0; tid < block; ++tid)
        output[tid] = 0xdeadbeefU;
    if (tu_unit_copy(ring, page, TU_U06_PROBE_ARGS, args,
                     sizeof(args), false) != 0 ||
        tu_unit_copy(ring, page, TU_U06_PROBE_OUT, output,
                     block * sizeof(u32), false) != 0 ||
```

U06 测试将不同 Warp 的数据互换并检查多代屏障后的结果，U47 则以树归约使用同一共享机制。两组输入和形状不同，累计镜像重新运行前驱以覆盖交换与归约。U47 首轮故障定位到 launch geometry 漏申领共享字节，修正后又通过逐槽取址诊断定位两个 LDS.W 的基址混用。

## 5. 上传、错误与可复现结果

客体 CPU 用原始 FP32 位型准备输入，Ring 经 DMA 把数组复制到 GPU 可见地址。任何上传、派发、等待、回读或位型检查失败都会走统一复位路径，不会留下伪成功结果。服务器上运行 `make -C examples/tutorial UNIT=47 PROFILE=reference DEVICES=1 run` 与 `DEVICES=6 run`，应分别看到 48 个累计 PASS 标记；development 只做构建或继续补 TODO。还应单独复跑 U08 单卡与六卡，核对 FP 扩展前后的旧数值与 flags。

[CUDA 编程指南的共享内存与同步章节](https://docs.nvidia.com/cuda/cuda-programming-guide/02-basics/intro-to-cuda-cpp.html) 提供 CTA 内参与者同步的概念参照。本章在私有 RV32 设备中规定所有参与 lane 到达同一屏障后，才允许归约下一层读取共享值。数值运行验证屏障次序与结果；周期模型和实际运行耗时分别由 U45 的配置与主机时钟口径解释。

### 固定 DMA 页路径

`examples/tutorial/tests/units/tu_test_support.c` 的以下源码处理固定 DMA 页路径，它与前后的参数及失败路径共同组成一次真实派发。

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

从 GPU 读回的中间值先进入客体 DMA 暂存页，之后才复制到检查数组。这个帮助函数拒绝零长度和超过一页的传输，避免静态数组尺寸被误当成 DMA 许可。U47 的最大向量 896×4 字节仍小于单页，所以不需要 U46 的分段上传。复制失败直接阻止后续位型比较。

### 异常时的复位

`examples/tutorial/tests/units/tu_test_support.c` 的以下源码处理异常时的复位，它与前后的参数及失败路径共同组成一次真实派发。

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

归约期间若出现非法指令、共享越界或数值断言失败，测试统一复位已启动的卡。只有所有复位都成功，DMA 页才会被释放。这个汇合点让后续累计单元不会继承故障 Ring 状态。数值失败与清理失败分别保持非零，外层不会打印 RUN PASS。

### RV32F blob 的构建选择

`examples/tutorial/build.py` 的以下源码处理RV32F blob 的构建选择，它与前后的参数及失败路径共同组成一次真实派发。

> **示意片段**：说明构建器按源文件选择 RV32F blob 并纳入当前单元。

```python
    sbi_output = boot / "opensbi"
    command("make", "-C", RSCVOS / "opensbi-1.2", f"O={sbi_output}",
            f"CROSS_COMPILE={CROSS}", "PLATFORM=rscvos", "-j", jobs())
    sbi = sbi_output / "platform/rscvos/firmware/fw_jump.bin"
    dtb = boot / "rscvos_sbi.dtb"
    command("dtc", "-I", "dts", "-O", "dtb", "-o", dtb,
            RSCVOS / "dts/rscvos_sbi.dts")
    return low / "fw.bin", dtb, sbi, trusted / "fw.bin"


def build_gpu_blobs(stage, work):
    artifacts = []
    objects = []
    for item in stage.get("gpu_tests", []):
        source = HERE / item
        name = source.stem
        directory = work / "gpu-kernels"
        directory.mkdir(parents=True, exist_ok=True)
        elf = directory / f"{name}.elf"
        binary = directory / f"{name}.bin"
        wrapper = directory / f"{name}-embed.S"
        embedded = directory / f"{name}-embed.o"
        march = ("rv32if_zicsr" if item in stage.get("gpu_fp_tests", [])
                 else "rv32i_zicsr")
        gpu_flags = ["-nostdlib", f"-march={march}", "-mabi=ilp32",
                     "-Wl,--build-id=none", "-Wl,-Ttext=0", "-Wl,-e,_start"]
        link_command = [CROSS + "gcc", *gpu_flags, source, "-o", elf]
        command(*link_command)
        if elf.read_bytes()[:6] != b"\x7fELF\x01\x01":
            raise SystemExit(f"GPU program is not little-endian ELF32: {elf}")
        copy_command = [CROSS + "objcopy", "-O", "binary", "-j", ".text",
                        elf, binary]
        command(*copy_command)
        if not binary.stat().st_size:
            raise SystemExit(f"empty RV32 GPU program: {source}")
        symbol = f"tu_gpu_{name}"
        wrapper.write_text(
            f'.section .rodata.tu_gpu,"a",@progbits\n.balign 4\n'
            f'.global {symbol}_start\n{symbol}_start:\n'
            f'.incbin "{binary}"\n'
            f'.global {symbol}_end\n{symbol}_end:\n')
```

构建器按 `gpu_fp_tests` 对名单中的汇编选择 RV32IF，其他 GPU 程序仍用 RV32I。它从 `.text` 导出真实机器码，再嵌入 RV64 固件的只读段。`rmsnorm_fp32.S` 因此是另一个有独立源哈希的设备程序，而不是 host-side 伪计算。若汇编器拒绝一条标准指令，构建会在客体运行前失败。

### 累计入口及结果

`examples/tutorial/support/tu_main.c` 的以下源码处理累计入口及结果，它与前后的参数及失败路径共同组成一次真实派发。

```c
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
```

入口顺序先检查 U45、U46，再执行 U47，任一前驱失败都会停止标记序列。固定程序要求八种长度、两组 epsilon 和零 flags 全过才打印 CHECK。外层进一步核对 48 个有序标记和请求卡数；development 的 TODO 完成后须以自己的镜像取得同样结果。

## 6. 边界与下一步

U47 的固定向量选用精确可表示的结果，因此成功时 flags=0 是强断言。一般 RMSNorm 输入的除法和平方根可能设置 NX，需要按相应数值误差与异常约定制定 oracle。本章的单 CTA 归约为 [U48](48-attention-kv-cache.md) 的短序列 softmax 提供除法语义；U48 还要增加比较和私有指数操作。
