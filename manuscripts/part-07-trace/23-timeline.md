# 第23章　跟踪一次提交的时间线

应用看到的是一次上传或一次 Kernel 调用。设备看到的是某张卡、某个引擎上的第几条命令。Timeline Trace 把两边的编号放进同一条发布记录。这样才能顺着一次应用调用，找到它在设备上何时开始、何时结束，最后是谁确认完成。

在宿主仓库根目录执行一次 `make trace`。本单元三个章节都使用同一份 `build/linux-stack/trace/capture-*/` 下的文件。

## 1. 一次提交由谁记录

| 记录方 | 事件举例 | 这条记录能回答什么 |
| --- | --- | --- |
| [libtgpu](../../userspace/libtgpu/tgpu.c) | `enqueue`、`ioctl_begin`、`ioctl_return` | 请求何时进入软件队列、何时进入内核 |
| [Linux KMD](../../linux-6.18/drivers/gpu/tgpu/tgpu_trace.h) | `doorbell`、`irq`、`page_fault`、`fence_done` | 何时发布、谁处理故障、驱动何时确认结果 |
| [设备模型](../../qemu-10.2.50/hw/gpgpu/gpgpu_trace.c) | `ENGINE_BEGIN`、`ENGINE_END`、`FENCE_PUBLISH` | 设备实际执行时间和发布完成的时刻 |

### 1.1 应用进入软件队列

打开 `TGPU_TRACE_RUNTIME=1` 后，Runtime 创建 Context 时尝试打开 Linux 的 `trace_marker`。入队写 `enqueue`，后台线程发起 ioctl 前后分别写 `ioctl_begin` 和 `ioctl_return`。这三项先留在客体的 ftrace 里。

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 47–54 行

```c
static void marker(TgpuContext c, const char *stage, const struct tgpu_request *r,
                   int status)
{
    if (c->marker >= 0)
        dprintf(c->marker, "tgpu %s card=%u ctx=%u stream=%u ticket=%llu op=%u status=%d\n",
                stage, c->device, c->ctx_id, r->stream,
                (unsigned long long)r->ticket, r->op, status);
}
```

如果打开标记文件失败，`marker` 会直接返回。此时即使设备记录齐全，也看不到应用的入队时间。优先核对环境变量和文件写权限。

### 1.2 驱动把请求和设备序号对应起来

[向量加程序](../../tests/linux/vec_add.c) 的上传流可能同时有几笔请求。入队时已经有 Stream 编号和 ticket，但还没有硬件序号。到 `tgpu_issue` 确定引擎并分配 seqno 后，发布记录才同时拥有两组信息。下面是驱动与 QEMU 共用的 128 字节格式。

[`gpgpu_trace.h`](../../userspace/include/abi/gpgpu_trace.h) · 第 49–75 行

```c
typedef struct GPGPUTraceRecord {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint16_t stage;
    uint16_t work_kind;
    uint32_t status;
    uint32_t device_id;
    uint32_t context_id;
    uint32_t stream_id;
    uint32_t engine_id;
    uint32_t reset_generation;
    uint32_t node_index;
    uint32_t opcode;
    uint32_t fault;
    uint32_t migration;
    uint32_t cycle_valid;
    uint64_t dispatch_id;
    uint64_t seqno;
    uint64_t task_id;
    uint64_t work_id;
    uint64_t guest_tick;
    uint64_t host_ns;
    uint64_t virtual_ns;
    uint64_t gpu_cycle;
    uint64_t payload;
} GPGPUTraceRecord;
```

`stream_id` 和 `work_id` 对应流和 ticket。`engine_id`、`reset_generation` 和 `seqno` 指向设备执行的位置。对普通外层命令，驱动用 `(seqno << 1) | eng` 生成 `dispatch_id`。大拷贝拆成多段时，同一个 ticket 可能对应多条命令。批量计算则可能在一条外层命令里包含多个算子。

## 2. 一条驱动事件怎么到达宿主

### 2.1 Linux 写邮箱

卡初始化时分配一块一致性 DMA 缓冲区供事件传递。`tgpu_trace_send` 持短锁复制记录，用 `ktime_get_ns` 采集客体时间，向 BAR0 的 `0xa00`、`0xa04` 写入邮箱 DMA 地址。执行 `dma_wmb` 后写 `0xa08` 提交，读回状态再放锁。

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 9–31 行

```c
void tgpu_trace_send(struct tgpu_card *d, const GPGPUTraceRecord *source,
                     u16 stage, int status)
{
    unsigned long flags;
    GPGPUTraceRecord *m = d->mailbox;

    if (!m)
        return;
    static_assert(sizeof(*m) == GPGPU_TRACE_RECORD_SIZE);
    spin_lock_irqsave(&d->irq_lock, flags);
    *m = *source;
    m->magic = GPGPU_TRACE_MAGIC;
    m->version = GPGPU_TRACE_VERSION;
    m->size = sizeof(*m);
    m->guest_tick = ktime_get_ns();
    m->stage = stage;
    m->status = status;
    wr_pair(d, REG(TRACE_GPA_LO), d->mailbox_dma);
    dma_wmb();
    wr(d, REG(TRACE_COMMIT), GPGPU_TRACE_MAGIC);
    rd(d, REG(TRACE_STATUS));
    spin_unlock_irqrestore(&d->irq_lock, flags);
}
```

该锁只覆盖一条记录的交接。中断和提交线程共用邮箱时，后一条记录必须等设备读完前一条再写入。

### 2.2 QEMU 取记录并追加设备事件

`gpgpu_trace_mailbox_commit` 由虚拟 PCI 设备执行。它调用 `pci_dma_read` 读取客体 RAM 中的记录，核对标识、版本、长度、事件和引擎。访问被拒绝或格式错误会计入 `errors`。

[`gpgpu_trace.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_trace.c) · 第 403–430 行

```c
void gpgpu_trace_mailbox_commit(GPGPUState *s, uint32_t commit)
{
    GPGPUTraceRecord record;
    MemTxResult result;

    if (!s->trace.enabled || !s->trace.mailbox_gpa ||
        commit != GPGPU_TRACE_MAGIC ||
        (s->trace.mailbox_gpa & 7U)) {
        if (s->trace.enabled) {
            s->trace.error = true;
            s->trace.errors++;
        }
        return;
    }
    result = pci_dma_read(PCI_DEVICE(s), s->trace.mailbox_gpa,
                          &record, sizeof(record));
    if (result != MEMTX_OK || record.magic != GPGPU_TRACE_MAGIC ||
        record.version != GPGPU_TRACE_VERSION ||
        record.size != sizeof(record) || !record.stage ||
        record.stage > GPGPU_TRACE_FENCE_OBSERVED ||
        record.work_kind > GPGPU_TRACE_WORK_MIGRATION ||
        record.engine_id >= GPGPU_ENGINE_COUNT || record.cycle_valid > 1) {
        s->trace.error = true;
        s->trace.errors++;
        return;
    }
    gpgpu_trace_append(s, &record);
}
```

记录读回后放在宿主 QEMU 进程为这张卡分配的缓冲区中，不占 BAR2 显存。设备自己产生的 `ENGINE_BEGIN`、`ENGINE_END` 和 `FENCE_PUBLISH` 可以在同一进程直接追加。

[`gpgpu_trace.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_trace.c) · 第 83–113 行

```c
static void gpgpu_trace_append(GPGPUState *s, GPGPUTraceRecord *record)
{
    GPGPUTraceState *trace = &s->trace;

    if (!trace->enabled) {
        return;
    }
    record->magic = GPGPU_TRACE_MAGIC;
    record->version = GPGPU_TRACE_VERSION;
    record->size = sizeof(*record);
    record->device_id = trace->device_id;
    record->host_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    record->virtual_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (record->stage == GPGPU_TRACE_RING_PUBLISH && record->seqno) {
        if (record->payload) {
            trace->sideband[gpgpu_trace_binding_index(
                record->engine_id, record->seqno,
                record->node_index)] = *record;
        } else {
            trace->outer[record->engine_id *
                         (GPGPU_TRACE_SIDEBAND_ENTRIES / 2U) +
                         record->seqno %
                         (GPGPU_TRACE_SIDEBAND_ENTRIES / 2U)] = *record;
        }
    }
    if (trace->count == trace->capacity) {
        trace->dropped++;
        return;
    }
    trace->records[trace->count++] = *record;
}
```

默认每卡最多保存 131072 条 Timeline 记录，按 128 字节计算，记录数组占 16 MiB。达到容量后增加 `dropped` 计数。`host_ns` 在宿主追加时采集，`virtual_ns` 记录 QEMU 虚拟时间。设备事件可能沿用发布时的 `guest_tick`，不能用它计算设备执行时长。

## 3. 两条完成记录的 seq 为什么完全相同

在采集目录运行 `grep 'tgpu_job: doorbell' guest.ftrace | head`。再找对应的 `fence_done`。下面是一次采集中两条不同命令的完成记录。

```text
时间（秒）   bdf    gen  ctx  stream  ticket  engine  seq
1.420695    0100   2    1    1       2       1       8589934594
1.504483    0100   2    1    2       2       0       8589934594
```

`8589934594` 拆开是第 2 代的第 2 条。第一行属于 Copy，第二行属于 Compute，连卡号、Context 和 ticket 都相同。查设备事件时要一起核对卡、代次、引擎和序号。查用户态调用时再带上 Context、Stream 和 ticket。IRQ 只记录当时观察到的来源，允许一次通知覆盖多个状态位。

## 4. 一条 Managed 计算从入队到返回，时间花在哪里

下面使用与第 25 章相同的 `capture-xl97uk89` 样本。运行了普通向量加和 Managed 向量加，两次都可能出现 `stream=2 ticket=2`。先找到设备执行记录，再在相邻时间内按应用线程、Context 和流核对，避免串到前一个进程。

### 4.1 先读客体的 guest.ftrace

| 客体时间（秒） | 事件 | 这时谁在做什么 |
| --- | --- | --- |
| 1.502140 | enqueue | 应用把计算交给流 2，取得 ticket 2 |
| 1.502956 | ioctl_begin | 计算流的线程已经处理完前面的等待项，准备进入内核 |
| 1.503030 | doorbell | KMD 发布 Compute 命令，序号 `8589934594` |
| 1.503929、1.504217、1.504355 | page_fault | 等待线程先后处理三次缺页 |
| 1.504426 | irq | 这张卡上观察到了中断，来源位为 1 |
| 1.504483 | fence_done | 本次提交得到最终状态 0 |
| 1.504503 | ioctl_return | 工作线程从计算 ioctl 返回 |

从入队到工作线程开始 ioctl 相隔 816 µs。工作线程可能在等前面的依赖，也可能尚未获得 CPU。本次参数表所在的上传流到 1.502704 秒才出现 `fence_done`，这部分等待值得先查。最后一行是**后台线程**的返回时刻，应用线程的异步调用已经在入队后返回。

### 4.2 再读同一条命令的设备记录

在采集目录执行下列脚本。先限定设备 0、代次 2 和 Compute 引擎，再筛序号。设备的阶段值见[`GPGPUTraceStage`](../../userspace/include/abi/gpgpu_trace.h)。新采集请按自己的 `doorbell` 调整筛选值。

```bash
python3 - <<'PY'
import json
stages = {4: "RING_PUBLISH", 5: "ENGINE_BEGIN", 6: "ENGINE_END",
          7: "FENCE_PUBLISH", 10: "GPUVA_FAULT", 11: "GPUVA_RESUME",
          17: "FENCE_OBSERVED"}
with open("gpgpu-trace-device-0.ndjson") as src:
    for line in src:
        r = json.loads(line)
        if (r.get("reset_generation"), r.get("engine_id"), r.get("seqno")) != (2, 0, 8589934594):
            continue
        if r.get("stage") in stages:
            print(r["host_ns"], stages[r["stage"]])
PY
```

```text
5906743842630 RING_PUBLISH
5906743866441 ENGINE_BEGIN
5906744233446 GPUVA_FAULT
5906744804235 GPUVA_RESUME
5906744837037 GPUVA_FAULT
5906745046742 GPUVA_RESUME
5906745069219 GPUVA_FAULT
5906745182769 GPUVA_RESUME
5906745202747 ENGINE_END
5906745202823 FENCE_PUBLISH
5906745297937 FENCE_OBSERVED
```

三对缺页和恢复都落在同一次 `ENGINE_BEGIN` 与 `ENGINE_END` 之间。命令只发了一次，Worker 在其中停下并恢复了三次。`FENCE_PUBLISH` 记录设备发布结果，`FENCE_OBSERVED` 记录驱动确认结果后送达宿主的事件。这两个位置的时间差还包括通知、调度和记录传递。
