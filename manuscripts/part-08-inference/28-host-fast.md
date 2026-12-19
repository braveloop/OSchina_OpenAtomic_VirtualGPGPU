# 第28章　Host Fast、AVX2 与批量提交

一轮完整解码要执行 219 个算子。把它们逐条交给内核，应用和驱动要反复提交、等待。即使把提交次数降下来，矩阵乘法仍要花时间。工程分别用批量提交减少前一项开销，用宿主 CPU 的向量指令加快后一项计算。

## 1. 怎样把 219 个算子交给驱动

### 1.1 应用选择提交方式

`forward` 可以走两条路径。逐算子模式循环调用 `tgpuLaunchKernel`，每累计 96 项主动同步一次，避免占满深度 128 的软件队列。批量模式把一整组算子作为一项 Stream 工作交给 `tgpuLaunchFastBatchAsync`。

[`qwen.c`](../../tests/linux/qwen.c) · 第 146–158 行

```c
if (!unbatched) {
    TRY(tgpuLaunchFastBatchAsync(s->ctx, NULL, s->mem, s->ops, count));
} else {
    for (unsigned j = 0; j < count; j++) {
        const struct tgpu_fast_op *op = s->ops + j;
        uint32_t grid[] = {op->blocks, 1, 1}, block[] = {32, 1, 1};
        /* The software FIFO holds 128 submissions. */
        if (j && !(j % 96))
            TRY(tgpuStreamSynchronize(s->ctx, NULL));
        TRY(tgpuLaunchKernel(s->ctx, NULL, op->kernel_id, s->mem, op->arg_offset,
                             grid, block, GPGPU_FAST_KERNEL_MAGIC | op->selector));
    }
}
```

列表最多 256 项。每项给出程序编号、Host Fast 算子编号、线程块数和参数偏移。Runtime 入队前复制这张列表，因此调用方可以复用原列表。参数 BO 和算子实际读写的数据仍要保留到工作结束。

### 1.2 驱动为什么要先检查完全部 219 项

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 216–237 行

```c
ops = memdup_user(u64_to_user_ptr(r->ptr), r->size * sizeof(*ops));
if (IS_ERR(ops))
    return PTR_ERR(ops);
/* Preflight every entry, even those destined for later IBs. A malformed
 * tail must never allow a valid prefix to reach the device. */
for (i = 0; i < r->size; i++) {
    struct tgpu_request launch = {
        .kernel_id = ops[i].kernel_id,
        .offset = ops[i].arg_offset,
        .shared_bytes = GPGPU_FAST_KERNEL_MAGIC | ops[i].selector,
        .grid = { ops[i].blocks, 1, 1 }, .block = { 32, 1, 1 },
    };

    if ((ops[i].selector & GPGPU_FAST_KERNEL_MASK) ||
        tgpu_dispatch(c, bo, &launch, &d->batch[i])) {
        ret = -EINVAL;
        break;
    }
}
kfree(ops);
if (ret)
    return ret;
```

内核复制用户列表，逐项重建命令，核对算子组合、网格、参数范围和权限。最后一项也通过后，才执行 `dma_wmb`，让设备能够读取准备好的命令。

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 239–252 行

```c
    dma_wmb();
    for (i = 0; i < r->size; i += GPGPU_IB_MAX_COMMANDS) {
        GPGPUCommand outer = {
            .opcode = GPGPU_CMD_INDIRECT,
            .kernel_addr = d->batch_dma + i * sizeof(*d->batch),
            .grid_dim = { min_t(u32, r->size - i, GPGPU_IB_MAX_COMMANDS) },
        };

        ret = tgpu_issue(c, r, &outer, GPGPU_ENGINE_COMPUTE);
        if (ret)
            break;
    }
    return ret;
}
```

IB 是间接缓冲区。驱动在里面连续存放命令，环槽中的 `INDIRECT` 只需提供 DMA 地址和数量。每组最多 64 条，所以整批按 64、64、64、27 送入四个环槽。每组有自己的完成序号。

如果第 65 项在预检时就发现参数错位，第一组也不会发出。如果第二组已经开始执行才发现无效 GPU 地址，驱动会停止后续提交，第一组已经写出的数据仍然存在。这两个场景的恢复办法不同。

## 2. Host Fast 为什么不用逐条解释 RV32 指令

设备根据 `GPGPU_FAST_KERNEL_MAGIC` 识别这类计算，按算子编号调用 [QEMU 内的 C 实现](../../qemu-10.2.50/hw/gpgpu/gpgpu_fast.c)。它沿用设备的命令、地址检查和完成通知。进入矩阵向量乘法后，`fast_host_has_avx2` 检查宿主能力，支持时可以使用 AVX2 路径，否则使用标量计算。

### 2.1 宿主怎样决定走哪段代码

同一个程序换到另一台机器，可能依然打印 `fast=9395`，耗时却完全不同。先跟一遍 [fast_gemm_columns()](../../qemu-10.2.50/hw/gpgpu/gpgpu_fast.c) 的判断。

1. **编译 QEMU 时**　源文件检查目标架构和编译器。x86 上使用 GCC 或 Clang 时才编入这里的 AVX2 实现。该函数单独声明 `target("avx2")`。
2. **第一次运行时**　`fast_host_has_avx2()` 通过 `__builtin_cpu_supports("avx2")` 查询运行 QEMU 的宿主 CPU。多个线程只初始化这份结果一次。在 RV64 客体中查看 `/proc/cpuinfo` 查到的是虚拟 CPU。
3. **给线程划分列后**　`begin` 包含在工作范围内，`end` 排除在外。先处理整数个 64 列块，最后的零散列单独处理。没有可用的 AVX2 实现时，这个函数调用 `fast_gemv_tile_scalar()`，仍然完成同一项 Host Fast 工作。

[`gpgpu_fast.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_fast.c) · 第 942–957 行

```c
if (fast_host_has_avx2()) {
    uint32_t full_end = begin +
        ((end - begin) / FAST_GEMV_TILE_COLUMNS) *
        FAST_GEMV_TILE_COLUMNS;
    uint32_t k_block = fast_gemv_k_block(work->columns);

    for (uint32_t k_begin = 0; k_begin < work->inner_size;
         k_begin += k_block) {
        uint32_t k_end = MIN(work->inner_size, k_begin + k_block);
        for (uint32_t tile = begin; tile < full_end;
             tile += FAST_GEMV_TILE_COLUMNS) {
            fast_gemv_tile_avx2_64_kblock(
                work->a_row, work->b, work->c_row, work->columns,
                tile, k_begin, k_end, work->aligned_64);
        }
    }
```

举例说，某个线程负责第 64～207 列，共 144 列。`full_end` 算得 192。循环两次，先做 64～127，再做 128～191，最后交给尾部函数处理 192～207。若只有末尾 16 列算错，就在 `full_end` 处对照两条路径的起点、偏置和输出地址。

### 2.2 以 64 个输出为例

一条 YMM 向量宽 256 位，可以装 8 个 FP32 值。代码用八组累加器一次保留 64 个输出的部分和。假设从第 64 列开始，`acc0` 管第 64～71 列，`acc1` 管第 72～79 列，一直到 `acc7` 管第 120～127 列。

[`gpgpu_fast.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_fast.c) · 第 825–841 行

```c
    for (uint32_t inner = k_begin; inner < k_end; inner++) {
        __m256 input = _mm256_set1_ps(a_row[inner]);
        const float *weight = b + (uint64_t)inner * columns + begin;
#define FAST_ACCUMULATE(slot, offset) \
        slot = _mm256_add_ps(slot, _mm256_mul_ps( \
            input, aligned_64 ? _mm256_load_ps(weight + offset) \
                              : _mm256_loadu_ps(weight + offset)))
        FAST_ACCUMULATE(acc0, 0);
        FAST_ACCUMULATE(acc1, 8);
        FAST_ACCUMULATE(acc2, 16);
        FAST_ACCUMULATE(acc3, 24);
        FAST_ACCUMULATE(acc4, 32);
        FAST_ACCUMULATE(acc5, 40);
        FAST_ACCUMULATE(acc6, 48);
        FAST_ACCUMULATE(acc7, 56);
#undef FAST_ACCUMULATE
    }
```

每轮取一个输入值，用 `_mm256_set1_ps` 复制到 8 个位置，再读连续的 8 个权重，逐项乘、加。八组累加器使用同一个输入值，各自读取不同列。全部 K 维分块完成后再加偏置。末尾不足 64 列的部分另行处理。这里的 8 个 FP32 元素和 RV32 Warp 的 32 个 lane 属于两套执行机制。

### 2.3 改分块大小会影响什么

`TGPU_FAST_TILING=default` 每次处理 K 维的 128 项。`compact` 一般处理 32 项，输出列数至少 16384 时改成 4 项。分块改变部分和的读写频率和数据访问顺序。小分块的收益要在相同宿主和输入上测量。

## 3. 怎样区分提交和计算各自节省的时间

先固定卡数和分块，只切换 `TGPU_QWEN_SUBMIT`，确认输出 ID 和 `fast` 一致，再比较 `doorbells`。随后固定批量提交，只切换分块，比较 `exec_ns` 和客体耗时。命令见[下一章](29-sharding.md)。

`tgpuGetPerf` 读取整张卡的累计值。测试在预热之后和任务全部结束之后各读一次做差。同卡其他进程的活动也会计入，测速时应单独使用该卡。模型映射、快速批量提交及计数器读取需要 `CAP_SYS_RAWIO`。

### 3.1 一次提交里到底数了几次

以标准输入的最后一个位置为例，单卡要产生首个输出。对照 `forward()` 依次记账，以下只计这一轮，排除准备和预热。

| 应用发起的操作 | 设备收到的工作 | doorbells 增量 | fast 增量 |
| --- | --- | ---: | ---: |
| `tgpuMemcpy` 写状态 | 上传 12 字节 | 1 | 0 |
| `tgpuLaunchFastBatchAsync` | 四组间接命令，分别有 64、64、64、27 项 | 4 | 219 |
| `tgpuMemcpy` 取回 ID | 下载 4 字节 | 1 | 0 |

同一批的四个完成点依次结束后，流内的同步回读才可以返回。前 11 个位置只执行 217 项，最后一组从 27 变成 25，仍然要四次计算门铃，但省去了一次下载。这个差别能解释为什么减少算子数和减少门铃数有时不会同时发生。
