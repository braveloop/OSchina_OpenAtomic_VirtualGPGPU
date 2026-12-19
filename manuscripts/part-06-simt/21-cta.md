# 第21章　线程块划分与 Warp Shuffle

一个线程块有 48 个线程，一次 Warp 只能容纳 32 个线程，剩下的 16 个怎么办？调度器会给这个块安排两个 Warp，第二个只启用前 16 个 lane。块内的数据交换还要看参与的线程是否在同一个 Warp 里。

## 1. 从 Grid 找到一个线程

### 1.1 先划分线程块

应用用 `grid` 指定有多少个线程块，用 `block` 指定每块有多少线程。一个线程块也叫 CTA。设备先算出每块需要的 Warp 数，向上取整。每个块单独划分，上一块剩下的空 lane 不会拿去装下一块的线程。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 1139–1149 行

```c
uint32_t block_linear = linear_warp / scheduler->warps_per_block;
uint32_t warp_id = linear_warp % scheduler->warps_per_block;
uint32_t blocks_xy = dispatch->grid_dim[0] * dispatch->grid_dim[1];
uint32_t block_id[3] = {
    block_linear % dispatch->grid_dim[0],
    (block_linear / dispatch->grid_dim[0]) % dispatch->grid_dim[1],
    block_linear / blocks_xy,
};
uint32_t thread_id_base = warp_id * GPGPU_WARP_SIZE;
uint32_t remaining = scheduler->block_threads - thread_id_base;
uint32_t num_threads = MIN(remaining, (uint32_t)GPGPU_WARP_SIZE);
```

### 1.2 线性编号 5 对应哪个块

假设 `grid=(2,2,1)`，每块 48 个线程。总共 4 个块，每块 2 个 Warp，整个 Grid 分到 8 个 Warp。`worker_init_slot` 收到线性编号 5，按下面的顺序计算。

```text
block_linear = 5 / 2 = 2      按整数除法取商
warp_id      = 5 % 2 = 1      块内第二个 Warp
block_id     = (0,1,0)        x 方向先递增
块内起点     = 1 × 32 = 32
有效线程数   = 48 - 32 = 16
```

这次参与的是块内线程 32～47，它们占用当前 Warp 的 lane 0～15，初始活动掩码为 `0x0000ffff`。若程序像前面的向量加那样只取低 5 位，两个 Warp 都会从数组下标 0 开始。要把算子扩成多 Warp，必须把块内起点、块编号和数组边界一起纳入下标计算。

### 1.3 实例　把 192 个元素分给四个 CTA

假设每个线程处理一个 32 位整数。仍然使用上面的四个块，每块 48 个线程。现在要求四个块合起来恰好覆盖 192 个元素。用最后一个有效 lane 逐项验算。

| 线性 Warp 编号 | 块编号 | 块内线程 | 应覆盖的数组下标 |
| --- | --- | --- | --- |
| 0、1 | 0 | 0～31、32～47 | 0～31、32～47 |
| 2、3 | 1 | 0～31、32～47 | 48～79、80～95 |
| 4、5 | 2 | 0～31、32～47 | 96～127、128～143 |
| 6、7 | 3 | 0～31、32～47 | 144～175、176～191 |

1. 线性 Warp 5 的 lane 15 在块内的编号是 `32 + 15 = 47`。它应访问 `2 × 48 + 47 = 143` 号元素，对应字节偏移 `572`。
2. 此 Warp 的 lane 16 已经越过块尾，即使整个数组还有第 144 项，它也不能处理那一项。第 144 项属于下一块第一个 Warp 的 lane 0。
3. 如果错误地使用 `linear_warp × 32 + lane`，同一个线程会读第 175 项，前面也会出现跳过的元素。这个公式把每个只用 16 个 lane 的尾 Warp 也算成了 32 个有效线程。

这是为扩展算子推导的下标规则。当前 [vec_add.S](../../firmware/rv32/vec_add.S) 只使用低五位，配套测试只提交一个 32 线程的块。直接把 Grid 改大并不会自动补上上述下标计算。

### 1.4 Worker 有空位后如何补充工作

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 1171–1194 行

```c
static void worker_fill_slots(GPGPUWarpWorker *worker)
{
    GPGPUWarpScheduler *scheduler = &worker->device->warp_scheduler;

    for (unsigned i = 0; i < worker->resident_slots; i++) {
        GPGPUWarpSlot *slot = &worker->slots[i];

        if (slot->occupied && !slot->warp.active_mask &&
            !slot_has_pending(slot)) {
            cycle_slot(worker, GPGPU_CYCLE_RETIRE, slot, 0, 0,
                       worker->sim_cycle, worker->sim_cycle);
            slot->occupied = false;
        }
        if (!slot->occupied && worker->next_linear_warp <
                               scheduler->total_warps) {
            worker_init_slot(worker, slot, worker->next_linear_warp);
            worker->next_linear_warp += GPGPU_WARP_POOL_SIZE;
        }
    }
    worker->resident_warps_peak = MAX(worker->resident_warps_peak,
                                      worker_resident_count(worker));
    worker->pending_loads_peak = MAX(worker->pending_loads_peak,
                                     worker_pending_count(worker));
}
```

线性 Warp 编号决定这份任务处理哪些线程。Worker 的槽号只说明这份任务此时保存在什么位置。一个槽执行完可以交给下一份任务，分析 Trace 时还要结合槽的复用代次。

## 2. 同一个 Warp 中怎样交换数据

### 2.1 VSHFL_XOR 从哪个线程读数

这条指令把当前 lane 编号与掩码做异或，结果是提供数据的 lane。掩码为 1 时，线程 0 读 1，1 读 0，2 读 3，3 读 2。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 523–533 行

```c
uint32_t snapshot[GPGPU_WARP_SIZE];
for (int i = 0; i < GPGPU_WARP_SIZE; i++) {
    snapshot[i] = warp->lanes[i].fpr[rs1];
}

for (int i = 0; i < GPGPU_WARP_SIZE; i++) {
    if (!(current_mask & (1u << i)))
        continue;
    uint32_t src_lane = i ^ laneMask;
    warp->lanes[i].fpr[rd] = snapshot[src_lane];
}
```

实现先保存一份源寄存器快照，再按对应关系写目标寄存器。原因是宿主机循环逐个处理 lane。如果直接边读边改，后面的线程可能读到前面刚算出的新值。

### 2.2 RMSNorm 如何求一个 Warp 的平方和

每个线程先算出自己的局部平方和。下面用四个数代替 32 个数，第一次与邻居相加，第二次再跨两项相加。

```text
原值             1    4    9   16
第 1 轮相加      5    5   25   25
第 2 轮相加     30   30   30   30
```

第一轮 lane 0 的新值是 5。lane 1 需要读到的是旧值 1，才能得到同样的 5。如果读到更新后的 5，就会错误地算出 9。扩展到 32 个线程时要依次使用 1、2、4、8、16 五个掩码。

[`rmsnorm.S`](../../firmware/rv32/rmsnorm.S) · 第 32–43 行

```asm
# === 阶段2：跨 lane 求和（warp shuffle）===
fmv.s ft0, ft1           # ft0 = 本地平方和
VSHFL_XOR 2, 0, 1
fadd.s ft0, ft0, ft2
VSHFL_XOR 2, 0, 2
fadd.s ft0, ft0, ft2
VSHFL_XOR 2, 0, 4
fadd.s ft0, ft0, ft2
VSHFL_XOR 2, 0, 8
fadd.s ft0, ft0, ft2
VSHFL_XOR 2, 0, 16
fadd.s ft0, ft0, ft2    # ft0 = 全局平方和（所有 lane 之和）
```

## 3. 哪些同步可以依赖

Shuffle 的数据来源局限在当前 Warp。发射之前还要确认提供数据的线程已经就绪，可用 `make qtest` 中的 `shuffle-donor` 检查。设备结构中保留了共享存储和 Barrier 相关状态，当前执行路径尚未完整实现多个 Warp 到达同一屏障、统一放行和下一轮复用。编写算子时不能据此假设块内的不同 Warp 已经同步。
