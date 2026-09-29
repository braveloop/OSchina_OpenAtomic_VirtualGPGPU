#!/usr/bin/env python3
"""Convert per-device RVOS GPGPU NDJSON captures to Chrome/Perfetto JSON."""

from __future__ import annotations

import argparse
import glob
import json
import sys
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


def load(paths: list[str]) -> tuple[list[dict], list[dict]]:
    records: list[dict] = []
    summaries: list[dict] = []
    for pattern in paths:
        matches = sorted(glob.glob(pattern))
        if not matches:
            raise ValueError(f"no input matches {pattern}")
        for name in matches:
            with Path(name).open(encoding="utf-8") as stream:
                for line_number, line in enumerate(stream, 1):
                    try:
                        item = json.loads(line)
                    except json.JSONDecodeError as error:
                        raise ValueError(f"{name}:{line_number}: {error}") from error
                    if item.get("summary"):
                        summaries.append(item)
                    else:
                        if item.get("version") != 1 or item.get("stage") not in STAGES:
                            raise ValueError(f"{name}:{line_number}: invalid trace record")
                        records.append(item)
    records.sort(key=lambda item: (item["host_ns"], item["device_id"]))
    return records, summaries


def args_for(record: dict) -> dict:
    keys = (
        "device_id", "context_id", "stream_id", "dispatch_id", "seqno",
        "engine_id", "work_kind", "reset_generation", "task_id", "work_id",
        "node_index", "opcode", "status", "fault", "migration", "guest_tick",
        "virtual_ns", "cycle_valid", "gpu_cycle", "payload",
    )
    return {key: record.get(key, 0) for key in keys}


def complete_event(name: str, category: str, begin: dict, end: dict,
                   lane: int, incomplete: list[dict]) -> dict | None:
    duration = end["host_ns"] - begin["host_ns"]
    if duration < 0:
        incomplete.append({"name": name, "reason": "negative duration",
                           "dispatch_id": begin.get("dispatch_id", 0)})
        return None
    merged = args_for(begin)
    merged["end_status"] = end.get("status", 0)
    merged["end_task_id"] = end.get("task_id", 0)
    merged["end_work_id"] = end.get("work_id", 0)
    return {
        "pid": begin["device_id"] + 1,
        "tid": lane,
        "ts": begin["host_ns"] / 1000.0,
        "dur": duration / 1000.0,
        "ph": "X",
        "name": name,
        "cat": category,
        "args": merged,
    }


def dispatch_lane(dispatch: int, phase: int) -> int:
    return phase * 1_000_000_000 + dispatch


def work_lane(dispatch: int, work: int, phase: int) -> int:
    return phase * 1_000_000_000 + dispatch * 100_000 + work % 100_000


def engine_lane(engine: int, seqno: int, node: int, phase: int) -> int:
    return (phase * 1_000_000_000_000 + engine * 100_000_000_000 +
            seqno * 100 + node)


def export(records: list[dict], summaries: list[dict]) -> dict:
    events: list[dict] = []
    engine_intervals: list[dict] = []
    incomplete: list[dict] = []
    by_dispatch: dict[tuple[int, int, int], list[dict]] = defaultdict(list)
    by_work: dict[tuple[int, int, int, int], list[dict]] = defaultdict(list)
    by_engine: dict[tuple[int, int, int, int, int], list[dict]] = \
        defaultdict(list)
    by_migration: dict[tuple[int, int, int, int, int], list[dict]] = \
        defaultdict(list)
    completion_by_engine: dict[tuple[int, int], list[dict]] = \
        defaultdict(list)
    irq_by_engine: dict[tuple[int, int], list[dict]] = defaultdict(list)

    for record in records:
        stage = record["stage"]
        device = record["device_id"]
        dispatch = record.get("dispatch_id", 0)
        events.append({
            "pid": device + 1,
            "tid": 900000 + stage,
            "ts": record["host_ns"] / 1000.0,
            "ph": "i",
            "s": "t",
            "name": STAGES[stage],
            "cat": "raw",
            "args": args_for(record),
        })
        generation = record.get("reset_generation", 0)
        work = record.get("work_id", 0)
        node = record.get("node_index", 0)
        seqno = record.get("seqno", 0)
        engine = record.get("engine_id", 0)
        if dispatch:
            by_dispatch[(device, generation, dispatch)].append(record)
            if work:
                by_work[(device, generation, dispatch, work)].append(record)
        elif stage in (1, 2, 3, 4, 5, 6, 7, 10, 11, 12, 13, 14):
            incomplete.append({"device_id": device, "stage": stage,
                               "name": STAGES[stage],
                               "reason": "missing dispatch binding"})
        if seqno and stage in (4, 5, 6, 15):
            by_engine[(device, generation, engine, seqno, node)].append(record)
        if dispatch and stage in (13, 14):
            by_migration[(device, generation, dispatch, work,
                          record.get("migration", 0))].append(record)
        if stage == 8:
            irq_by_engine[(device, engine)].append(record)
            completion_by_engine[(device, engine)].append(record)
        elif stage == 17:
            completion_by_engine[(device, engine)].append(record)

    def first_after(items: list[dict], stage: int, timestamp: int) -> dict | None:
        return next((item for item in items
                     if item["stage"] == stage and
                     item["host_ns"] >= timestamp), None)

    for (device, generation, dispatch), group in by_dispatch.items():
        by_stage: dict[int, list[dict]] = defaultdict(list)
        for record in group:
            by_stage[record["stage"]].append(record)

        for runtime in by_stage[1]:
            kmd = first_after(group, 2, runtime["host_ns"])
            if not kmd:
                incomplete.append({"device_id": device,
                                   "reset_generation": generation,
                                   "dispatch_id": dispatch,
                                   "name": "Runtime to KMD",
                                   "reason": "missing KMD receive"})
                continue
            event = complete_event("Runtime to KMD", "runtime", runtime,
                                   kmd, dispatch_lane(dispatch, 1), incomplete)
            if event:
                events.append(event)

        for enqueue in by_stage[3]:
            kmds = [item for item in by_stage[2]
                    if item["host_ns"] <= enqueue["host_ns"]]
            kmd = kmds[-1] if kmds else None
            if kmd:
                event = complete_event("KMD preparation", "kmd", kmd,
                                       enqueue,
                                       work_lane(dispatch,
                                                 enqueue.get("work_id", 0), 2),
                                       incomplete)
                if event:
                    events.append(event)
            elif not by_stage[16]:
                incomplete.append({"device_id": device,
                                   "reset_generation": generation,
                                   "dispatch_id": dispatch,
                                   "name": "KMD preparation",
                                   "reason": "missing KMD receive"})

        fences = by_stage[7]
        for fence in fences:
            if fence.get("payload", 0) & (1 << 29):
                continue
            engine = fence.get("engine_id", 0)
            observed = next((item for item in
                             completion_by_engine[(device, engine)]
                             if item["host_ns"] >= fence["host_ns"] and
                             item.get("reset_generation", 0) == generation and
                             item.get("seqno", 0) >= fence.get("seqno", 0)),
                            None)
            if observed:
                event = complete_event("Fence notification", "completion",
                                       fence, observed,
                                       work_lane(dispatch,
                                                 fence.get("work_id", 0), 8),
                                       incomplete)
                if event:
                    events.append(event)
            elif not (fence.get("status", 0) < 0):
                incomplete.append({"device_id": device,
                                   "dispatch_id": dispatch,
                                   "name": "Fence notification",
                                   "reason": "missing completion watermark"})

        for ready in by_stage[9]:
            engine = ready.get("engine_id", 0)
            irq = next((item for item in reversed(
                        irq_by_engine[(device, engine)])
                        if item["host_ns"] <= ready["host_ns"] and
                        item.get("reset_generation", 0) == generation and
                        item.get("seqno", 0) >= ready.get("seqno", 0)), None)
            if irq:
                event = complete_event("IRQ to Ready", "scheduler", irq,
                                       ready,
                                       work_lane(dispatch,
                                                 ready.get("work_id", 0), 9),
                                       incomplete)
                if event:
                    events.append(event)
            else:
                incomplete.append({"device_id": device,
                                   "reset_generation": generation,
                                   "dispatch_id": dispatch,
                                   "task_id": ready.get("task_id", 0),
                                   "name": "IRQ to Ready",
                                   "reason": "missing IRQ watermark"})

    for key, group in by_migration.items():
        device, generation, dispatch, work, migration = key
        begins = sorted((item for item in group if item["stage"] == 13),
                        key=lambda item: item["host_ns"])
        ends = sorted((item for item in group if item["stage"] == 14),
                      key=lambda item: item["host_ns"])
        used_ends: set[int] = set()
        for begin in begins:
            match = next(((index, item) for index, item in enumerate(ends)
                          if index not in used_ends and
                          item["host_ns"] >= begin["host_ns"]), None)
            if not match:
                incomplete.append({"device_id": device,
                                   "reset_generation": generation,
                                   "dispatch_id": dispatch,
                                   "work_id": work,
                                   "migration": migration,
                                   "name": "Managed migration",
                                   "reason": "missing end"})
                continue
            index, end = match
            used_ends.add(index)
            event = complete_event("Managed migration", "migration",
                                   begin, end,
                                   work_lane(dispatch, work, 7), incomplete)
            if event:
                events.append(event)
        for index, end in enumerate(ends):
            if index not in used_ends:
                incomplete.append({"device_id": device,
                                   "reset_generation": generation,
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
            else:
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
    devices = sorted({item["device_id"] for item in records} |
                     {item["device_id"] for item in summaries})
    rv32_copy_overlaps = []
    host_fast_copy_overlaps = []
    copy_intervals = [item for item in engine_intervals
                      if item["work_kind"] == 1]
    rv32_intervals = [item for item in engine_intervals
                      if item["work_kind"] == 2]
    host_fast_intervals = [item for item in engine_intervals
                           if item["work_kind"] == 3]
    for copy in copy_intervals:
        for compute in rv32_intervals:
            if (copy["device_id"] != compute["device_id"] or
                    copy["context_id"] != compute["context_id"] or
                    copy["reset_generation"] !=
                    compute["reset_generation"]):
                continue
            begin_ns = max(copy["begin_ns"], compute["begin_ns"])
            end_ns = min(copy["end_ns"], compute["end_ns"])
            if begin_ns < end_ns:
                rv32_copy_overlaps.append({
                    "device_id": copy["device_id"],
                    "context_id": copy["context_id"],
                    "reset_generation": copy["reset_generation"],
                    "duration_ns": end_ns - begin_ns,
                })
        for compute in host_fast_intervals:
            if (copy["device_id"] != compute["device_id"] or
                    copy["context_id"] != compute["context_id"] or
                    copy["reset_generation"] !=
                    compute["reset_generation"]):
                continue
            begin_ns = max(copy["begin_ns"], compute["begin_ns"])
            end_ns = min(copy["end_ns"], compute["end_ns"])
            if begin_ns < end_ns:
                host_fast_copy_overlaps.append({
                    "device_id": copy["device_id"],
                    "context_id": copy["context_id"],
                    "reset_generation": copy["reset_generation"],
                    "duration_ns": end_ns - begin_ns,
                })
    integrity = {
        "devices": devices,
        "records": len(records),
        "dropped": dropped,
        "errors": errors,
        "incomplete": incomplete,
        "rv32_copy_overlap_count": len(rv32_copy_overlaps),
        "rv32_copy_overlap_max_ns": max(
            (item["duration_ns"] for item in rv32_copy_overlaps), default=0),
        "host_fast_copy_overlap_count": len(host_fast_copy_overlaps),
        "host_fast_copy_overlap_max_ns": max(
            (item["duration_ns"] for item in host_fast_copy_overlaps),
            default=0),
        "clock_domains": {
            "host_ns": "monotonic wall duration",
            "virtual_ns": "QEMU virtual time",
            "guest_tick": "RVOS mtime tick",
            "gpu_cycle": "RV32 model only when cycle_valid is true",
        },
    }
    events.sort(key=lambda item: (item["ts"], item["pid"], item["tid"]))
    return {"traceEvents": events, "displayTimeUnit": "us",
            "metadata": {"gpgpu_capture": integrity}}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("inputs", nargs="+")
    parser.add_argument("-o", "--output", required=True)
    parser.add_argument("--expect-devices", type=int)
    parser.add_argument("--require-lossless", action="store_true")
    parser.add_argument("--require-complete", action="store_true")
    parser.add_argument("--require-rv32-copy-overlap", action="store_true")
    parser.add_argument("--require-host-fast-copy-overlap",
                        action="store_true")
    options = parser.parse_args()
    try:
        records, summaries = load(options.inputs)
        result = export(records, summaries)
    except (OSError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    capture = result["metadata"]["gpgpu_capture"]
    if options.expect_devices is not None and \
            len(capture["devices"]) != options.expect_devices:
        print("ERROR: unexpected trace device count", file=sys.stderr)
        return 1
    if options.require_lossless and (capture["dropped"] or capture["errors"]):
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
    with Path(options.output).open("w", encoding="utf-8") as stream:
        json.dump(result, stream, separators=(",", ":"))
        stream.write("\n")
    print(f"GPU_TRACE_PASS devices={len(capture['devices'])} "
          f"dropped={capture['dropped']}")
    print(f"GPU_TRACE_SUMMARY records={capture['records']} "
          f"errors={capture['errors']} "
          f"incomplete={len(capture['incomplete'])}")
    if options.require_rv32_copy_overlap:
        print("GPU_TRACE_OVERLAP_PASS "
              f"pairs={capture['rv32_copy_overlap_count']} "
              f"max_ns={capture['rv32_copy_overlap_max_ns']}")
    if options.require_host_fast_copy_overlap:
        print("GPU_TRACE_HOST_FAST_OVERLAP_PASS "
              f"pairs={capture['host_fast_copy_overlap_count']} "
              f"max_ns={capture['host_fast_copy_overlap_max_ns']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
