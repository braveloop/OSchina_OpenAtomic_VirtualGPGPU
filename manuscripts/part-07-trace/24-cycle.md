# 第24章　从模型周期分析 Warp 等待

Timeline 可以告诉我们一条命令从开始到结束用了多久。要知道期间哪条指令在等数据，需要看 Cycle Trace。本章用一个只有一个 Warp 的向量加，解释为什么 14 次指令发射占用了 71 个模型周期。

## 1. 模型周期从哪里来

- **位置**　[Worker 调度循环](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) 维护各自的 `sim_cycle`。
- **推进方式**　发射一条 Warp 指令后推进模型周期。没有指令能发射、只有未完成的加载时，可以直接前进到下一次返回。
- **时间含义**　样本指定 `model_clock_hz=1000000000`，名义上每周期 1 ns。实际宿主机可能需要许多条 CPU 指令、锁操作和线程调度，才能模拟一个周期。

## 2. 每个 Worker 怎样记录事件

### 2.1 给这一次执行确定身份

| 字段 | 用法 |
| --- | --- |
| `device_id / dispatch_id / kernel_epoch` | 确定哪张卡的哪次执行 |
| `worker_id / warp_id` | 找到执行线程和 Warp |
| `slot_id / slot_generation` | 判断同一槽位是否已被新 Warp 复用 |
| `pc / insn / lane_mask` | 还原当前位置、指令和参与的 lane |
| `cycle_begin / cycle_end` | 给出这件事在当前 Worker 模型中的周期位置 |

设备为各个 Worker 分开保存记录。`gpgpu_trace_cycle_emit` 先确定写哪一个缓冲区，再检查过滤条件，把当前执行身份、事件、槽号和周期范围写进去。

[`gpgpu_trace.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_trace.c) · 第 551–590 行

```c
void gpgpu_trace_cycle_emit(GPGPUState *s, uint32_t worker_id,
                            GPGPUCycleEvent event, uint32_t slot_id,
                            uint64_t slot_generation, uint32_t warp_id,
                            uint32_t pc, uint32_t insn, uint32_t lane_mask,
                            uint64_t cycle_begin, uint64_t cycle_end)
{
    GPGPUTraceState *trace = &s->trace;
    GPGPUCycleWorkerBuffer *buffer;
    GPGPUCycleRecord record;

    if (!trace->cycle_enabled || worker_id >= GPGPU_CYCLE_BUFFERS ||
        event >= GPGPU_CYCLE_EVENT_COUNT) {
        return;
    }
    buffer = &trace->cycle[worker_id];
    record = buffer->identity;
    if ((trace->cycle_context_filter &&
         trace->cycle_context != record.context_id) ||
        (trace->cycle_dispatch_filter &&
         trace->cycle_dispatch != record.dispatch_id) ||
        (trace->cycle_worker_filter &&
         trace->cycle_worker != worker_id)) {
        return;
    }
    if (buffer->count == buffer->capacity) {
        buffer->dropped++;
        return;
    }
    record.event = event;
    record.slot_id = slot_id;
    record.slot_generation = slot_generation;
    record.warp_id = warp_id;
    record.pc = pc;
    record.insn = insn;
    record.lane_mask = lane_mask;
    record.cycle_begin = cycle_begin;
    record.cycle_end = cycle_end;
    record.host_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    buffer->records[buffer->count++] = record;
}
```

同一个 Worker 处理完 Warp 0 后，可能用原来的槽执行 Warp 8。若只看槽号，会把两段工作接成一段。对照 `slot_generation` 可以识别这次复用。默认每个缓冲区有 4096 项，容量不足要查看丢弃计数。

### 2.2 同一周期为什么既有发射又有等待

`issue` 表示本轮确实发射了指令。`load_issue` 和 `load_complete` 描述一次加载。`scoreboard_wait` 指某个 Warp 等待寄存器，`worker_trace_waiters` 按槽记录这段等待的起止周期。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 1378–1402 行

```c
static void worker_trace_waiters(GPGPUWarpWorker *worker,
                                 const GPGPUIssue *issues,
                                 const bool *scoreboard_slots,
                                 const bool *full_slots, uint64_t duration)
{
    if (!worker->device->trace.cycle_enabled) {
        return;
    }
    for (unsigned index = 0; index < worker->resident_slots; index++) {
        GPGPUWarpSlot *slot = &worker->slots[index];
        GPGPUCycleEvent event;
        uint32_t mask;

        if (!scoreboard_slots[index] && !full_slots[index]) {
            continue;
        }
        event = scoreboard_slots[index] ? GPGPU_CYCLE_SCOREBOARD_WAIT
                                        : GPGPU_CYCLE_LOAD_FULL_WAIT;
        mask = issues[index].current_mask;
        cycle_slot(worker, event, slot,
                   mask ? slot->warp.lanes[__builtin_ctz(mask)].pc : 0,
                   issues[index].insn, worker->sim_cycle,
                   worker->sim_cycle + duration);
    }
}
```

例如槽 0 正在等加载，槽 1 却成功发射了一条加法。对槽 0 来说这是一个等待周期，对 Worker 来说仍有工作在执行。分析多个 Warp 时，先看等待区间是否重叠，再解释空闲时间。

## 3. 复算一次向量加

在本次采集的 `cycles.json` 所在目录执行以下命令，按设备和序号列出每个 Kernel 的指令组成。

```bash
python3 - <<'PY'
import json
from pathlib import Path
for job in json.loads(Path("cycles.json").read_text())["kernels"]:
    print(job["device_id"], job["seqno"], job["model_cycles"], job["issue_mix"])
PY
```

样本中第一条普通向量加发射 14 次。其中计算 6 次、访存 6 次、其他指令 2 次。继续检查哪一个 Worker 处理了它。

```bash
python3 - <<'PY'
import json
from pathlib import Path
kernel = json.loads(Path("cycles.json").read_text())["kernels"][0]
for worker in kernel["workers"]:
    if worker["issues"]:
        print(worker["worker_id"], worker["issues"], worker["active_lanes"],
              worker["scoreboard_stall_cycles"], worker["load_full_stall_cycles"])
PY
```

这一次打印 `0 14 448 57 0`。按列拆开看。

1. Worker 0 负责这个 Warp，共发射 14 次。
2. 每次都有 32 个有效 lane，合计 `14 × 32 = 448` 次线程指令执行。
3. 等寄存器用了 57 个模型周期，加载队列满导致的停顿为 0。这个例子只有一个 Warp，没有其他工作覆盖等待，因此 `14 + 57 = 71`。

按样本名义频率折算为 71 ns。要回答“用户等了多久”，仍需查 Timeline 的真实时间戳。Host Fast 直接调用宿主 C 算子，没有逐条 RV32 指令的周期记录。

### 3.1 把 57 个等待周期定位到两条指令

以卡 0 的普通向量加 `seqno=8589934593` 为例，在同一采集目录直接读原始事件。下面只打印等待和加载完成。`cycle_begin` 计入区间，`cycle_end` 为区间终点，不计入时长。

```bash
python3 - <<'PY'
import json
with open("gpgpu-trace-device-0.ndjson") as src:
    for line in src:
        r = json.loads(line)
        if r.get("seqno") != 8589934593 or r.get("worker_id") != 0:
            continue
        if r.get("event") in ("scoreboard_wait", "load_complete"):
            print(r["event"], hex(r["pc"]), r["cycle_begin"], r["cycle_end"])
PY
```

| 等待区间 | 等待指令 | 需要的数据 | 恢复条件 |
| --- | --- | --- | --- |
| `[6, 32)` | `0x120018  add t2,a1,t1` | `a1` 中的 A 基址 | 周期 32，入口处的第一次加载完成 |
| `[36, 65)` | `0x120028  add t6,t3,t5` | 数组 A 和 B 的值 | 周期 65，`t3` 就绪，仍缺 `t5` |
| `[65, 67)` | 同一条加法 | 数组 B 的值 | 周期 67，`t5` 也就绪，可以发射 |

**第一条为什么只等了 26 个周期？** 周期 0 发出读取 A 基址的请求。读取 B、C 地址和计算下标的指令可以先走，到周期 6 才真正需要使用 `a1`。因此一笔延迟为 32 个周期的加载，只留下 26 个周期的可见等待。

**第二条为什么有两行？** 两个输入先后到达，执行器在第一个返回时重新检查条件。合起来是 `29 + 2 = 31` 个周期，同一个 PC 只发射了一次。两处累计 `26 + 31 = 57`。同一轮加载还可能同时记录 `issue` 和 `load_issue`，统计发射总数只计 `issue`，否则会把加载重复算进去。
