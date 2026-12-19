# 第11章　MSI-X、Fence 与单卡复位

Copy 第 66 条命令执行结束后，设备先记录完成序号，再按配置发出中断。Linux 中断函数确认收到通知，唤醒等待者。最终决定这条命令成功还是失败的，是提交它的等待线程。

## 1. 从设备完成到 Linux 收到中断

### 1.1 QEMU 怎样选择 MSI-X 向量

本项目为每张卡申请四个向量，依次对应计算完成、DMA 完成、错误和 Managed 缺页。先看设备端 `gpgpu_update_irq`。

[`gpgpu.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) · 第 52–75 行

```c
static void gpgpu_update_irq(GPGPUState *s)
{
    PCIDevice *dev = PCI_DEVICE(s);
    uint32_t pending = s->irq_status & s->irq_enable;
    uint32_t fresh = pending & ~s->irq_notified;

    if (!msix_enabled(dev) && !msi_enabled(dev)) {
        s->irq_notified = 0;
        pci_set_irq(dev, pending != 0);
        return;
    }
    pci_irq_deassert(dev);
    s->irq_notified = pending;
    if (msix_enabled(dev)) {
        /* Vector order follows the IRQ_STATUS bit positions. */
        for (unsigned i = 0; i < GPGPU_MSIX_VECTORS; i++) {
            if (fresh & (1U << i)) {
                msix_notify(dev, i);
            }
        }
    } else if (fresh) {
        msi_notify(dev, 0);
    }
}
```

假设 `IRQ_ENABLE=0xf`，本次 Copy 完成把 `IRQ_STATUS` 的第 1 位置为 1。如果之前没有通知过这一位，`fresh=0x2`，设备就发向量 1。驱动 ACK 前，同一位再次置位不会再产生一个新位。此时若又来了缺页，缺页位仍能触发自己的向量。

这是按状态位判断是否需要通知。源码中没有设置累计 N 个任务或固定等待几微秒再发中断的规则。

### 1.2 Linux 收到中断后为什么还要读 BAR0

回调参数只能确定是哪张卡。中断处理函数读 `IRQ_STATUS & IRQ_ENABLE` 取得当前有效来源，写 `IRQ_ACK` 并读回状态，释放锁后记录事件，唤醒这张卡的等待者。

[`tgpu_irq.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_irq.c) · 第 5–30 行

```c
irqreturn_t tgpu_irq(int irq, void *opaque)
{
    struct tgpu_card *d = opaque;
    unsigned long flags;
    u32 pending;

    spin_lock_irqsave(&d->irq_lock, flags);
    pending = rd(d, REG(IRQ_STATUS)) & rd(d, REG(IRQ_ENABLE));
    if (pending) {
        wr(d, REG(IRQ_ACK), pending);
        rd(d, REG(IRQ_STATUS));
    }
    spin_unlock_irqrestore(&d->irq_lock, flags);
    /* One vector may have acknowledged multiple sources. Only the command
     * waiter can attribute a completion to a ticket. */
    if (pending) {
        GPGPUTraceRecord rec = { .reset_generation = READ_ONCE(d->generation),
                                 .payload = pending };

        tgpu_trace_send(d, &rec, GPGPU_TRACE_IRQ_ENTRY, 0);
        trace_tgpu_job("irq", pci_dev_id(d->pci), READ_ONCE(d->generation),
                       0, 0, 0, 0, 0, pending);
        wake_up_all(&d->wait);
    }
    return IRQ_HANDLED;
}
```

同一次 ACK 可能清掉多个来源。它表示这些通知已经处理过。每个请求的结果还要查下表里的完成序号、复位代次以及错误状态。中断记录里缺少 Stream 和 ticket 时，不应把最近一笔提交强行填进去。

| BAR0 偏移 | 等待时观察的内容 |
| --- | --- |
| `0x200 / 0x204 / 0x208` | 中断使能、状态与 ACK |
| `0x514 / 0x518` | Compute 完成序号低位与高位 |
| `0x554 / 0x558` | Copy 完成序号低位与高位 |
| `0x528` | 当前复位代次 |

## 2. 等待线程怎么判断自己的任务完成了

### 2.1 为什么有 IRQ 还要检查条件

如果设备很快，等到提交线程准备睡眠，中断可能早就处理完了。`wait_event_timeout` 在睡眠前先调用 `changed`。只要序号已到，或出现错误、缺页、代次变化，就能继续处理。

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 48–53 行

```c
static bool changed(struct tgpu_card *d, u32 done, u64 seq)
{
    return rd(d, REG(RESET_GENERATION)) != d->generation ||
           rd(d, REG(ERROR_STATUS)) || rd(d, REG(MANAGED_FAULT_STATUS)) ||
           rd_pair(d, done) >= seq;
}
```

中断可以提前唤醒线程。单轮等待上限约为 20 ms，到期时重新检查设备。整条命令的截止时间在函数入口按 `jiffies + 10 * HZ` 设置，约为 10 秒。

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 101–122 行

```c
for (;;) {
    wait_event_timeout(d->wait, changed(d, done, r->seqno),
                       msecs_to_jiffies(20));
    if (rd(d, REG(RESET_GENERATION)) != c->generation ||
        rd(d, REG(ERROR_STATUS)) || rd_pair(d, fault) == r->seqno) {
        ret = -EIO;
        break;
    }
    if (rd_pair(d, done) >= r->seqno) {
        dma_rmb();
        break;
    }
    if (time_after_eq(jiffies, deadline)) {
        ret = -ETIMEDOUT;
        break;
    }
    if (rd(d, REG(MANAGED_FAULT_STATUS))) {
        ret = tgpu_fault(c, r->seqno);
        if (ret)
            break;
    }
}
```

唤醒后先查代次、全局错误和本条命令的故障序号。随后比较本引擎的完成序号，成功时用 `dma_rmb` 约束后续读取。若还未完成且仍有时间，可处理 Managed 缺页，恢复后继续等同一条命令。

| 观察到的现象 | 等待线程接下来做什么 |
| --- | --- |
| 进入等待前，目标序号已完成 | 条件立即成立，检查代次和错误后执行 `dma_rmb()` |
| 第一次唤醒来自 Managed 缺页 | 若尚未完成且未超时，处理缺页，再等原来的序号 |
| 收到通知时卡已复位 | 返回 `-EIO`，即使新一代的完成序号更大也不能读回旧结果 |

### 2.2 谁通知 Linux Fence 的等待者

`tgpu_issue` 退出等待循环后调用 `dma_fence_signal`。失败时先重建设备并给 Fence 写入错误。故障请求也会结束等待，所以接到 Fence 通知后还要检查返回状态。

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 123–136 行

```c
    if (ret) {
        /* Device reset joins the old workers before unpinning any mapping. */
        dev_err(&d->pci->dev, "ctx=%u seq=%llu error=%x ret=%d, resetting\n",
                c->id, r->seqno, rd(d, REG(ERROR_STATUS)), ret);
        tgpu_init_hw(d);
        dma_fence_set_error(&f->base, ret);
    }
    dma_fence_signal(&f->base);
    tgpu_trace_send(d, &record, GPGPU_TRACE_FENCE_OBSERVED, ret);
    trace_tgpu_job("fence_done", pci_dev_id(d->pci), c->generation, c->id,
                   r->stream, r->ticket, eng, r->seqno, ret);
    dma_fence_put(&f->base);
    return ret;
}
```

### 2.3 实例　同一次唤醒，为什么两个等待条件会得出不同结论

假设在第 7 代等待第 66 条 Copy。驱动要读的寄存器由 `eng` 决定。以下偏移取自[设备 ABI](../../userspace/include/abi/gpgpu_abi.h)。

| 读写位置 | 谁操作 | 当前需要知道什么 |
| --- | --- | --- |
| `0x0200 / 0x0204 / 0x0208` | 中断函数 | 哪些来源已使能、哪些有待处理状态、该确认哪些位 |
| `0x0528 / 0x0108` | 提交线程 | 卡的代次是否仍为 7、设备是否已经报错 |
| `0x055c / 0x0560` | 提交线程 | Copy 失败序号是否就是这条命令 |
| `0x0554 / 0x0558` | 提交线程 | Copy 完成序号是否已到本次目标 |
| `0x0514 / 0x0518` | 等待 Compute 的代码 | 另一条环的完成序号，不能用来确认 Copy |

1. **先收到其他来源的通知。** [`tgpu_irq`](../../linux-6.18/drivers/gpu/tgpu/tgpu_irq.c) 确认当前使能的待处理位，读回状态并唤醒等待队列。如果 Copy 仍在第 65 条，且代次、错误、缺页都没有变化，`changed` 条件仍不成立。
2. **Copy 已经完成，线程还没睡下。** 进入等待时就读到了第 66 条。条件成立，检查过错误和代次后执行 `dma_rmb`，可以结束本次等待，无需另等一个中断。
3. **等到的是缺页。** 若到此时尚未完成、尚未超时且出现 Managed 缺页，等待线程调用 `tgpu_fault`。处理成功后回到循环继续等原序号。缺页处理函数返回成功，只表示本次缺页已经处理。

因此看 Trace 时，要把 `irq` 看作本卡的一次通知，把带引擎和序号的 `fence_done` 看作本次请求的最终结果。还要读取结果中的错误码。

## 3. 为什么复位后旧请求不能继续等

假设第 7 代的 Compute 正在等待第 42 条命令。这时卡发生复位。比较下面几个数字。

```text
复位前    Compute，generation=7，序号低位=42
复位后    Compute，generation=8，序号低位=1
```

新代第 1 条的完整序号已经大于旧代第 42 条。若只检查大小就会误报成功。驱动先核对代次，发现旧 Context 已失效，返回 `-EIO`。调用方需要重新建立 Context 和所需资源。

[硬件初始化函数](../../linux-6.18/drivers/gpu/tgpu/tgpu_hw.c) 向 `GLOBAL_CTRL` 写 RESET 发起复位，`RESET_GENERATION` 供软件读回代次。复位范围是这张卡的两条环。设备要等旧执行停止，驱动才可以解除 DMA 映射和释放用户页。

## 4. PCI 总线要求恢复时，驱动从哪里接手

[`tgpu_fault.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_fault.c) · 第 49–56 行

```c
const struct pci_error_handlers tgpu_aer = {
    .error_detected = tgpu_error,
    .mmio_enabled = tgpu_mmio,
    .slot_reset = tgpu_slot_reset,
    .resume = tgpu_resume,
    .reset_prepare = tgpu_reset_prepare,
    .reset_done = tgpu_resume,
};
```

上述回调交给 Linux PCI 核心。`error_detected` 先让卡离线，永久故障返回断开，通道冻结时请求复位。若内核允许试读 MMIO，`mmio_enabled` 会核对设备 ID。需要复位时，`slot_reset` 重新启用设备内存访问、恢复 PCI 状态并打开总线主控。最后 `resume` 重建硬件状态，让驱动重新接受请求。

功能级复位另有 `reset_prepare` 和 `reset_done` 两个入口，分别复用离线和重建逻辑。各回调是否执行取决于 PCI 核心选择的恢复方式。

在客体执行 `grep tgpu /proc/interrupts` 查看累计中断数，用 `cat /sys/bus/pci/devices/0000:01:00.0/reset_method` 查看复位方式。[集成测试](../../tests/linux/check.py) 对空闲卡执行 PCI 功能级复位。上面的在途第 42 条是用来解释代次检查的例子，和空闲卡实测场景要分开。
