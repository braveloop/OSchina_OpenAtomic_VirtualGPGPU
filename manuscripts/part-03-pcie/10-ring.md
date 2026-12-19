# 第10章　双命令环与 Doorbell

一张卡有两条命令环。Compute 放计算命令，Copy 放搬运命令。两条环都在本卡显存里，每条有自己的队头 HEAD、队尾 TAIL 和完成序号。以下按卡初始化、驱动提交、设备消费三步，跟踪一条 Copy 命令。

## 1. 设备初始化时，环放在哪里

- **位置**　Compute 从显存偏移 0 开始，Copy 从 `0x1000` 开始。每个槽存一条 64 字节的 `GPGPUCommand`。64 个槽占 4 KiB。
- **谁配置**　`tgpu_probe` 申请中断并开启总线主控后调用 `tgpu_init_hw`。出错后重建这张卡，也要调用同一个函数。
- **配置顺序**　关闭中断，复位并读回代次，清软件队尾，上传程序，设置两条环的基址、容量和异步模式，最后清掉旧中断并启用设备。

[`tgpu_hw.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_hw.c) · 第 4–26 行

```c
void tgpu_init_hw(struct tgpu_card *d)
{
    u64 timeline = dma_fence_context_alloc(2);

    wr(d, REG(IRQ_ENABLE), 0);
    wr(d, REG(GLOBAL_CTRL), GPGPU_CTRL_RESET);
    d->generation = rd(d, REG(RESET_GENERATION));
    d->tail[0] = d->tail[1] = 0;
    d->timeline[0] = timeline;
    d->timeline[1] = timeline + 1;
    memcpy_toio(d->vram + CODE_VA, d->fw->data, d->fw->size);
    wr_pair(d, REG(RING_BASE_LO), 0);
    wr_pair(d, REG(COPY_RING_BASE_LO), SZ_4K);
    wr(d, REG(RING_SIZE), RING_ENTRIES);
    wr(d, REG(COPY_RING_SIZE), RING_ENTRIES);
    wr(d, REG(RING_CTRL), GPGPU_RING_ENABLE | GPGPU_RING_ASYNC);
    wr(d, REG(COPY_RING_CTRL), GPGPU_RING_ENABLE | GPGPU_RING_ASYNC);
    wr(d, REG(IRQ_ACK), ~0U);
    wr(d, REG(GLOBAL_CTRL), GPGPU_CTRL_ENABLE);
    wr(d, REG(IRQ_ENABLE), GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_DMA_DONE |
                          GPGPU_IRQ_MANAGED_FAULT | GPGPU_IRQ_ERROR);
    rd(d, REG(GLOBAL_STATUS));
}
```

这里 `dma_fence_context_alloc(2)` 给两个引擎分别申请 Linux Fence 时间线编号。应用打开设备时得到的 GPU Context 编号用于选择地址空间。即使应用只开一个 Context，两条环的完成进度也要分开记录。

## 2. 驱动怎样发布第 66 条 Copy

### 2.1 选环并检查容量

`tgpu_issue` 以 `eng=0` 选 Compute，`eng=1` 选 Copy，随后找出对应的队尾、队头、完成和错误寄存器。

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 55–63 行

```c
int tgpu_issue(struct tgpu_ctx *c, struct tgpu_request *r, GPGPUCommand *cmd, u32 eng)
{
    struct tgpu_card *d = c->card;
    u32 done = eng ? REG(COPY_COMPLETED_SEQ_LO) : REG(COMPLETED_SEQ_LO);
    u32 fault = eng ? REG(COPY_FAULT_SEQ_LO) : REG(FAULT_SEQ_LO);
    u32 tail = eng ? REG(COPY_RING_TAIL) : REG(RING_TAIL);
    u32 head = eng ? REG(COPY_RING_HEAD) : REG(RING_HEAD);
    u32 index = d->tail[eng];
    unsigned long deadline = jiffies + 10 * HZ;
```

为说明回绕计算，假设第 7 代的 Copy 环已发布 65 条，设备已消费 64 条。这里用允许多条在途的环状态演算，当前 Linux 普通提交会持锁等上一条结束。此时 `index=65`，只有一个槽在使用。下一条写入 `65 % 64 = 1` 号槽，地址是显存偏移 `0x1000 + 64 = 0x1040`。

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 77–88 行

```c
if (index == U32_MAX)
    return -EOVERFLOW;
if (index - rd(d, head) >= RING_ENTRIES)
    return -EBUSY;
f = kzalloc(sizeof(*f), GFP_KERNEL);
if (!f)
    return -ENOMEM;
r->seqno = ((u64)d->generation << 32) | (index + 1);
record.seqno = r->seqno;
record.dispatch_id = (r->seqno << 1) | eng;
spin_lock_init(&f->lock);
dma_fence_init(&f->base, &tgpu_ops, &f->lock, d->timeline[eng], r->seqno);
```

如果占用已经达到 64，返回 `-EBUSY`，以免覆盖旧命令。计数到达 `U32_MAX` 时返回 `-EOVERFLOW`。检查通过才分配 Fence。它与本条命令共用序号 `(7ULL << 32) | 66`。

### 2.2 先填槽，再发布队尾，最后敲门铃

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 89–99 行

```c
cmd->version = GPGPU_CMD_VERSION;
cmd->flags |= GPGPU_CMD_FLAG_VM | c->id;
cmd->seqno = r->seqno;
memcpy_toio(d->vram + eng * SZ_4K + (index % RING_ENTRIES) * sizeof(*cmd),
            cmd, sizeof(*cmd));
wmb();
tgpu_trace_send(d, &record, GPGPU_TRACE_RING_PUBLISH, 0);
wr(d, tail, ++d->tail[eng]);
trace_tgpu_job("doorbell", pci_dev_id(d->pci), c->generation, c->id,
               r->stream, r->ticket, eng, r->seqno, 0);
writel(d->tail[eng], d->doorbell + eng * 4);
```

1. `memcpy_toio` 通过 BAR2 把版本、Context、序号和命令参数写入槽 1。Linux Fence 对象仍由内核保管。
2. `wmb` 约束写入顺序。驱动记录发布事件，再通过 BAR0 把 Copy 的 TAIL 从 65 改到 66。
3. 向 BAR4 偏移 4 写入 66。设备收到的是新队尾，命令的详细参数要去环里取。

## 3. QEMU 收到门铃后做什么

### 3.1 选择回调

`gpgpu_doorbell_write` 先检查门铃偏移和刚才写入的队尾是否对应。Copy 分支安排 `copy_ring_bh` 后返回。BH 是由 QEMU 事件循环稍后执行的回调。Compute 异步分支还会检查环是否为空、引擎是否已经在忙。

[`gpgpu.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) · 第 1568–1601 行

```c
static void gpgpu_doorbell_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    GPGPUState *s = opaque;

    (void)size;
    s->perf.doorbells++;
    if (addr == GPGPU_DOORBELL_COPY_SUBMIT) {
        if ((uint32_t)val != s->copy_ring.tail ||
            !gpgpu_copy_ring_valid(s)) {
            gpgpu_raise_error(s, GPGPU_ERR_RING_FAULT);
            return;
        }
        qemu_bh_schedule(s->copy_ring_bh);
        return;
    }
    if (addr != GPGPU_DOORBELL_SUBMIT ||
        (uint32_t)val != s->ring.tail) {
        gpgpu_raise_error(s, GPGPU_ERR_RING_FAULT);
        return;
    }
    if (s->ring.ctrl & GPGPU_RING_ASYNC) {
        if (!gpgpu_ring_preflight(s) || s->ring.head == s->ring.tail) {
            return;
        }
        if (!(s->global_status & GPGPU_STATUS_BUSY)) {
            s->global_status &= ~GPGPU_STATUS_READY;
            s->global_status |= GPGPU_STATUS_BUSY;
            gpgpu_ring_async_schedule(s);
        }
    } else {
        gpgpu_ring_process(s);
    }
}
```

### 3.2 取出命令并保存执行进度

当 Copy 的 HEAD 到达 65，设备按 `65 & 63` 找到槽 1。环长为 2 的幂，所以这里与驱动取余的结果相同。回调取出命令，保存副本、复位代次和本次搬运状态。一次没有搬完，后续回调继续处理这一份副本。

[`gpgpu.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) · 第 190–216 行

```c
if (!copy->active && ring->head != ring->tail) {
    uint64_t offset = ring->base +
        ((ring->head & (ring->size - 1)) * GPGPU_CMD_SIZE);
    GPGPUCommand command = { 0 };

    memcpy(&command, s->vram_ptr + offset, sizeof(command));
    gpgpu_command_from_le(&command);
    if (!gpgpu_command_valid(&command, false) ||
        (command.opcode != GPGPU_CMD_DMA &&
         command.opcode != GPGPU_CMD_DMA_2D &&
         command.opcode != GPGPU_CMD_D2D) ||
        command.seqno <= ring->last_seq) {
        ring->fault_seq = command.seqno;
        ring->head++;
        gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI |
                            GPGPU_ERR_RING_FAULT);
        return;
    }
    ring->last_seq = command.seqno;
    *copy = (GPGPUCopyContinuation) {
        .active = true,
        .reset_generation = s->reset_generation,
        .command = command,
    };
    gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_BEGIN,
                             &command, 0, 0);
}
```

### 3.3 一条命令什么时候算成功

[`gpgpu.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) · 第 220–254 行

```c
    result = gpgpu_copy_step(s, copy);
    if (result == 2) {
        return;
    }
    if (result < 0) {
        GPGPUCommand command = copy->command;

        memset(copy, 0, sizeof(*copy));
        ring->head++;
        ring->fault_seq = command.seqno;
        gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_END,
                                 &command, result, 0);
        gpgpu_raise_error(s, GPGPU_ERR_DMA_FAULT);
        return;
    }
    if (result > 0) {
        GPGPUCommand command = copy->command;

        memset(copy, 0, sizeof(*copy));
        ring->head++;
        s->perf.commands++;
        ring->completed_seq = command.seqno;
        gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_END,
                                 &command, 0, 0);
        gpgpu_trace_emit_command(s, GPGPU_TRACE_FENCE_PUBLISH,
                                 &command, 0, 0);
        if (!(command.flags & GPGPU_CMD_FLAG_NO_IRQ)) {
            s->irq_status |= GPGPU_IRQ_DMA_DONE;
        }
    }
    gpgpu_update_irq(s);
    if (copy->active || ring->head != ring->tail) {
        qemu_bh_schedule(s->copy_ring_bh);
    }
}
```

成功和失败两个分支都可能推进 HEAD。失败写 `fault_seq` 并报错，成功才将 `completed_seq` 设成命令自带的序号。检查环容量看 HEAD，确认任务结果看[第 11 章的完成条件](11-completion.md)。

在宿主运行 `make qtest`，对照 `kmd-command-ring` 和 `kmd-async-command-ring`。设备支持两条环独立工作。当前 [Linux 提交入口](../../linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) 持每卡互斥锁等待请求完成，不能据此推断同卡两个应用请求已经重叠执行。

## 4. 同一个槽先后装过哪些命令

只看显存里的第 1 号槽，很容易误把复用后的内容当成上次提交的结果。比较同一代的三条 Copy，假设轮到每一条时旧槽都已释放。

| 环内第几条 | 写入前 TAIL | 目标槽 | 写完后的 TAIL | 命令序号的低 32 位 |
| --- | --- | --- | --- | --- |
| 2 | 1 | 1 | 2 | 2 |
| 66 | 65 | 1 | 66 | 66 |
| 130 | 129 | 1 | 130 | 130 |

**谁还记得第 2 条的结果？** 设备只需保留当前环的完成进度和错误信息。Linux 侧的 `dma_fence` 在写环之前就已初始化，等待线程保存的是对应的序号。环槽被下一轮命令改写时，等待逻辑无需回到槽 1 查找旧描述符。

**再看一次复位。** 新代也能出现第 2 条 Copy，槽号、队尾和低 32 位都可以相同。此时必须先看复位代次。若同时还有第 2 条 Compute，则还要看引擎。下一章把这两项判断放进实际的等待循环。
