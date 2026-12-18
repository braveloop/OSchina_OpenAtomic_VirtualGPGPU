#!/usr/bin/env python3
"""Convert per-device GPGPU NDJSON captures to Chrome/Perfetto JSON."""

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
}
CYCLE_U32 = {
    "version", "device_id", "reset_generation", "context_id",
    "node_index", "worker_id", "warp_id", "slot_id", "pc", "insn",
    "lane_mask",
}


def unsigned(item: dict, field: str) -> bool:
    return type(item.get(field)) is int and item[field] >= 0


def validate_record(item: dict, location: str) -> str:
    if not isinstance(item, dict):
        raise ValueError(f"{location}: expected JSON object")
    if item.get("summary") is True:
        fields = set(item) - {"model_clock_hz"}
        if fields != {"summary", "device_id", "records", "dropped", "errors"} \
                and fields != {"summary", "device_id", "records", "dropped", "errors", "cycle_records", "cycle_dropped"}:
            raise ValueError(f"{location}: invalid summary fields")
        if not all(unsigned(item, field) and item[field] <=
                   (0xffffffff if field in ("device_id", "model_clock_hz") else
                    0xffffffffffffffff)
                   for field in item if field != "summary"):
            raise ValueError(f"{location}: invalid summary integer")
        if "model_clock_hz" in item and not item["model_clock_hz"]:
            raise ValueError(f"{location}: invalid model clock frequency")
        return "summary"
    if item.get("version") == 2:
        if set(item) != CYCLE_FIELDS or item.get("record_type") != "cycle" or \
                item.get("event") not in CYCLE_EVENTS or \
                not all(unsigned(item, field) for field in CYCLE_FIELDS -
                        {"record_type", "event"}) or \
                item["cycle_end"] < item["cycle_begin"] or \
                item["worker_id"] >= 9 or item["slot_id"] >= 32 or \
                any(item[field] > 0xffffffff for field in CYCLE_U32) or \
                any(item[field] > 0xffffffffffffffff for field in
                    CYCLE_FIELDS - CYCLE_U32 - {"record_type", "event"}):
            raise ValueError(f"{location}: invalid cycle trace record")
        return "cycle"
    if item.get("version") != 1:
        raise ValueError(f"{location}: unknown trace version")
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
    return records, summaries, cycles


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


def analyze_cycles(cycles: list[dict], incomplete: list[dict],
                   model_hz: dict[int, int]) -> dict:
    grouped: dict[tuple[int, ...], list[dict]] = defaultdict(list)
    identity = ("device_id", "reset_generation", "context_id",
                "dispatch_id", "work_id", "seqno", "node_index",
                "kernel_epoch")
    for item in cycles:
        grouped[tuple(item[field] for field in identity)].append(item)
    kernels = []
    for key, records in sorted(grouped.items()):
        summary = dict(zip(identity, key))
        frequency = model_hz.get(summary["device_id"])
        summary["model_clock_hz"] = frequency
        workers: dict[int, dict] = defaultdict(
            lambda: {"issues": 0, "active_lanes": 0,
                     "scoreboard_stall_cycles": 0,
                     "load_full_stall_cycles": 0, "idle_cycles": 0,
                     "resident_peak": 0, "model_cycles": 0})
        warps: dict[tuple[int, int, int], dict] = defaultdict(
            lambda: {"issues": 0, "active_lanes": 0})
        pcs: dict[int, dict] = defaultdict(
            lambda: {"issues": 0, "active_lanes": 0,
                     "compute_issues": 0, "memory_issues": 0,
                     "other_issues": 0,
                     "scoreboard_stall_cycles": 0,
                     "load_full_stall_cycles": 0})
        resident = defaultdict(int)
        pending_loads: dict[tuple[int, int, int, int], list[int]] = \
            defaultdict(list)
        pending_faults: dict[tuple[int, int, int], list[int]] = \
            defaultdict(list)
        load_latencies = []
        fault_host_ns = []
        kernel_begin = kernel_end = 0
        cancelled = False
        worker_ended: set[int] = set()
        for item in records:
            event = item["event"]
            worker = item["worker_id"]
            clock = item["cycle_begin"]
            interval = item["cycle_end"] - clock
            if event == "kernel_begin":
                kernel_begin += 1
            elif event == "kernel_end":
                kernel_end += 1
                summary["model_cycles"] = clock
            elif event == "kernel_cancel":
                cancelled = True
            elif event == "worker_end":
                workers[worker]["model_cycles"] = clock
                worker_ended.add(worker)
            elif event == "issue":
                lanes = item["lane_mask"].bit_count()
                workers[worker]["issues"] += 1
                workers[worker]["active_lanes"] += lanes
                warp = (worker, item["warp_id"], item["slot_generation"])
                warps[warp]["issues"] += 1
                warps[warp]["active_lanes"] += lanes
                pc = pcs[item["pc"]]
                pc["issues"] += 1
                pc["active_lanes"] += lanes
                pc["insn"] = item["insn"]
                opcode = item["insn"] & 0x7f
                if opcode in (0x03, 0x07, 0x23, 0x27):
                    kind = "memory_issues"
                elif opcode in (0x13, 0x33, 0x53):
                    kind = "compute_issues"
                else:
                    kind = "other_issues"
                pc[kind] += 1
            elif event in ("scoreboard_wait", "load_full_wait", "idle"):
                field = {"scoreboard_wait": "scoreboard_stall_cycles",
                         "load_full_wait": "load_full_stall_cycles",
                         "idle": "idle_cycles"}[event]
                workers[worker][field] += interval
                if event != "idle":
                    pcs[item["pc"]][field] += interval
                    pcs[item["pc"]]["insn"] = item["insn"]
            elif event == "resident":
                resident[worker] += 1
                workers[worker]["resident_peak"] = max(
                    workers[worker]["resident_peak"], resident[worker])
            elif event == "retire":
                resident[worker] -= 1
                if resident[worker] < 0:
                    incomplete.append({**summary, "name": "Cycle resident",
                                       "reason": "retire without resident"})
            elif event == "load_issue":
                load_key = (worker, item["slot_id"],
                            item["slot_generation"], item["pc"])
                pending_loads[load_key].append(clock)
            elif event == "load_complete":
                load_key = (worker, item["slot_id"],
                            item["slot_generation"], item["pc"])
                if pending_loads[load_key]:
                    load_latencies.append(clock - pending_loads[load_key].pop(0))
                else:
                    incomplete.append({**summary, "name": "Cycle load",
                                       "reason": "completion without issue"})
            elif event == "fault_wait":
                fault_key = (worker, item["slot_id"],
                             item["slot_generation"])
                pending_faults[fault_key].append(item["host_ns"])
            elif event in ("fault_resume", "fault_abort"):
                fault_key = (worker, item["slot_id"],
                             item["slot_generation"])
                if pending_faults[fault_key]:
                    begin_ns = pending_faults[fault_key].pop(0)
                    if item["host_ns"] < begin_ns:
                        incomplete.append({**summary, "name": "Cycle fault",
                                           "reason": "host clock reversed"})
                    else:
                        fault_host_ns.append(item["host_ns"] - begin_ns)
                else:
                    incomplete.append({**summary, "name": "Cycle fault",
                                       "reason": "terminal without wait"})
        if kernel_begin and not (kernel_end or cancelled):
            incomplete.append({**summary, "name": "Cycle kernel",
                               "reason": "missing terminal"})
        if kernel_begin > 1 or kernel_end > 1:
            incomplete.append({**summary, "name": "Cycle kernel",
                               "reason": "duplicate begin or end"})
        if any(count for count in resident.values()) and not cancelled:
            incomplete.append({**summary, "name": "Cycle resident",
                               "reason": "resident not retired"})
        if any(queue for queue in pending_loads.values()) and not cancelled:
            incomplete.append({**summary, "name": "Cycle load",
                               "reason": "issue not completed"})
        if any(queue for queue in pending_faults.values()) and not cancelled:
            incomplete.append({**summary, "name": "Cycle fault",
                               "reason": "wait not resumed"})
        summary["cancelled"] = cancelled
        total_issues = sum(pc["issues"] for pc in pcs.values())
        total_lanes = sum(pc["active_lanes"] for pc in pcs.values())
        summary["issue_mix"] = {
            "issues": total_issues,
            "compute_issues": sum(pc["compute_issues"] for pc in pcs.values()),
            "memory_issues": sum(pc["memory_issues"] for pc in pcs.values()),
            "other_issues": sum(pc["other_issues"] for pc in pcs.values()),
            "active_lane_ratio": total_lanes / (32 * total_issues)
                                 if total_issues else 0,
        }
        summary["workers"] = [
            {"worker_id": worker, **values,
             "model_clock_hz": frequency,
             "model_duration_ns": values["model_cycles"] * 1_000_000_000
                                  // frequency if frequency and
                                  worker in worker_ended else None,
             "active_lane_ratio": values["active_lanes"] /
                                  (32 * values["issues"])
                                  if values["issues"] else 0}
            for worker, values in sorted(workers.items())]
        summary["model_duration_ns"] = (
            summary["model_cycles"] * 1_000_000_000 // frequency
            if frequency and "model_cycles" in summary else None)
        summary["warps"] = [
            {"worker_id": worker, "warp_id": warp,
             "slot_generation": generation, **values,
             "active_lane_ratio": values["active_lanes"] /
                                  (32 * values["issues"])
                                  if values["issues"] else 0}
            for (worker, warp, generation), values in sorted(warps.items())]
        summary["pcs"] = [
            {"pc": pc, **values,
             "active_lane_ratio": values["active_lanes"] /
                                  (32 * values["issues"])
                                  if values["issues"] else 0}
            for pc, values in sorted(pcs.items())]
        summary["hot_stall_pcs"] = [
            {"pc": pc, "scoreboard_stall_cycles": values[
                "scoreboard_stall_cycles"], "load_full_stall_cycles":
                values["load_full_stall_cycles"]}
            for pc, values in sorted(
                pcs.items(),
                key=lambda pair: -(
                    pair[1]["scoreboard_stall_cycles"] +
                    pair[1]["load_full_stall_cycles"]))[:10]
            if values["scoreboard_stall_cycles"] or
               values["load_full_stall_cycles"]]
        summary["global_load_latency_cycles"] = {
            "samples": len(load_latencies),
            "sum": sum(load_latencies),
            "max": max(load_latencies, default=0),
        }
        summary["fault_host_wait_ns"] = {
            "samples": len(fault_host_ns),
            "sum": sum(fault_host_ns),
            "max": max(fault_host_ns, default=0),
        }
        kernels.append(summary)
    return {"clock": "kernel-local RV32 worker model cycles",
            "kernels": kernels}


def export(records: list[dict], summaries: list[dict],
           cycles: list[dict] | None = None) -> dict:
    cycles = cycles or []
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
        if seqno and stage in (4, 5, 6, 7, 15):
            by_engine[(device, generation, engine, seqno, node)].append(record)
        if dispatch and stage in (13, 14):
            by_migration[(device, generation, dispatch, work,
                          record.get("migration", 0))].append(record)
        if stage == 8:
            irq_by_engine[(device, engine)].append(record)
            completion_by_engine[(device, engine)].append(record)
        elif stage == 17:
            completion_by_engine[(device, engine)].append(record)

    for record in cycles:
        events.append({
            "pid": record["device_id"] + 1,
            "tid": 1_000_000 + record["worker_id"],
            "ts": record["host_ns"] / 1000.0,
            "ph": "i", "s": "t",
            "name": record["event"],
            "cat": "rv32-model-cycle",
            "args": {key: value for key, value in record.items()
                     if key not in ("version", "record_type", "event")},
        })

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
    model_hz = {item["device_id"]: item["model_clock_hz"]
                for item in summaries if "model_clock_hz" in item}
    cycle_analysis = analyze_cycles(cycles, incomplete, model_hz)
    integrity = {
        "devices": devices,
        "records": len(records),
        "dropped": dropped,
        "errors": errors,
        "cycle_records": len(cycles),
        "cycle_dropped": cycle_dropped,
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
            "guest_tick": "guest timer ticks",
            "gpu_cycle": "RV32 model only when cycle_valid is true",
        },
    }
    events.sort(key=lambda item: (item["ts"], item["pid"], item["tid"]))
    return {"traceEvents": events, "cycleEvents": cycles,
            "displayTimeUnit": "us",
            "metadata": {"gpgpu_capture": integrity,
                         "gpgpu_cycle_analysis": cycle_analysis}}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("inputs", nargs="+")
    parser.add_argument("-o", "--output", required=True)
    parser.add_argument("--expect-devices", type=int)
    parser.add_argument("--linux", action="store_true",
                        help="Linux guest uses monotonic nanoseconds for guest_tick")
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
    if options.linux:
        capture["clock_domains"]["guest_tick"] = "Linux ktime_get_ns at guest record creation"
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
              f"scoreboard_cycles={sum(worker['scoreboard_stall_cycles'] for kernel in kernels for worker in kernel['workers'])} "
              f"load_full_cycles={sum(worker['load_full_stall_cycles'] for kernel in kernels for worker in kernel['workers'])} "
              f"idle_cycles={sum(worker['idle_cycles'] for kernel in kernels for worker in kernel['workers'])}")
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
