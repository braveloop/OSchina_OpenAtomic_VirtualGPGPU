# U44：共享 v1 时间线与严格导出

[U43](43-multi-device-exchange.md) 已按设备与 Stream 核对跨卡数据完成，U44 给真实 Copy 执行区间建立统一 v1 时间线。客体从每卡 MMIO 稳定读开始/结束 host 时间，连同 device、reset generation、global seq 和 engine 编为受检记录。私有设备把 Copy 记为 0、Compute 记为 1，正式 ABI 的枚举正好相反，转换集中在导出边界；Cycle 观测留给 [U45](45-cycle-tracing.md)。

## 数据从哪里来

固定内核程序先运行两个 U-mode Task，再为每张卡创建一个本卡 BO，并用既有 BO Transfer 发起一次 256 字节 H2D。Ring 等待确认设备安静后，它从 MMIO 的 Copy Trace 窗口读两遍 stamp，并检查 generation、engine sequence、global sequence 与本次 ticket 相同。只有稳定快照才构造 shared/gpgpu_trace.h 中的 128 字节 GPGPUTraceRecord v1。客体串口输出的开始和结束时间来自这个真实设备窗口，不能把串口打印时间当作 GPU 执行时间。

| 项目 | 本章来源 | 导出含义 |
|---|---|---|
| Engine Begin/End | 设备 Copy Trace 的 begin_ns/end_ns | 真实观测的 Copy 区间 |
| device_id/generation/seqno | BO Transfer ticket 与设备窗口 | 一次设备内事务的身份 |
| engine_id | 集中映射函数 | 正式 ABI 的 Copy=1 |
| Ring Publish/Fence Publish | fixture 采用区间边界 | 配对所需的界限记录，非独立采样 |
| summary | fixture 对每卡记录计数 | dropped=0、errors=0 的输入合同 |

生产 exporter 接收的是逐卡 NDJSON 文件，而客体没有可供它直接打开的主机文件路径。薄适配程序读取串口中经过 ticket 校验的区间，为每卡产生五条 v1 记录和一个 summary，然后原样调用正式 scripts/export-gpgpu-trace.py 的 require-lossless、require-complete 与 expect-devices 门禁。它不会修改正式 exporter，也不向生产 QEMU 设备注入记录。五条记录中的 Ring 与 Fence 时间使用观测区间边界，Completion 水位沿用观测终点，因此这个输出可检验顺序和配对，不支持独立计算排队延迟或 IRQ 到 Ready 延迟。

## 共享 v1 记录布局

共享头是 RVOS 客体和 QEMU 主机共同理解的 v1 合同，先定义阶段值，再定义每条记录携带的身份与时钟字段。它固定 128 字节布局，让 KMD 与设备按同一偏移解释数据。下方代码列出可编码阶段，实际采样点由本章后面的 Runtime、KMD、设备调用位置确定。

> **示意片段**：说明 RVOS 与 QEMU 之间的固定 Trace mailbox 布局和写入边界。

```c
/* Fixed RVOS <-> QEMU trace mailbox ABI.  Keep this header freestanding. */
#ifndef SHARED_GPGPU_TRACE_H
#define SHARED_GPGPU_TRACE_H

#define GPGPU_TRACE_MAGIC 0x54504752U /* "RGPT" */
#define GPGPU_TRACE_VERSION 1U
#define GPGPU_TRACE_RECORD_SIZE 128U

#define GPGPU_REG_TRACE_GPA_LO 0x0a00
#define GPGPU_REG_TRACE_GPA_HI 0x0a04
#define GPGPU_REG_TRACE_COMMIT 0x0a08
#define GPGPU_REG_TRACE_STATUS 0x0a0c
#define GPGPU_REG_TRACE_DROPPED_LO 0x0a10
#define GPGPU_REG_TRACE_DROPPED_HI 0x0a14
#define GPGPU_REG_TRACE_ERRORS_LO  0x0a18
#define GPGPU_REG_TRACE_ERRORS_HI  0x0a1c
#define GPGPU_TRACE_STATUS_ENABLED (1U << 0)
#define GPGPU_TRACE_STATUS_ERROR   (1U << 1)

enum GPGPUTraceStage {
    GPGPU_TRACE_RUNTIME_SUBMIT = 1,
    GPGPU_TRACE_KMD_RECEIVE,
    GPGPU_TRACE_STREAM_ENQUEUE,
    GPGPU_TRACE_RING_PUBLISH,
    GPGPU_TRACE_ENGINE_BEGIN,
    GPGPU_TRACE_ENGINE_END,
    GPGPU_TRACE_FENCE_PUBLISH,
    GPGPU_TRACE_IRQ_ENTRY,
    GPGPU_TRACE_TASK_READY,
    GPGPU_TRACE_GPUVA_FAULT,
    GPGPU_TRACE_GPUVA_RESUME,
    GPGPU_TRACE_GPUVA_ABORT,
    GPGPU_TRACE_MIGRATION_BEGIN,
    GPGPU_TRACE_MIGRATION_END,
    GPGPU_TRACE_RESET_CANCEL,
    GPGPU_TRACE_API_RETURN,
    GPGPU_TRACE_FENCE_OBSERVED,
};
```

这些阶段从用户提交延伸到 Fence、IRQ 和 Reset，列出共享格式可表达的责任边界。U44 实际采集 ENGINE_BEGIN、ENGINE_END，fixture 再以真实区间构造派生的 Ring/Fence 边界。版本一的 128 字节结构与版本二的主机 Cycle 行处于不同格式层；本章生成 v1。字段身份不一致时 exporter 拒绝配对，保留明确的 incomplete 状态。

> **示意片段**：列出 Trace 工作类型，供后续 begin/end 事件按引擎归类。

```c
enum GPGPUTraceWorkKind {
    GPGPU_TRACE_WORK_NONE = 0,
    GPGPU_TRACE_WORK_COPY,
    GPGPU_TRACE_WORK_COMPUTE_RV32,
    GPGPU_TRACE_WORK_COMPUTE_HOST_FAST,
    GPGPU_TRACE_WORK_EVENT,
    GPGPU_TRACE_WORK_MIGRATION,
};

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

#endif
```

记录中的 device_id 与 reset_generation 区分卡和重置代，seqno、dispatch_id 与 work_id 连接同一次工作。host_ns、virtual_ns、guest_tick 与 gpu_cycle 分列，避免没有标定时跨域相减。Copy 的 cycle_valid 为零，因此 gpu_cycle 也必须为零；这个约束在正式 exporter 中再次检查。结构体布局只提供容器，实际时间还需追溯到设备窗口的 begin/end 写入点。

## 唯一引擎编号映射

私有引擎 ticket 的编号和正式共享记录的编号方向相反。转换集中放在 `examples/tutorial/support/tu_trace.h`，使固定测试无法偶然把 Copy 标成 Compute。函数旁的静态断言还检查共享记录大小，防止编译器布局漂移影响导出。

```c
#ifndef RVOS_TUTORIAL_TRACE_H
#define RVOS_TUTORIAL_TRACE_H

#include "tu_contract.h"
#include "tu_engine_abi.h"
#include "../../../shared/gpgpu_trace.h"

/* The private teaching device numbers Copy=0/Compute=1.  The production
 * ABI numbers Compute=0/Copy=1; conversion belongs at this one boundary. */
static inline u32 tu_trace_engine_id(u32 private_engine)
{
    return private_engine == TU_ENGINE_COPY ? GPGPU_ENGINE_COPY :
           private_engine == TU_ENGINE_COMPUTE ? GPGPU_ENGINE_COMPUTE : ~0U;
}

_Static_assert(sizeof(GPGPUTraceRecord) == GPGPU_TRACE_RECORD_SIZE,
               "shared timeline record layout");

#endif
```

对于私有值零，函数返回正式的 GPGPU_ENGINE_COPY；对于私有值一，返回正式的 GPGPU_ENGINE_COMPUTE。未知值返回全一，固定测试会拒绝它。这样 Copy 行的正式 engine_id 为一，与私有窗口的零不是矛盾，而是接口边界两侧各自的编号。若散落在每个事件构造点转换，容易出现部分阶段落在另一引擎泳道而仍通过基本 JSON 解析。

## 真实设备窗口采样

客体固定测试只读 Copy 窗口，它通过 BAR0 多次读取 32 位字来恢复完整快照。`examples/tutorial/tests/units/u44.c` 对 stamp 做前后比较，再与 BO Transfer ticket 核对 generation、engine_seq 和 global_seq。以下代码先展示读取条件，随后展示真实传输如何产生这张快照。

```c
#include "bo.h"
#include "task.h"
#include "tu_trace.h"
#include <rvos/mmio.h>

#ifndef TU_TRACE
#define TU_TRACE 0
#endif

static TuTask owner;
static DmaBuffer bounce;
static GPGPUTraceRecord record;

static int read_copy_trace(u32 card, const TuEngineTicket *ticket,
                           TuEngineTrace *trace)
{
    volatile u32 *mmio = (volatile u32 *)tu_devices[card].bar[0].addr;
    u32 words[TU_ENGINE_TRACE_BYTES / sizeof(u32)];
    u32 at = TU_REG_COPY_TRACE / sizeof(u32);
    u64 first = (u64)mmio[at] | ((u64)mmio[at + 1U] << 32);

    if (!first || (first & 1U))
        return -1;
    mmio_acquire();
    for (u32 i = 0; i < TU_ENGINE_TRACE_BYTES / sizeof(u32); ++i)
        words[i] = mmio[at + i];
    mmio_acquire();
    if (first != ((u64)mmio[at] | ((u64)mmio[at + 1U] << 32)) ||
        first != ((u64)words[0] | ((u64)words[1] << 32)))
        return -1;
    trace->stamp = first;
    trace->reset_generation = words[2];
    trace->engine = words[3];
    trace->engine_seq = (u64)words[4] | ((u64)words[5] << 32);
    trace->global_seq = (u64)words[6] | ((u64)words[7] << 32);
    trace->begin_ns = (u64)words[8] | ((u64)words[9] << 32);
    trace->end_ns = (u64)words[10] | ((u64)words[11] << 32);
    trace->status = words[12];
    return trace->engine == TU_ENGINE_COPY &&
           trace->reset_generation == ticket->reset_generation &&
           trace->engine_seq == ticket->engine_seq &&
           trace->global_seq == ticket->global_seq &&
           trace->status == TU_ENGINE_TRACE_DONE &&
```

这个片段区分提交身份与时间戳：前者来自 ticket，后者来自观测窗口。从私有设备读取双引擎观测窗口的 Copy 开始和结束时间，要求两者在同一事务上配对。stamp 与 ticket 不一致时拒绝快照，不一致的记录不能进入汇总。记录只在真实 DMA 完成后进入串口，因此浏览器图形背后仍有可核查的原始值。

```c
           trace->begin_ns && trace->end_ns > trace->begin_ns &&
           !words[13] && !words[14] && !words[15] ? 0 : -1;
}

int tu_test_unit44(void)
{
    if (tu_trace_engine_id(TU_ENGINE_COPY) != GPGPU_ENGINE_COPY ||
        tu_trace_engine_id(TU_ENGINE_COMPUTE) != GPGPU_ENGINE_COMPUTE ||
        tu_trace_engine_id(2U) != ~0U ||
        tu_run_user_unit(44U) != 0 ||
        dma_alloc_pages(0, &bounce) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuBoTransfer transfer = {0};
        TuBoCopyLease lease = {0};
        TuEngineTrace trace = {0};
        TuContext *owned_context = NULL;
        u64 context = 0, bo = 0;

        owner.slot = 0U;
        owner.generation = 0x4400U + card;
        memset(bounce.cpu_addr, 0x44, 256U);
        if (tu_context_create(&owner, card, &context) != TU_UAPI_OK ||
            tu_bo_create(&owner, context, 65536ULL, &bo) != TU_UAPI_OK ||
            tu_context_acquire(&owner, context,
                               &owned_context) != TU_UAPI_OK ||
            tu_bo_copy_acquire(&owner, owned_context, bo, 0U, 256U,
                               &lease) != TU_UAPI_OK ||
            tu_bo_copy_submit(&lease, 0U, bounce.phys_addr, 256U,
                              false, &transfer) != TU_UAPI_OK ||
            tu_bo_transfer_wait(&transfer) != TU_UAPI_OK ||
            !transfer.quiet)
            return -1;
        if (read_copy_trace(card, &transfer.engine_ticket, &trace))
            return -1;
        tu_bo_copy_release(&lease);
        tu_context_put(owned_context);
        memset(&record, 0, sizeof(record));
        record.magic = GPGPU_TRACE_MAGIC;
        record.version = GPGPU_TRACE_VERSION;
        record.size = GPGPU_TRACE_RECORD_SIZE;
        record.stage = GPGPU_TRACE_ENGINE_BEGIN;
        record.work_kind = GPGPU_TRACE_WORK_COPY;
        record.device_id = card;
        record.engine_id = tu_trace_engine_id(trace.engine);
        record.reset_generation = trace.reset_generation;
        record.seqno = trace.global_seq;
        record.host_ns = trace.begin_ns;
        if (record.engine_id != GPGPU_ENGINE_COPY ||
            record.seqno != transfer.engine_ticket.global_seq ||
```

严格校验在这里先于最终 JSON 的写出。从私有设备读取双引擎观测窗口的 Copy 开始和结束时间，确定输入是否属于已知版本和已知阶段。stamp 与 ticket 不一致时拒绝快照，错误文件不会被包装成通过样本。记录只在真实 DMA 完成后进入串口，负例验证也纳入相同入口。

```c
            record.host_ns == 0U)
            return -1;
#if TU_TRACE
        tu_puts("TU U44 TRACE card="); tu_print_dec(card);
        tu_puts(" generation="); tu_print_dec(record.reset_generation);
        tu_puts(" seq="); tu_print_dec(record.seqno);
        tu_puts(" engine="); tu_print_dec(record.engine_id);
        tu_puts(" begin="); tu_print_dec(trace.begin_ns);
        tu_puts(" end="); tu_print_dec(trace.end_ns);
        tu_puts("\n");
#endif
        if (tu_bo_destroy(&owner, context, bo) != TU_UAPI_OK ||
            tu_context_destroy(&owner, context) != TU_UAPI_OK)
            return -1;
    }
    dma_free_pages(&bounce);
#if TU_TRACE
    tu_puts("TU U44 TRACE ON version=1 records-per-card=5\n");
#else
    tu_puts("TU U44 TRACE OFF version=1\n");
#endif
    tu_puts("TU U44 CHECK timeline-v1=1 engine-map=1 cards=");
    tu_print_dec(tu_device_count);
    tu_puts("\n");
    return 0;
}
```

一条完整 Copy 区间至少要有开始与终止，单个时间点不足以定义持续时间。从私有设备读取的 Copy 开始和结束时间提供了配对所需字段。stamp 与 ticket 不一致时拒绝快照，丢掉终止记录必须被标记为 incomplete。记录只在真实 DMA 完成后进入串口，核对结果不依赖人工观察图形。

## 串口到 NDJSON 的薄适配

客体不能直接写主机目录，适配脚本只能读取其已校验的串口区间。`examples/tutorial/trace_fixture.py` 对每卡提取 generation、seq、engine、begin 和 end，并填齐正式 exporter 的 v1 字段。五条记录共用这次传输的身份，其中只有引擎的开始与结束是独立设备采样。

```python
#!/usr/bin/env python3
"""Adapt observed teaching-engine timestamps to the shared v1 exporter input.

Ring and Fence timestamps are bounded by the observed engine interval.  This
fixture carries one actual Copy interval per device; it is not Cycle Trace.
"""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
EXPORTER = ROOT / "scripts/export-gpgpu-trace.py"
OBSERVED = re.compile(
    r"^TU U44 TRACE card=(\d+) generation=(\d+) seq=(\d+) "
    r"engine=(\d+) begin=(\d+) end=(\d+)$", re.MULTILINE)
FIELDS = (
    "version stage work_kind status device_id context_id stream_id "
    "dispatch_id seqno engine_id reset_generation task_id work_id "
    "node_index opcode fault migration guest_tick host_ns virtual_ns "
    "cycle_valid gpu_cycle payload"
).split()


def record(card, generation, seq, engine, timestamp, stage):
    value = {field: 0 for field in FIELDS}
    value.update(version=1, stage=stage, work_kind=1,
                 device_id=card, reset_generation=generation,
                 dispatch_id=seq, work_id=seq, seqno=seq,
                 engine_id=engine, host_ns=timestamp)
    return value


def write_capture(path, rows):
    with path.open("w", encoding="utf-8") as output:
        for row in rows:
            output.write(json.dumps(row, separators=(",", ":")) + "\n")
```

record 函数为五个阶段设置同一张卡、同一个 Reset 代和同一个全局序号。没有独立 Ring/Fence 采样时，fixture 用 begin_ns 和 end_ns 作配对界限，并在正文明确标为派生。summary.records 必须和实际行数一致，混入另一张卡会被 loader 拒绝。正式 exporter 的严格门禁只能验证这些已声明记录的格式与配对，不能反推出真实排队时间。

```python
def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("serial", type=Path)
    parser.add_argument("output_dir", type=Path)
    parser.add_argument("--check-negative", action="store_true")
    args = parser.parse_args()
    serial = args.serial.read_text(errors="replace")
    captures = [tuple(map(int, match)) for match in OBSERVED.findall(serial)]
    if "TU U44 TRACE ON version=1 records-per-card=5" not in serial or \
            not captures or sorted(card for card, *_ in captures) != \
            list(range(len(captures))):
        raise SystemExit("missing or duplicate U44 teaching capture")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    inputs = []
    for card, generation, seq, engine, begin, end in captures:
        if engine != 1 or not generation or not seq or not begin or end <= begin:
            raise SystemExit("invalid observed engine interval")
        rows = [record(card, generation, seq, engine, begin, 4),
                record(card, generation, seq, engine, begin, 5),
                record(card, generation, seq, engine, end, 6),
                record(card, generation, seq, engine, end, 7),
                record(card, generation, seq, engine, end, 17)]
        rows.append(dict(summary=True, device_id=card, records=5,
                         dropped=0, errors=0))
        path = args.output_dir / f"device-{card}.ndjson"
        write_capture(path, rows)
        inputs.append(path)
    command = [sys.executable, str(EXPORTER), *(str(p) for p in inputs),
               "-o", str(args.output_dir / "timeline.json"),
               "--expect-devices", str(len(inputs)), "--require-lossless",
               "--require-complete"]
    subprocess.run(command, check=True)
    if args.check_negative:
        bad = args.output_dir / "negative-missing-end.ndjson"
        rows = [record(*captures[0][:4], captures[0][4], 4),
                record(*captures[0][:4], captures[0][4], 5),
                dict(summary=True, device_id=0, records=2,
                     dropped=0, errors=0)]
        write_capture(bad, rows)
        result = subprocess.run([sys.executable, str(EXPORTER), str(bad),
                                 "-o", str(args.output_dir / "negative.json"),
                                 "--require-complete"], capture_output=True,
                                text=True)
        if (result.returncode == 0 or
```

导出结果的可用性由损失数、错误数和不完整配对共同决定。按卡解析真实 Copy 区间并构造五条共享 v1 记录进入这些检查时必须保持原值。Ring 与 Fence 的边界时间由区间界限标定，不是独立采样，不能只检查脚本退出码或页面是否能打开。正式 exporter 执行无丢失且完整的严格门禁说明了本章 PASS 标记的范围。

> **示意片段**：说明串口 Trace 行转为 NDJSON 时保留事件顺序与字段。

```python
                (args.output_dir / "negative.json").exists()):
            raise SystemExit("strict exporter accepted missing terminal")
        print("TU TRACE NEGATIVE PASS missing-engine-end rejected")
    print(f"TU TRACE FIXTURE PASS devices={len(inputs)} records={4*len(inputs)}")


if __name__ == "__main__":
    main()
```

每卡输出文件的前五行是 v1 阶段，末行是 summary；v2 Cycle 行由 U45 的解释器状态转换另行记录。若删去 Engine End，fixture 调用的正式 exporter 在 require-complete 下必须失败且不发布成功 JSON。该负例验证 Engine 区间的配对规则；Ring/Fence 时间继续标为从该区间派生。原始采样与派生边界因此可在导出文件中分别识别。

## 正式 exporter 的阶段表

正式 exporter 在解析前列出允许的阶段与工作种类。这个表同时服务生产 Trace 与 U44 fixture，因而适配脚本没有独立定义一套宽松阶段规则。下面的当前代码展示解析器如何识别这些值，以及 v2 Cycle 为什么走单独分支。

```python
#!/usr/bin/env python3
"""Convert per-device RVOS GPGPU NDJSON captures to Chrome/Perfetto JSON."""

from __future__ import annotations

import argparse
import glob
import json
import os
import sys
import tempfile
from collections import defaultdict
from pathlib import Path

STAGES = {
    1: "Runtime submit",
    2: "KMD receive",
    3: "Stream enqueue",
    4: "Ring publish",
    5: "Engine begin",
    6: "Engine end",
    7: "Fence publish",
    8: "IRQ entry",
    9: "Task Ready",
    10: "GPUVA fault",
    11: "GPUVA resume",
    12: "GPUVA abort",
    13: "Migration begin",
    14: "Migration end",
    15: "Reset cancel",
    16: "API return",
    17: "Fence observed",
}
KINDS = {
    0: "none",
    1: "copy",
    2: "compute_rv32",
    3: "compute_host_fast",
    4: "event",
    5: "migration",
}
```

读取、封装和验证是三个连续但不同的步骤。共享版本一的阶段与工作类型位于其中一个明确环节。未知阶段无法进入统一事件分析，错误不能在下一环节被静默修正。U44 复用这个入口而不修改生产脚本让同一份源输入和日志足以复核结论。

```python
RECORD_FIELDS = {
    "version", "stage", "work_kind", "status", "device_id", "context_id",
    "stream_id", "dispatch_id", "seqno", "engine_id", "reset_generation",
    "task_id", "work_id", "node_index", "opcode", "fault", "migration",
    "guest_tick", "host_ns", "virtual_ns", "cycle_valid", "gpu_cycle",
    "payload",
}
RECORD_U32 = {
    "version", "stage", "work_kind", "device_id", "context_id",
    "stream_id", "engine_id", "reset_generation", "node_index",
    "opcode", "fault", "migration", "cycle_valid",
}
CYCLE_EVENTS = {
    "kernel_begin", "kernel_end", "kernel_cancel", "worker_begin",
    "worker_end", "resident", "retire", "issue", "load_issue",
    "load_complete", "scoreboard_wait", "load_full_wait", "idle",
    "fault_wait", "fault_resume", "fault_retry", "fault_abort", "drop",
}
CYCLE_FIELDS = {
    "version", "record_type", "event", "device_id", "reset_generation",
    "context_id", "dispatch_id", "work_id", "seqno", "node_index",
    "kernel_epoch", "worker_id", "warp_id", "slot_id", "slot_generation",
    "cycle_begin", "cycle_end", "pc", "insn", "lane_mask", "host_ns",
```

阶段集合决定哪些事件能进入后续配对；不认识的值会在入口失败。v1 和 v2 的字段集合不同，U44 记录只能按 v1 规则解释。由于 fixture 调用正式脚本，不会出现一种仅在私有测试通过的影子格式。格式共用仍不足以说明采样完整，故还要检查每卡 summary、终态与设备数。

## 输入结构与每卡汇总验证

解析器逐行判断记录或 summary，按严格字段集合检查类型与宽度。`scripts/export-gpgpu-trace.py` 同时要求一份文件只属于一张卡，且最后的 summary 能核对前面的行数。U44 的五条 v1 行、零 Cycle 行因此有明确的文件级证明边界。

```python
    if set(item) != RECORD_FIELDS or item.get("stage") not in STAGES or \
            item.get("work_kind") not in KINDS or \
            type(item.get("status")) is not int or \
            not all(unsigned(item, field) for field in RECORD_FIELDS - {"status"}) or \
            not (-0x80000000 <= item["status"] <= 0x7fffffff) or \
            any(item[field] > 0xffffffff for field in RECORD_U32) or \
            any(item[field] > 0xffffffffffffffff for field in
                RECORD_FIELDS - RECORD_U32 - {"status"}) or \
            item["cycle_valid"] not in (0, 1) or \
            (not item["cycle_valid"] and item["gpu_cycle"] != 0) or \
            (item["work_kind"] != 2 and item["cycle_valid"]):
        raise ValueError(f"{location}: invalid timeline trace record")
    return "timeline"


def load(paths: list[str]) -> tuple[list[dict], list[dict], list[dict]]:
    records: list[dict] = []
    summaries: list[dict] = []
    cycles: list[dict] = []
    seen_paths: set[Path] = set()
    seen_devices: set[int] = set()
    for pattern in paths:
        matches = sorted(glob.glob(pattern))
        if not matches:
            raise ValueError(f"no input matches {pattern}")
        for name in matches:
            source = Path(name).resolve()
            if source in seen_paths:
                raise ValueError(f"duplicate input file {name}")
            seen_paths.add(source)
            local_records = 0
            local_cycles = 0
            local_summary = None
            local_device = None
            with Path(name).open(encoding="utf-8") as stream:
                for line_number, line in enumerate(stream, 1):
                    try:
                        item = json.loads(line)
                    except json.JSONDecodeError as error:
                        raise ValueError(f"{name}:{line_number}: {error}") from error
                    kind = validate_record(item, f"{name}:{line_number}")
                    if local_summary is not None:
                        raise ValueError(f"{name}:{line_number}: data after summary")
```

版本号与阶段号属于共享合同，来源字段仍需要明确指向真实采样点。字段类型、设备归属和 summary 数量校验在代码里把两者连接。每卡丢失或混合身份应使导出失败，解析错误必须显式失败。fixture 的记录数与 summary 必须一致避免时间线展示夸大实际采集范围。

```python
                    if local_device is None:
                        local_device = item["device_id"]
                    elif local_device != item["device_id"]:
                        raise ValueError(f"{name}:{line_number}: mixed device IDs")
                    if kind == "summary":
                        local_summary = item
                    elif kind == "timeline":
                        local_records += 1
                        records.append(item)
                    else:
                        local_cycles += 1
                        cycles.append(item)
            if local_summary is None or local_device in seen_devices:
                raise ValueError(f"{name}: missing summary or duplicate device")
            if local_summary["records"] != local_records or \
                    local_summary.get("cycle_records", 0) != local_cycles:
                raise ValueError(f"{name}: summary count mismatch")
            seen_devices.add(local_device)
            summaries.append(local_summary)
    records.sort(key=lambda item: (item["host_ns"], item["device_id"]))
    cycles.sort(key=lambda item: (item["device_id"], item["reset_generation"],
                                  item["kernel_epoch"], item["worker_id"],
                                  item["cycle_begin"]))
```

loader 遇到缺少 summary、summary 后仍有数据、重复 device_id 或记录数不符都会失败。Copy 的 cycle_valid 只能为零，避免将模型周期伪装成 Copy 硬件时钟。六张卡分别成文件，随后再按 expect-devices 检查集合，防止遗漏某张卡仍导出一份看似完整的时间线。错误在文件边界被拒绝，比事后查看浏览器横条更可靠。

## 引擎区间配对

时间线聚合按设备、代、工作与引擎身份匹配 Ring、Engine 和 Fence 事件。配对结果生成 Chrome JSON 的持续区间，也收集无法闭合的 incomplete 项。U44 的缺 Engine End 负例正是沿此路径检验，而不是只测试 Python 能否解析 JSON。

```python
                                   "dispatch_id": dispatch,
                                   "work_id": work,
                                   "migration": migration,
                                   "name": "Managed migration",
                                   "reason": "missing begin"})

    for key, group in by_work.items():
        device, generation, dispatch, work = key
        enqueue = next((item for item in group if item["stage"] == 3), None)
        rings = [item for item in group if item["stage"] == 4 and
                 item["host_ns"] >= (enqueue["host_ns"] if enqueue else 0)]
        if enqueue and rings:
            event = complete_event("Queue wait", "queue", enqueue,
                                   rings[0],
                                   work_lane(dispatch, work, 3), incomplete)
            if event:
                events.append(event)
        elif enqueue and not any(item["stage"] in (15, 16) for item in group):
            incomplete.append({"device_id": device,
                               "reset_generation": generation,
                               "dispatch_id": dispatch, "work_id": work,
                               "name": "Queue wait",
                               "reason": "missing ring publication"})

    for key, group in by_engine.items():
        device, generation, engine, seqno, node = key
        rings = [item for item in group if item["stage"] == 4]
        begins = [item for item in group if item["stage"] == 5]
        ends = [item for item in group if item["stage"] == 6]
        fences = [item for item in group if item["stage"] == 7]
        cancels = [item for item in group if item["stage"] == 15]
        if len(begins) > 1 or len(ends) > 1 or len(cancels) > 1:
            incomplete.append({"device_id": device,
                               "reset_generation": generation,
                               "seqno": seqno, "node_index": node,
                               "name": "Engine", "reason": "duplicate terminal phase"})
        if begins and cancels and ends:
            incomplete.append({"device_id": device,
                               "reset_generation": generation,
                               "seqno": seqno, "node_index": node,
                               "name": "Engine", "reason": "end after reset cancel"})
        if begins and not ends and not cancels:
            incomplete.append({"device_id": device,
```

这个片段区分提交身份与时间戳：前者来自 ticket，后者来自观测窗口。Ring、Engine Begin、Engine End 与 Fence 的配对要求两者在同一事务上配对。缺少结束阶段会在完整性门禁中失败，不一致的记录不能进入汇总。负例只检验严格拒绝，不制造成功时间线让浏览器图形背后仍有可核查的原始值。

```python
                               "reset_generation": generation,
                               "seqno": seqno, "node_index": node,
                               "name": "Engine", "reason": "missing terminal"})
        if ends and ends[0]["status"] == 0 and not fences and not any(
                item.get("payload", 0) == 1 for item in rings):
            incomplete.append({"device_id": device,
                               "reset_generation": generation,
                               "seqno": seqno, "node_index": node,
                               "name": "Engine", "reason": "missing fence publish"})
        if begins:
            begin = begins[0]
            ring = next((item for item in rings
                         if item["host_ns"] <= begin["host_ns"]), None)
            if ring:
                event = complete_event("Ring wait", "ring", ring, begin,
                                       engine_lane(engine, seqno, node, 4),
                                       incomplete)
                if event:
                    events.append(event)
            elif not cancels:
                incomplete.append({"device_id": device,
                                   "reset_generation": generation,
                                   "seqno": seqno, "node_index": node,
                                   "name": "Ring wait",
                                   "reason": "missing typed binding"})
            end = next((item for item in ends
                        if item["host_ns"] >= begin["host_ns"]), None)
            if end:
                event = complete_event("Engine", "engine", begin, end,
                                       100 + begin.get("engine_id", 0),
                                       incomplete)
                if event:
                    events.append(event)
                    engine_intervals.append({
                        "device_id": device,
                        "context_id": begin.get("context_id", 0),
                        "reset_generation": generation,
                        "engine_id": engine,
                        "work_kind": begin.get("work_kind", 0),
                        "begin_ns": begin["host_ns"],
                        "end_ns": end["host_ns"],
                    })
            else:
```

严格校验在这里先于最终 JSON 的写出。Ring、Engine Begin、Engine End 与 Fence 的配对确定输入是否属于已知版本和已知阶段。缺少结束阶段会在完整性门禁中失败，错误文件不会被包装成通过样本。负例只检验严格拒绝，不制造成功时间线把负例验证也纳入相同入口。

```python
                incomplete.append({"device_id": device,
                                   "reset_generation": generation,
                                   "seqno": seqno, "node_index": node,
                                   "name": "Engine", "reason": "missing end"})
        elif not any(item["stage"] == 15 for item in group) and any(
                item.get("payload", 0) or
                item.get("opcode", 0) != 5 for item in rings):
            incomplete.append({"device_id": device,
                               "reset_generation": generation,
                               "seqno": seqno, "node_index": node,
                               "name": "Ring wait",
                               "reason": "missing engine begin"})
        if ends and not begins:
            incomplete.append({"device_id": device,
                               "reset_generation": generation,
                               "seqno": seqno, "node_index": node,
                               "name": "Engine", "reason": "missing begin"})

    dropped = sum(int(item.get("dropped", 0)) for item in summaries)
    errors = sum(int(item.get("errors", 0)) for item in summaries)
    cycle_dropped = sum(int(item.get("cycle_dropped", 0)) for item in summaries)
    devices = sorted({item["device_id"] for item in records} |
                     {item["device_id"] for item in summaries})
    rv32_copy_overlaps = []
    host_fast_copy_overlaps = []
```

一条完整 Copy 区间至少要有开始与终止，单个时间点不足以定义持续时间。Ring、Engine Begin、Engine End 与 Fence 的配对提供了配对所需字段。缺少结束阶段会在完整性门禁中失败，丢掉终止记录必须被标记为 incomplete。负例只检验严格拒绝，不制造成功时间线不依赖人工观察图形。

## 严格导出门禁

命令行门禁位于实际输出文件发布之前。它先核对期望设备集合，再拒绝 dropped、errors、cycle_dropped 或不完整配对；都通过才改名发布 JSON。这个顺序使负例不留下可以误用的成功文件。

```python
    parser.add_argument("inputs", nargs="+")
    parser.add_argument("-o", "--output", required=True)
    parser.add_argument("--expect-devices", type=int)
    parser.add_argument("--require-lossless", action="store_true")
    parser.add_argument("--require-complete", action="store_true")
    parser.add_argument("--require-rv32-copy-overlap", action="store_true")
    parser.add_argument("--require-host-fast-copy-overlap",
                        action="store_true")
    parser.add_argument("--cycle-summary", type=Path,
                        help="write per-kernel RV32 model-cycle analysis JSON")
    options = parser.parse_args()
    try:
        records, summaries, cycles = load(options.inputs)
        result = export(records, summaries, cycles)
    except (OSError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    capture = result["metadata"]["gpgpu_capture"]
    if options.expect_devices is not None and \
            capture["devices"] != list(range(options.expect_devices)):
        print("ERROR: unexpected trace device count", file=sys.stderr)
        return 1
    if options.require_lossless and (capture["dropped"] or capture["errors"] or
                                     capture["cycle_dropped"]):
        print("ERROR: trace capture reported loss", file=sys.stderr)
        return 1
    if options.require_complete and capture["incomplete"]:
        print("ERROR: trace capture is incomplete", file=sys.stderr)
        return 1
    if (options.require_rv32_copy_overlap and
            not capture["rv32_copy_overlap_count"]):
        print("ERROR: trace has no concurrent RV32/Copy engine interval",
              file=sys.stderr)
        return 1
    if (options.require_host_fast_copy_overlap and
            not capture["host_fast_copy_overlap_count"]):
        print("ERROR: trace has no concurrent Host Fast/Copy engine interval",
              file=sys.stderr)
        return 1
    output = Path(options.output)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile("w", encoding="utf-8",
```

require-lossless 与 require-complete 分别约束损失和配对状态，二者不可互相替代。expect-devices 约束六卡集合，不能只以串口中出现过六个数字作为导出证据。通过信息列出 records、errors、incomplete，必须与当前 source 指纹及本次逐卡文件同属一次运行。单份 JSON 的原子改名也不等于所有主机输出构成事务。

```python
                                         dir=output.parent,
                                         prefix=output.name + ".tmp.",
                                         delete=False) as stream:
            temporary = Path(stream.name)
            json.dump(result, stream, separators=(",", ":"))
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, output)
        if options.cycle_summary is not None:
            summary_path = options.cycle_summary
            with tempfile.NamedTemporaryFile(
                    "w", encoding="utf-8", dir=summary_path.parent,
                    prefix=summary_path.name + ".tmp.",
                    delete=False) as stream:
                temporary = Path(stream.name)
                json.dump(result["metadata"]["gpgpu_cycle_analysis"],
                          stream, separators=(",", ":"))
                stream.write("\n")
                stream.flush()
                os.fsync(stream.fileno())
            os.replace(temporary, summary_path)
    except OSError as error:
        if temporary is not None:
            temporary.unlink(missing_ok=True)
        print(f"ERROR: trace export failed: {error}", file=sys.stderr)
        return 1
    print(f"GPU_TRACE_PASS devices={len(capture['devices'])} "
          f"dropped={capture['dropped']}")
    print(f"GPU_TRACE_SUMMARY records={capture['records']} "
          f"errors={capture['errors']} "
          f"incomplete={len(capture['incomplete'])} "
          f"cycle_records={capture['cycle_records']} "
          f"cycle_dropped={capture['cycle_dropped']}")
    if capture["cycle_records"]:
        kernels = result["metadata"]["gpgpu_cycle_analysis"]["kernels"]
        print(f"GPU_CYCLE_SUMMARY kernels={len(kernels)} "
              f"issues={sum(pc['issues'] for kernel in kernels for pc in kernel['pcs'])} "
```

导出结果的可用性由损失数、错误数和不完整配对共同决定。lossless、complete 和设备数选项进入这些检查时必须保持原值。失败时不应留下被当作成功的输出，不能只检查脚本退出码或页面是否能打开。通过信息包含 records、errors 与 incomplete说明了本章 PASS 标记的范围。

## 稳定读取的先例

U27 已使用偶数 stamp 与双次读取来消费同类 MMIO 窗口，U44 沿用这条稳定读取前提。代码对前后 stamp 和结构内 stamp 都做一致性检查，再用 ticket 约束实际命令身份。这个先例说明多字窗口不能靠单次读取保证稳定。

```c
                      const TuEngineTicket *ticket, TuEngineTrace *trace)
{
    volatile u32 *mmio = regs(0U);
    u32 at = engine == TU_ENGINE_COPY ?
             TU_REG_COPY_TRACE : TU_REG_COMPUTE_TRACE;
    u32 words[TU_ENGINE_TRACE_BYTES / sizeof(u32)];
    u64 first, last;

    if (!ticket || ticket->engine != engine)
        return TU_UAPI_INVALID;
    first = read64(mmio, at, at + 4U);
    if (!first || (first & 1U))
        return TU_UAPI_NOT_READY;
    mmio_acquire();
    for (u32 i = 0; i < TU_ENGINE_TRACE_BYTES / sizeof(u32); ++i)
        words[i] = mmio[at / sizeof(u32) + i];
    mmio_acquire();
    last = read64(mmio, at, at + 4U);
    if (first != last ||
        ((u64)words[0] | ((u64)words[1] << 32)) != first)
        return TU_UAPI_NOT_READY;
    trace->stamp = first;
    trace->reset_generation = words[2];
    trace->engine = words[3];
    trace->engine_seq = (u64)words[4] | ((u64)words[5] << 32);
    trace->global_seq = (u64)words[6] | ((u64)words[7] << 32);
    trace->begin_ns = (u64)words[8] | ((u64)words[9] << 32);
    trace->end_ns = (u64)words[10] | ((u64)words[11] << 32);
    trace->status = words[12];
    if (trace->reset_generation != ticket->reset_generation ||
        trace->engine != engine ||
        trace->engine_seq != ticket->engine_seq ||
        trace->global_seq != ticket->global_seq ||
        words[13] || words[14] || words[15])
        return TU_UAPI_STALE;
    return TU_UAPI_OK;
}

static int wait_window_quiet(void)
{
    volatile u32 *mmio = regs(0U);
```

若更新恰好落在多个 MMIO 读之间，前后 stamp 不等，消费者返回 NOT_READY；旧 ticket 与新 generation 不符时返回 STALE。U44 的固定程序把同样条件作为失败边界，防止跨代拼接。这个检测只保证读取一致，不给未采样阶段赋时间。模型周期在 U45 另由 SIMT 解释器直接记录。

## Trace OFF、ON 与负例

默认 TU_TRACE=0 构建 U44 时，内核验证共享布局、编号映射和真实 Copy 快照，并打印 TU U44 TRACE OFF version=1。TU_TRACE=1 使用不同构建指纹，打印每卡真实区间，由 run.py 调用 fixture 与正式 exporter；预期 45 个累计标记、records=5×设备数、errors=0、incomplete=0。两种模式分别在一张和六张卡上运行，ON 模式的 NDJSON 与 OFF 模式的状态标记各按自身门禁验收。fixture 另构造缺失 Engine End 的文件，要求正式 exporter 在 require-complete 下非零退出且没有成功输出。

若严格导出失败，先看输入的每卡 summary 与实际记录数是否一致，再检查 generation、seqno、engine_id 和时间是否落在同一事务。若快照读取失败，检查偶数 stamp 前后是否一致，以及 BO Transfer ticket 是否刚被其他 Copy 覆盖；不要拼接不同时刻的窗口。若负例被接受，说明完整性门禁未真正作用于 Engine 阶段，不能靠浏览器里看起来有一条横条来判定正确。服务端构建日志、串口路径和导出的 JSON 都应与同一个 source 指纹相连。

## 可解释的边界

本章 fixture 实际采集设备 Copy 区间，并构造 Ring 与 Fence 界限记录来检验正式 exporter。导出器核对字段、begin/end 配对与终态，时间含义按上表区分。生产 Trace v1 的 Runtime、KMD、Stream、IRQ、Task Ready、GPUVA fault 和迁移记录由各自采样点提供；Cycle Trace 使用独立的观测路径。

## 设备发布、代际与文件边界的补充核查

以下沿设备状态发布与生产写盘路径，分析客体观测顺序和文件生命周期。前文的 fixture 与 exporter 调用依赖这些状态转换，因而 Copy 快照与导出文件都要在各自的完成边界之后读取。

### Copy 快照为何可被客体稳定读取

前面的客体代码要求双次 stamp 相等，这个要求必须追溯到设备发布机制。发布函数在同一主循环上下文中先写奇数 stamp，再复制身份、begin/end 和状态，最后写偶数 stamp。因而一次有效读取有一个可检验的版本边界。

`reference/device/tu_device.c` 在真实 Copy 执行点采集开始与结束 host 时间，更新 stamp 时同时绑定 reset generation 和引擎 seq。客体只在偶数稳定 stamp 下读取快照。数据字节、ticket 和时间记录因此指向同一命令。

```c
    }
}

#if TU_STAGE >= 17
static void tu_copy_trace_publish(TuDeviceState *card,
                                  const TuEngineTrace *next)
{
    uint64_t stamp = card->copy_trace.stamp;

    card->copy_trace.stamp = stamp + 1U;
    card->copy_trace.reset_generation = next->reset_generation;
    card->copy_trace.engine = TU_ENGINE_COPY;
    card->copy_trace.engine_seq = next->engine_seq;
    card->copy_trace.global_seq = next->global_seq;
    card->copy_trace.begin_ns = next->begin_ns;
    card->copy_trace.end_ns = next->end_ns;
    card->copy_trace.status = next->status;
    memset(card->copy_trace.reserved, 0,
           sizeof(card->copy_trace.reserved));
    card->copy_trace.stamp = stamp + 2U;
}

static void tu_copy_trace_begin_payload(TuDeviceState *card)
{
    TuEngineTrace next = card->copy_trace;

    next.begin_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    next.status = TU_ENGINE_TRACE_RUNNING;
    tu_copy_trace_publish(card, &next);
}
#endif

static void tu_fault(TuDeviceState *card, uint32_t error, uint64_t seqno)
{
#if TU_STAGE >= 14
    /* A later invalid MMIO write or peer CTA fault cannot replace the first
     * failure's status, sequence, or IRQ provenance. */
    if (card->ring_faulted)
        return;
```

这里的 64 字节结构只保留最新事务，不能作为历史环形缓冲。reserved 每次清零，避免旧代字段残留。end_ns 与状态由执行路径赋值，U44 无权在客体端补写。若发生并发更新，客体重读 stamp 的条件使拼接结果被拒绝。

### Copy 搬运与执行窗口

私有双引擎窗口先接受命令并分配引擎序号，Copy 任务实际处理时才把运行窗口标成开始。完成函数依据 passed 写 DONE 或 FAILED，同时保留全局序号。只有成功终态满足 U44 的区间导出条件。

`reference/device/tu_device.c` 的 Copy 完成分支先公布结果，再更新可读的 Trace 终态。KMD 的 Ring wait 确认本次 ticket quiet 后才读 MMIO 窗口。若代际或序号不匹配，fixture 拒绝把旧快照归到新 Copy。

```c
        tu_fault(card, GPGPU_ERR_KERNEL_FAULT, entry->command.seqno);
        return;
    }
    entry->started = true;
    card->active_index[TU_ENGINE_COMPUTE] = index;
    card->dispatch_inflight = true;
    card->inflight_seq = entry->command.seqno;
}

static void tu_window_run_copy(TuDeviceState *card)
{
    int32_t index = tu_window_next_engine(card, TU_ENGINE_COPY);
    TuAcceptedCommand *entry;
    TuEngineTrace trace;
    bool passed;

    if (card->copy_inflight || index < 0 || card->ring_faulted)
        return;
    entry = &card->window[index];
    entry->started = true;
    card->active_index[TU_ENGINE_COPY] = index;
    card->copy_inflight = true;
    trace = (TuEngineTrace){.reset_generation = card->reset_generation,
                            .engine = TU_ENGINE_COPY,
                            .engine_seq = entry->engine_seq,
                            .global_seq = entry->command.seqno,
                            .status = TU_ENGINE_TRACE_INVALID};
    tu_copy_trace_publish(card, &trace);
#if TU_STAGE >= 20
    if (entry->indirect) {
        passed = true;
        while (entry->ib_cursor < entry->ib_count) {
            GPGPUCommand current = entry->ib[entry->ib_cursor];

            current.seqno = entry->command.seqno;
            if (!tu_dma_command(card, &current)) {
                passed = false;
                break;
            }
            ++entry->ib_cursor;
        }
    } else
#endif
    passed = entry->command.opcode == GPGPU_CMD_DMA ?
             tu_dma_command(card, &entry->command) :
             tu_d2d_command(card, &entry->command, &entry->vm_snapshot);
    trace = card->copy_trace;
    if (trace.begin_ns)
        trace.end_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
```

engine_seq 标识本引擎次序，global_seq 标识全局前缀，它们不能互相替代。begin_ns 与 end_ns 来自 QEMU 主机时间，保留各自采样点。失败区间不应借用下一次成功 Copy 的结束时间。ticket 对照把这些值与客体发起的 BO Transfer 绑定。

### Reset 代如何阻止旧票据复用

Reset 先让 Worker 安静，再使旧接纳窗口失效并清理相关状态。Copy 与 Compute 快照被发布为下一代 INVALID，随后 reset_generation 增加。U44 的 ticket 比较因此把旧代记录挡在新代之外。

`reference/device/tu_device.c` 按 device ordinal 保留私有 Copy stamp，每卡的 begin/end 区间不共用槽。Reset 改变 generation 后，旧时间值不能满足新命令的双读稳定性检查。导出仍需通过逐卡 lossless 与 complete 门禁。

```c
    if (card->reset_generation == UINT32_MAX) {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, 0);
        return; /* No public ACK can recycle a generation's tickets. */
    }
    card->accepting = false;
#endif
    qemu_bh_cancel(card->ring_bh);
#if TU_STAGE >= 9
    qemu_bh_cancel(card->complete_bh);
    tu_worker_reset(&card->workers); /* Wait without worker reliance on BQL. */
    qemu_bh_cancel(card->complete_bh);
    card->dispatch_inflight = false;
    card->inflight_seq = 0;
#endif
    card->ring_base = 0;
    card->ring_size = 0;
    card->ring_head = 0;
    card->ring_tail = 0;
    card->ring_ctrl = 0;
    card->completed_seq = 0;
    card->fault_seq = 0;
    card->last_seq = 0;
    card->irq_status = 0;
    card->irq_enable = 0;
    card->error_status = 0;
    card->ring_faulted = false;
#if TU_STAGE >= 19
    card->wait_dma_guest = 0;
    card->wait_dma_offset = 0;
    card->wait_dma_bytes = 0;
    card->wait_dma_status = 0;
#endif
#if TU_STAGE >= 17
    memset(card->window, 0, sizeof(card->window));
    card->window_first = 0;
    card->window_used = 0;
    card->window_high_water = 0;
    card->overlap_count = 0;
    card->engine_accepted[TU_ENGINE_COPY] = 0;
    card->engine_accepted[TU_ENGINE_COMPUTE] = 0;
    card->engine_done[TU_ENGINE_COPY] = 0;
    card->engine_done[TU_ENGINE_COMPUTE] = 0;
    card->active_index[TU_ENGINE_COPY] = -1;
    card->active_index[TU_ENGINE_COMPUTE] = -1;
    card->copy_inflight = false;
    TuEngineTrace invalid = {.reset_generation =
                                 card->reset_generation + 1U,
                             .engine = TU_ENGINE_COPY,
```

同一个 global_seq 数值在不同 Reset 代没有同一事务含义。INVALID 状态没有可以导出的成功 Copy 区间。Reset 不会自动把缺失的 Engine End 变成成功结束。历史 NDJSON 可以保留旧代，但严格配对必须把 generation 纳入键。

### MMIO 窗口是快照而非队列

BAR0 读回调按地址选择 Copy 或 Compute 的 64 字节快照，并按 32 位字返回。Compute 快照先从 Worker 锁下复制，Copy 快照来自设备主循环维护的结构。客体一连串 MMIO 读仍可能跨过一次更新，因此需要双次 stamp。

`reference/device/tu_device.c` 的设备完成路径把 Copy seq 与全局 seq 对应到本次 Ring ticket。fixture 读取 host 时间时还核对 engine 身份，防止把 Compute 或前一条 Copy 贴到这次 H2D。只有匹配记录才进入共享 v1 行。

```c
    tu_update_intx(card);
}
#endif

static uint64_t tu_control_read(void *opaque, hwaddr address, unsigned size)
{
    TuDeviceState *card = opaque;

    (void)size;
#if TU_STAGE >= 17
    if ((address >= TU_REG_COPY_TRACE &&
         address < TU_REG_COPY_TRACE + TU_ENGINE_TRACE_BYTES) ||
        (address >= TU_REG_COMPUTE_TRACE &&
         address < TU_REG_COMPUTE_TRACE + TU_ENGINE_TRACE_BYTES)) {
        TuEngineTrace snapshot;
        uint32_t word;
        uint32_t base = address >= TU_REG_COMPUTE_TRACE ?
                        TU_REG_COMPUTE_TRACE : TU_REG_COPY_TRACE;

        if (base == TU_REG_COMPUTE_TRACE)
            tu_worker_trace_read(&card->workers, &snapshot);
        else
            snapshot = card->copy_trace;
        memcpy(&word, (const uint8_t *)&snapshot + address - base,
               sizeof(word));
        return word;
    }
#endif
    switch (address) {
    case GPGPU_REG_DEV_ID:
        return GPGPU_DEV_ID_VALUE;
    case GPGPU_REG_DEV_VERSION:
        return TU_STAGE_VERSION;
    case GPGPU_REG_DEV_CAPS:
        return 0; /* No extension capability bits are defined for these stages. */
    case GPGPU_REG_VRAM_SIZE_LO:
        return (uint32_t)TU_BAR2_SIZE;
    case GPGPU_REG_VRAM_SIZE_HI:
        return (uint32_t)(TU_BAR2_SIZE >> 32);
    case GPGPU_REG_ERROR_STATUS:
#if TU_STAGE >= 3
```

这一接口没有按事件递增的读指针，不会给 U44 五个独立采样。Copy 区间只代表最近一次设备执行，必须紧跟本次 Transfer 的等待和 ticket 校验。单卡通过并不自动证明六卡无身份串用，外层还要核对每张卡的文件。读取不触发 DMA，也不修改窗口状态。

### Compute 采样与本章范围

私有 Compute 的时间戳由 Worker 池负责，和 Copy 的主循环搬运不是一处代码。Worker 对 payload 更新与 MMIO snapshot 读取使用同一把锁，并在故障停止时发布 FAILED。U44 解释这条路径，是为了指出统一时间线可以容纳不同来源。

`reference/device/tu_worker.c` 的 Worker 回调决定本次执行何时到达完成状态。Ring/Fence 边界据提交与退休状态派生，并保留派生来源标记。Copy MMIO begin/end 是本章实际采样的主机时间区间。

> **示意片段**：说明 Compute Worker 采样点如何产生 Trace begin/end 事件。

```c
#include "qemu/osdep.h"
#include "qemu/atomic.h"
#if TU_STAGE >= 17
#include "qemu/timer.h"
#endif
#include "tu_worker.h"

#if TU_STAGE >= 17
/* Every payload mutation uses the same lock as MMIO's snapshot read. */
static void tu_worker_trace_publish(TuWorkerPool *pool,
                                    const TuEngineTrace *next)
{
    uint64_t stamp = pool->trace.stamp;

    pool->trace.stamp = stamp + 1U;
    pool->trace.reset_generation = next->reset_generation;
    pool->trace.engine = TU_ENGINE_COMPUTE;
    pool->trace.engine_seq = next->engine_seq;
    pool->trace.global_seq = next->global_seq;
    pool->trace.begin_ns = next->begin_ns;
    pool->trace.end_ns = next->end_ns;
    pool->trace.status = next->status;
    memset(pool->trace.reserved, 0, sizeof(pool->trace.reserved));
    pool->trace.stamp = stamp + 2U;
}

void tu_worker_trace_read(TuWorkerPool *pool, TuEngineTrace *out)
{
    qemu_mutex_lock(&pool->lock);
    *out = pool->trace;
    qemu_mutex_unlock(&pool->lock);
}

void tu_worker_trace_invalidate(TuWorkerPool *pool,
                                uint32_t reset_generation)
{
    TuEngineTrace next = {.reset_generation = reset_generation,
                          .engine = TU_ENGINE_COMPUTE,
                          .status = TU_ENGINE_TRACE_INVALID};

    qemu_mutex_lock(&pool->lock);
    tu_worker_trace_publish(pool, &next);
    qemu_mutex_unlock(&pool->lock);
}

void tu_worker_fault_stop(TuWorkerPool *pool)
{
    qemu_mutex_lock(&pool->lock);
    if (pool->active && !pool->faulted) {
        pool->faulted = true;
```

固定 U44 fixture 从 Copy 窗口生成五条 v1 记录，Compute 窗口由正式设备的独立路径记录。Worker begin 标记 CTA 开跑，Ring publish 标记提交，二者保留各自阶段身份。失败窗口须带失败终态，exporter 仅配对同一身份的 Engine begin/end。U45 在固定 RV32 Kernel 内部再增加模型周期事件。

### 生产文件与私有 fixture 的共同格式

正式 QEMU 设备直接把积累的 Trace 写成逐卡 NDJSON；U44 客体经串口适配传递同一格式。两条路径都选择最终文件与同目录临时文件，完成后原子改名。U44 的采样范围由本章固定 Copy/Compute 事件定义，正式设备范围由其独立记录与门禁定义。

`tgpgpuos/hw/gpgpu/gpgpu_trace.c` 是生产 Trace 写盘路径，按设备保存记录、dropped 与文件终态。U44 fixture 采用同一共享 v1 字段和正式 exporter，但其单次 Copy 窗口由私有设备读出。两路数据来源在导出前保持区分。

```c
    g_autofree char *temporary = NULL;
    FILE *output;
    int fd;
    bool failed = false;
    uint64_t cycle_count = 0, cycle_dropped = 0;

    if (!trace->enabled || trace->flushed || !directory) {
        return;
    }
    if (g_mkdir_with_parents(directory, 0755) != 0) {
        trace->error = true;
        trace->errors++;
        return;
    }
    path = g_strdup_printf("%s/gpgpu-trace-device-%u.ndjson", directory,
                           trace->device_id);
    temporary = g_strdup_printf("%s.tmp.XXXXXX", path);
    fd = g_mkstemp(temporary);
    output = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!output) {
        if (fd >= 0) {
            close(fd);
            g_unlink(temporary);
        }
        trace->error = true;
        trace->errors++;
        return;
    }
    for (uint64_t index = 0; index < trace->count; index++) {
        const GPGPUTraceRecord *r = &trace->records[index];

        if (fprintf(output,
                "{\"version\":%u,\"stage\":%u,\"work_kind\":%u,"
                "\"status\":%d,\"device_id\":%u,\"context_id\":%u,"
                "\"stream_id\":%u,\"dispatch_id\":%" PRIu64 ","
                "\"seqno\":%" PRIu64 ",\"engine_id\":%u,"
                "\"reset_generation\":%u,\"task_id\":%" PRIu64 ","
                "\"work_id\":%" PRIu64 ",\"node_index\":%u,"
                "\"opcode\":%u,\"fault\":%u,\"migration\":%u,"
                "\"guest_tick\":%" PRIu64 ",\"host_ns\":%" PRIu64 ","
                "\"virtual_ns\":%" PRIu64 ",\"cycle_valid\":%u,"
                "\"gpu_cycle\":%" PRIu64 ",\"payload\":%" PRIu64 "}\n",
                r->version, r->stage, r->work_kind, (int32_t)r->status,
                r->device_id, r->context_id, r->stream_id, r->dispatch_id,
                r->seqno, r->engine_id, r->reset_generation,
                r->task_id, r->work_id,
                r->node_index, r->opcode, r->fault, r->migration,
                r->guest_tick, r->host_ns, r->virtual_ns, r->cycle_valid,
                r->gpu_cycle, r->payload) < 0) {
            failed = true;
```

生产设备可以拥有 Runtime、KMD、IRQ、迁移及 v2 Cycle 等更多事件。U44 仅从一个真实 Copy 区间派生配对所需的五行，仍使用同一个正式 exporter。文件名与 device_id 的一致性在加载时核对，不靠人工视觉判断。临时文件失败时应显式报错，不能留下半份正式输出。

### 生产 summary 的计数语义

生产写盘把 v1 行和 v2 行分别遍历，末尾 summary 给出 records、dropped、errors、cycle_records 与 cycle_dropped。U44 文件每卡 v1 records=5，v2 cycle_records=0。U45 的固定 Kernel 才另行生成主机侧 v2 行。

`tgpgpuos/hw/gpgpu/gpgpu_trace.c` 在设备退出或显式收口时发布逐卡 NDJSON，正式 exporter 才核对记录完整性。U44 不从生产文件倒填私有 Copy 的开始/结束时间。两者共有字段合同，实际采样点仍由各自执行路径决定。

```c
            break;
        }
    }
    for (unsigned worker = 0; !failed && worker < GPGPU_CYCLE_BUFFERS;
         worker++) {
        GPGPUCycleWorkerBuffer *buffer = &trace->cycle[worker];

        cycle_count += buffer->count;
        cycle_dropped += buffer->dropped;
        for (uint64_t index = 0; index < buffer->count; index++) {
            const GPGPUCycleRecord *r = &buffer->records[index];

            if (fprintf(output,
                "{\"version\":2,\"record_type\":\"cycle\",\"event\":\"%s\","
                "\"device_id\":%u,\"reset_generation\":%u,"
                "\"context_id\":%u,\"dispatch_id\":%" PRIu64 ","
                "\"work_id\":%" PRIu64 ",\"seqno\":%" PRIu64 ","
                "\"node_index\":%u,\"kernel_epoch\":%" PRIu64 ","
                "\"worker_id\":%u,\"warp_id\":%u,\"slot_id\":%u,"
                "\"slot_generation\":%" PRIu64 ",\"cycle_begin\":%" PRIu64 ","
                "\"cycle_end\":%" PRIu64 ",\"pc\":%u,\"insn\":%u,"
                "\"lane_mask\":%u,"
                "\"host_ns\":%" PRIu64 "}\n",
                cycle_names[r->event], r->device_id, r->reset_generation,
                r->context_id, r->dispatch_id, r->work_id, r->seqno,
                r->node_index, r->kernel_epoch, r->worker_id, r->warp_id,
                r->slot_id, r->slot_generation, r->cycle_begin,
                r->cycle_end, r->pc, r->insn, r->lane_mask,
                r->host_ns) < 0) {
                failed = true;
                break;
            }
        }
    }
    if (!failed && fprintf(output,
            "{\"summary\":true,\"device_id\":%u,\"records\":%" PRIu64
            ",\"dropped\":%" PRIu64 ",\"errors\":%" PRIu64
            ",\"cycle_records\":%" PRIu64 ",\"cycle_dropped\":%" PRIu64 "}\n",
            trace->device_id, trace->count, trace->dropped, trace->errors,
            cycle_count, cycle_dropped) < 0) {
        failed = true;
    }
    if (fflush(output) != 0) {
        failed = true;
    }
    if (!failed && fsync(fileno(output)) != 0) {
        failed = true;
    }
    if (fclose(output) != 0) {
        failed = true;
    }
```

两个计数不能相加后只核对一个总数，否则可能掩盖某类记录缺失。单卡原子 rename 只保护该卡文件，六卡集合仍由 expect-devices 验证。正式 exporter 还要检查配对不完整项，零丢弃不是完整性的替代。把 Chrome JSON 导入 Perfetto 不会补出本章没有采样的阶段。

### 时钟域、官方参照与最后的验收边界

[Perfetto 的 clock synchronization 文档](https://perfetto.dev/docs/concepts/clock-sync)要求明确时钟快照，才能将不同 clock domain 映射到统一坐标。U44 的 Copy begin/end 同属 host_ns 域，因而可以在该域内比较顺序与时长。virtual_ns、guest_tick 与模型周期分别保留自身单位；跨域分析须先增加标定记录。

`timeline.json` 使用可由 Perfetto 导入的 Chrome JSON 外部格式。横条展示 exporter 组织的事件；上游时间来源仍须由原始记录核对。U44 的证据链是：BO Transfer ticket 与偶数 stamp 稳定快照相符；五条 v1 行保留同一身份；逐卡 summary 与正式 exporter 的 lossless、complete、设备数门禁通过。Ring 和 Fence 的派生界限保持派生标注，独立采样区间则保留其原始 begin/end。

官方资料：[Linux CoreSight](https://docs.kernel.org/trace/coresight/index.html)、[Perfetto 时钟同步](https://perfetto.dev/docs/concepts/clock-sync)、[Perfetto 外部格式](https://perfetto.dev/docs/getting-started/other-formats)、[NVIDIA Nsight Compute Profiling Guide](https://docs.nvidia.com/nsight-compute/ProfilingGuide/index.html)。

[U45](45-cycle-tracing.md) 沿用逐卡身份与正式 exporter，但改在 RV32 解释器的真实 Worker/Warp 状态转换点记录模型周期。U44 的 host_ns Copy begin/end 与派生 Ring/Fence 边界仍保留原标签，不能同 U45 的 `gpu_cycle` 直接相减；两个观察层共同定位外部完成顺序和内部依赖等待。
