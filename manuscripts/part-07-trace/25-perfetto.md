# 第25章　用 Perfetto 定位一次缺页

一次 Managed 向量加产生了三条缺页记录。要知道它们属于哪次计算，先在 Linux 日志里把门铃、缺页和完成配到同一条命令，再到 Perfetto 对照设备暂停和重试的位置。这一章沿用第 23 章的采集结果。

## 1. 采集目录里先打开哪个文件

`make trace` 启动六张卡，依次执行六次普通向量加和一次 Managed 计算。脚本使用 `TGPU_TRACE=1`、`TGPU_CYCLE_TRACE=1` 打开采集，用 `TGPU_TRACE_DIR` 指定宿主输出目录。它和 `make test` 中六卡同时提交的场景不同。

| 文件 | 内容 |
| --- | --- |
| gpgpu-trace-device-N.ndjson | 每卡时间线、周期记录和丢失统计 |
| guest.ftrace | Linux trace_clock=mono 下的用户态标记和驱动事件 |
| timeline.json | 设备时间线与周期详情 |
| cycles.json | RV32 周期汇总 |
| perfetto.json | 可在 Perfetto 中打开的合并结果，含 Linux 事件与对时统计 |

进入 `build/linux-stack/trace/` 下同一个 `capture-…` 目录。先查各卡的 `dropped`、`errors` 和 `cycle_dropped`，然后打开 `perfetto.json`。若有丢失，缺一段记录不能直接解释为设备空闲。

## 2. 在客体日志里定位一次缺页

### 2.1 从缺页记录反查门铃

在采集目录执行下面的脚本。它从第一个 `page_fault` 取得设备、代次、Context、引擎和序号，按这五个条件打印同一条命令的其他记录。

```bash
python3 - <<'PY'
from pathlib import Path
groups = {}
target = None
for line in Path("guest.ftrace").read_text().splitlines():
    if "tgpu_job: " not in line:
        continue
    fields = line.split("tgpu_job: ", 1)[1].split()
    if fields[0] not in {"doorbell", "page_fault", "fence_done"}:
        continue
    values = dict(pair.split("=", 1) for pair in fields[1:])
    key = tuple(values[k] for k in ("bdf", "gen", "ctx", "engine", "seq"))
    groups.setdefault(key, []).append(line)
    if target is None and fields[0] == "page_fault":
        target = key
if target is None:
    raise SystemExit("没有找到 Managed 缺页，请核对采集负载")
print(*groups[target], sep="\n")
PY
```

以下样本来自 `capture-xl97uk89`。固定字段为 `bdf=0100`、`gen=2`、`ctx=1`、`engine=0` 和 `seq=8589934594`。时间单位为客体秒。

| 客体时间 | 事件 | stream | ticket | status |
| ---: | --- | ---: | ---: | ---: |
| 1.503030 | doorbell | 2 | 2 | 0 |
| 1.503929 | page_fault | 0 | 0 | 0 |
| 1.504217 | page_fault | 0 | 0 | 0 |
| 1.504355 | page_fault | 0 | 0 | 0 |
| 1.504483 | fence_done | 2 | 2 | 0 |

三次缺页的 stream 和 ticket 都是 0。这是[处理函数](../../linux-6.18/drivers/gpu/tgpu/tgpu_fault.c) 记录时给出的值。若只查 `ticket=2`，中间三条都会消失。`page_fault` 记录点位于迁移处理之后，早于它的设备等待需要在周期轨上找。

### 2.2 从哪个时刻开始算耗时

用最后一行减第一行，`1.504483 − 1.503030 = 0.001453` 秒。即驱动从敲门铃到确认完成用了 **1.453 ms**。这段时间含缺页处理、恢复执行和完成通知，不能除以三当作一次 DMA 的耗时。

在同一份设备 0 的 NDJSON 中，筛选上述 Compute 序号，取 `ENGINE_END` 和 `ENGINE_BEGIN` 的 `host_ns`。本次是 `5906745202747 − 5906743866441 = 1336306` ns，约 **1.336 ms**。起点和终点都在设备侧，覆盖范围比前一个数小。

## 3. 两套时钟怎样放在同一张图上

客体 ftrace 使用 `mono`，邮箱里的 `guest_tick` 来自 `ktime_get_ns`。设备的 `host_ns` 来自宿主机。两边计时起点不同，合并脚本只从同步邮箱传输里挑发布、中断和完成观察三类样本。

[`merge-linux-trace.py`](../../scripts/trace/merge-linux-trace.py) · 第 15–28 行

```python
def merge(folder):
    data = json.loads((folder / "timeline.json").read_text())
    offsets = []
    for file in sorted(folder.glob("gpgpu-trace-device-*.ndjson")):
        with file.open() as records:
            for line in records:
                row = json.loads(line)
                if row.get("stage") in (4, 8, 17) and row["guest_tick"]:
                    offsets.append(row["host_ns"] - row["guest_tick"])
    if not offsets:
        raise ValueError("no Linux mailbox clock pairs")
    # The shortest observed transfer minimizes one-way transport delay.
    # This is an estimate, not a synchronous shared clock.
    offset = min(offsets)
```

脚本用观测到的最小差值估计偏移。本次有 99 对样本、214 条 Linux 事件，差值跨度为 54361 ns。可在 `metadata.gpgpu_capture.linux_correlation` 核对。这是本次未暂停、未使用 icount 的短采集结果，跨度不能当成误差上界。比较相差几微秒的事件时，优先在同一时钟内计算。

## 4. 在 Perfetto 里顺着哪条轨道排查

1. `enqueue` 到 `ioctl_begin` 很长，检查同流前面的工作和跨流 Event。
2. `ioctl_begin` 到 `doorbell` 很长，检查卡锁、参数检查、固定用户页和 DMA 映射。
3. 设备执行区间很长，展开对应 Worker，按 `fault_wait`、`fault_resume`、`fault_retry` 追踪缺页，或查看寄存器等待。
4. `FENCE_PUBLISH` 已出现而调用迟迟未返回，继续查 IRQ、`fence_done` 和 `ioctl_return`。

只想复查客体时，可以在客体执行 `echo 1 > /sys/kernel/tracing/events/tgpu/enable`，再运行 `TGPU_TRACE_RUNTIME=1 tgpu-vec-add 0 managed`，从 `/sys/kernel/tracing/trace` 查看记录。

### 4.1 三次缺页分别落在 A、B、C 的哪里

上面已经确认三条缺页属于同一条 Compute 命令。现在打开同一份设备 0 的原始记录，对照 [`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) 中三个 `cycle_slot` 调用。这里最容易读错的是字段名 `pc`。

- `fault_wait` 写入的是设备记录的缺页虚拟地址，回答“访问哪块数据时停下”。
- `fault_resume` 在这个字段写 0。它说明调度器已收到恢复通知。
- `fault_retry` 写入重试指令的 PC，回答“回到哪条指令继续执行”。

```bash
python3 - <<'PY'
import json
with open("gpgpu-trace-device-0.ndjson") as src:
    for line in src:
        r = json.loads(line)
        if r.get("seqno") == 8589934594 and r.get("event") in (
                "fault_wait", "fault_resume", "fault_retry"):
            print(r["worker_id"], r["slot_id"], r["slot_generation"],
                  r["event"], hex(r["pc"]), r["cycle_begin"])
PY
```

本轮只涉及一个 Warp。按同一 Worker、槽号及槽代次将相邻事件配对，再用重试 PC 减去入口 `0x120000`，就能在 [vec_add.S](../../firmware/rv32/vec_add.S) 的反汇编中找到对应操作。

| 缺页 GPUVA | 重试 PC | 对应指令 | 本轮访问 |
| --- | --- | --- | --- |
| `0x01000000` | `0x12001c` | `lw t3,0(t2)` | 读取 A |
| `0x01010000` | `0x120024` | `lw t5,0(t4)` | 读取 B |
| `0x01020000` | `0x120030` | `sw t6,0(t2)` | 写入 C |

最后一组 `fault_wait` 和 `fault_retry` 的模型周期都为 100。两条记录的 `host_ns` 却从 `5906745056964` 增到 `5906745187219`，间隔约 130 µs。Worker 等待期间模型周期可以停住，宿主机处理缺页仍然花了时间。读性能图时，先看字段代表的是哪一种时间，再判断这段停顿对程序实际耗时的影响。
