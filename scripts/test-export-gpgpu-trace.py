#!/usr/bin/env python3
"""Exact keyed-matching fixtures for the GPGPU trace exporter."""

import json
import subprocess
import tempfile
from pathlib import Path


EXPORTER = Path(__file__).with_name("export-gpgpu-trace.py")


def record(stage: int, host_ns: int, **changes: int) -> dict:
    row = {
        "version": 1, "stage": stage, "work_kind": 2, "status": 0,
        "device_id": 0, "context_id": 1, "stream_id": 2,
        "dispatch_id": 7, "seqno": 0, "engine_id": 0,
        "reset_generation": 1, "task_id": 3, "work_id": 0,
        "node_index": 0, "opcode": 1, "fault": 0, "migration": 0,
        "guest_tick": host_ns // 10, "host_ns": host_ns,
        "virtual_ns": host_ns // 2, "cycle_valid": 0,
        "gpu_cycle": 0, "payload": 0,
    }
    row.update(changes)
    if "cycle_valid" not in changes and row["work_kind"] == 2 and \
            stage == 6:
        row["cycle_valid"] = 1
        row["gpu_cycle"] = host_ns // 100
    return row


def append_dispatch(rows: list[dict], *, base: int, dispatch: int,
                    work: int, seqno: int, generation: int = 1,
                    task: int = 3, node: int = 0, opcode: int = 1,
                    runtime: bool = True, engine_id: int = 0,
                    work_kind: int = 2, polled: bool = False) -> None:
    common = {"dispatch_id": dispatch, "reset_generation": generation,
              "task_id": task, "engine_id": engine_id,
              "work_kind": work_kind}
    if runtime:
        rows.append(record(1, base, **common))
    rows.append(record(2, base + 1_000, **common))
    rows.append(record(3, base + 2_000, work_id=work, node_index=node,
                       opcode=opcode, **common))
    rows.append(record(16, base + 2_500, **common))
    engine = {**common, "work_id": work, "seqno": seqno,
              "node_index": node, "opcode": opcode}
    rows.append(record(4, base + 3_000, **engine))
    rows.append(record(5, base + 4_000, **engine))
    rows.append(record(6, base + 5_000, **engine))
    rows.append(record(7, base + 6_000, **engine))
    rows.append(record(17 if polled else 8, base + 7_000,
                       dispatch_id=0, seqno=seqno,
                       reset_generation=generation, task_id=0,
                       context_id=0, stream_id=0, work_id=0,
                       engine_id=engine_id, work_kind=work_kind))
    if not polled:
        rows.append(record(9, base + 8_000, **engine))


def append_graph(rows: list[dict], *, base: int, dispatch: int,
                 seqno: int, generation: int, resident: bool) -> None:
    common = {"dispatch_id": dispatch, "reset_generation": generation,
              "task_id": 11}
    rows.append(record(1, base, **common))
    rows.append(record(2, base + 1_000, **common))
    for offset, (work, node, opcode) in enumerate(((101, 5, 1),
                                                   (102, 6, 4))):
        rows.append(record(3, base + 2_000 + offset * 100,
                           work_id=work, node_index=node, opcode=opcode,
                           **common))
    rows.append(record(16, base + 2_500, **common))
    # One indirect outer descriptor carries the launch identity. Typed node
    # bindings use payload=1 and share its seqno.
    rows.append(record(4, base + 3_000, seqno=seqno, opcode=5,
                       work_kind=0,
                       work_id=0, node_index=5 if resident else 0, **common))
    for offset, (work, node, opcode) in enumerate(((101, 5, 1),
                                                   (102, 6, 4))):
        identity = {**common, "work_id": work, "node_index": node,
                    "opcode": opcode, "seqno": seqno}
        start = base + 3_100 + offset * 2_000
        rows.append(record(4, start, payload=1, **identity))
        rows.append(record(5, start + 500, **identity))
        rows.append(record(6, start + 1_000, **identity))
    fence = {**common, "seqno": seqno, "opcode": 5, "work_id": 0,
             "work_kind": 0,
             "node_index": 5 if resident else 0}
    rows.append(record(7, base + 7_500, **fence))
    rows.append(record(8, base + 8_000, dispatch_id=0, seqno=seqno,
                       reset_generation=generation, task_id=0,
                       context_id=0, stream_id=0, work_id=0))
    rows.append(record(9, base + 8_500, **fence))


def run_export(source: Path, output: Path, *options: str,
               success: bool = True) -> subprocess.CompletedProcess:
    result = subprocess.run([str(EXPORTER), str(source), "-o", str(output),
                             *options], text=True, capture_output=True)
    assert (result.returncode == 0) == success, (result.stdout, result.stderr)
    return result


def cycle(event: str, clock: int, **changes: int) -> dict:
    row = {
        "version": 2, "record_type": "cycle", "event": event,
        "device_id": 0, "reset_generation": 1, "context_id": 1,
        "dispatch_id": 7, "work_id": 9, "seqno": 4, "node_index": 0,
        "kernel_epoch": 1, "worker_id": 0, "warp_id": 0, "slot_id": 0,
        "slot_generation": 1, "cycle_begin": clock,
        "cycle_end": clock, "pc": 0x1000, "insn": 0x13,
        "host_ns": 1_000 + clock, "lane_mask": 0xffffffff,
    }
    row.update(changes)
    return row


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    source = root / "device.ndjson"
    output = root / "trace.json"
    rows: list[dict] = []

    append_dispatch(rows, base=1_000, dispatch=7, work=9, seqno=4)
    # Independent engines may legally use the same seqno. Their engine key
    # must keep the intervals separate and preserve the real overlap.
    append_dispatch(rows, base=1_500, dispatch=8, work=19, seqno=4,
                    opcode=2, engine_id=1, work_kind=1, polled=True)
    for row in rows:
        if row.get("dispatch_id") == 8 and row["stage"] == 6:
            row["host_ns"] = 12_000
        elif row.get("dispatch_id") == 8 and row["stage"] == 7:
            row["host_ns"] = 12_500
        elif (row.get("dispatch_id") == 0 and row["stage"] == 17 and
              row.get("engine_id") == 1):
            row["host_ns"] = 13_000
    append_dispatch(rows, base=6_500, dispatch=9, work=29, seqno=5,
                    opcode=1, engine_id=0, work_kind=3)
    append_graph(rows, base=20_000, dispatch=20, seqno=30,
                 generation=1, resident=False)
    append_graph(rows, base=40_000, dispatch=21, seqno=31,
                 generation=1, resident=True)
    # The same dispatch and seqno in another reset generation must not pair
    # with generation 1.
    append_dispatch(rows, base=60_000, dispatch=7, work=10, seqno=4,
                    generation=2, task=42)
    # A CPU-fault D2H migration is KMD-originated but still has a nonzero,
    # task-owned logical dispatch.
    migration = {"dispatch_id": 90, "reset_generation": 2,
                 "task_id": 42, "work_id": 55, "work_kind": 5,
                 "migration": 2, "cycle_valid": 0}
    rows.append(record(2, 80_000, **migration))
    rows.append(record(13, 81_000, **migration))
    rows.append(record(14, 82_000, **migration))
    cancelled = {"dispatch_id": 91, "reset_generation": 3,
                 "task_id": 42, "work_id": 56}
    rows.append(record(2, 83_000, **cancelled))
    rows.append(record(3, 84_000, **cancelled))
    rows.append(record(4, 85_000, seqno=70, **cancelled))
    rows.append(record(15, 86_000, status=-1, seqno=70, **cancelled))
    timeline_count = len(rows)
    cycle_rows = [
        cycle("kernel_begin", 0, worker_id=8),
        cycle("worker_begin", 0),
        cycle("resident", 0),
        cycle("load_issue", 1, cycle_end=2, pc=0x1004,
              insn=0x00002083),
        cycle("scoreboard_wait", 2, cycle_end=3),
        cycle("load_complete", 33, pc=0x1004, insn=0x00002083),
        cycle("issue", 34, cycle_end=35),
        cycle("idle", 3, cycle_end=33),
        cycle("fault_wait", 35, host_ns=50_000),
        cycle("fault_resume", 36, host_ns=55_000),
        cycle("fault_retry", 36),
        cycle("issue", 36, cycle_end=37, pc=0x1008,
              insn=0x00002083, lane_mask=0x0000ffff),
        cycle("retire", 37),
        cycle("worker_end", 37),
        cycle("kernel_end", 37, worker_id=8),
    ]
    rows.extend(cycle_rows)
    rows.append({"summary": True, "device_id": 0,
                 "records": timeline_count,
                 "cycle_records": len(cycle_rows),
                 "cycle_dropped": 0, "dropped": 0, "errors": 0})
    source.write_text("".join(json.dumps(row) + "\n" for row in rows),
                      encoding="utf-8")

    run_export(source, output, "--expect-devices", "1",
               "--require-lossless", "--require-complete",
               "--require-rv32-copy-overlap",
               "--require-host-fast-copy-overlap")
    result = json.loads(output.read_text(encoding="utf-8"))
    capture = result["metadata"]["gpgpu_capture"]
    assert capture["incomplete"] == []
    assert capture["cycle_records"] == len(cycle_rows)
    assert any(item["event"] == "load_issue" and
               item["cycle_begin"] == 1 for item in result["cycleEvents"])
    kernel = result["metadata"]["gpgpu_cycle_analysis"]["kernels"][0]
    assert kernel["model_clock_hz"] is None
    assert kernel["model_duration_ns"] is None
    assert kernel["issue_mix"]["issues"] == 2
    assert kernel["issue_mix"]["active_lane_ratio"] == 0.75
    assert kernel["workers"][0]["scoreboard_stall_cycles"] == 1
    assert kernel["workers"][0]["idle_cycles"] == 30
    assert kernel["hot_stall_pcs"][0]["pc"] == 0x1000
    assert kernel["global_load_latency_cycles"] == {
        "samples": 1, "sum": 32, "max": 32}
    assert kernel["fault_host_wait_ns"] == {
        "samples": 1, "sum": 5_000, "max": 5_000}
    original_events = result["traceEvents"]
    original_cycles = result["cycleEvents"]
    for frequency, duration in ((1_000_000_000, 37),
                                (500_000_000, 74)):
        rows[-1]["model_clock_hz"] = frequency
        source.write_text("".join(json.dumps(row) + "\n" for row in rows),
                          encoding="utf-8")
        run_export(source, output, "--expect-devices", "1")
        scaled = json.loads(output.read_text(encoding="utf-8"))
        scaled_kernel = scaled["metadata"]["gpgpu_cycle_analysis"]["kernels"][0]
        assert scaled_kernel["model_clock_hz"] == frequency
        assert scaled_kernel["model_duration_ns"] == duration
        assert scaled_kernel["workers"][0]["model_duration_ns"] == duration
        assert scaled["traceEvents"] == original_events
        assert scaled["cycleEvents"] == original_cycles
    del rows[-1]["model_clock_hz"]
    source.write_text("".join(json.dumps(row) + "\n" for row in rows),
                      encoding="utf-8")
    truncated = root / "truncated-cycle.ndjson"
    truncated_rows = cycle_rows[:2] + [cycle("issue", 1)] + [{
        "summary": True, "device_id": 0, "records": 0, "dropped": 0,
        "errors": 0, "cycle_records": 3, "cycle_dropped": 0,
        "model_clock_hz": 1_000_000_000,
    }]
    truncated.write_text("".join(json.dumps(row) + "\n"
                                 for row in truncated_rows), encoding="utf-8")
    truncated_output = root / "truncated-cycle.json"
    run_export(truncated, truncated_output)
    incomplete_kernel = json.loads(truncated_output.read_text(
        encoding="utf-8"))["metadata"]["gpgpu_cycle_analysis"]["kernels"][0]
    assert incomplete_kernel["model_duration_ns"] is None
    assert incomplete_kernel["workers"][0]["model_duration_ns"] is None
    assert not any(event["work_kind"] in (1, 3, 4, 5) and
                   event["cycle_valid"] for event in rows if
                   event.get("version") == 1)
    assert capture["rv32_copy_overlap_count"] == 1
    assert capture["rv32_copy_overlap_max_ns"] == 500
    assert capture["host_fast_copy_overlap_count"] == 1
    assert capture["host_fast_copy_overlap_max_ns"] == 1_000
    complete = [event for event in result["traceEvents"]
                if event["ph"] == "X"]
    assert any(event["name"] == "Runtime to KMD" and event["dur"] == 1.0
               for event in complete)
    assert any(event["name"] == "Queue wait" and event["dur"] == 1.0
               for event in complete)
    assert any(event["name"] == "Engine" and event["dur"] == 1.0
               for event in complete)
    assert any(event["name"] == "Managed migration" and
               event["args"]["dispatch_id"] == 90 and
               event["args"]["task_id"] == 42
               for event in complete)
    assert any(event["name"] == "IRQ to Ready" and
               event["args"]["end_task_id"] == 42 and
               event["args"]["end_status"] == 0
               for event in complete)
    tracks: dict[tuple[int, int], list[dict]] = {}
    for event in complete:
        tracks.setdefault((event["pid"], event["tid"]), []).append(event)
    for events in tracks.values():
        end = -1.0
        for event in sorted(events, key=lambda item: item["ts"]):
            assert event["ts"] >= end
            end = event["ts"] + event["dur"]

    malformed = root / "malformed.ndjson"
    malformed_output = root / "malformed.json"
    malformed_rows = [
        record(5, 1_000, dispatch_id=50, seqno=99, work_id=2),
        record(6, 2_000, dispatch_id=50, seqno=99, work_id=2),
        record(14, 3_000, dispatch_id=51, work_id=3, migration=2),
        record(3, 4_000, dispatch_id=0, work_id=4),
        {"summary": True, "device_id": 0, "records": 4,
         "dropped": 0, "errors": 0},
    ]
    malformed.write_text(
        "".join(json.dumps(row) + "\n" for row in malformed_rows),
        encoding="utf-8")
    run_export(malformed, malformed_output, "--require-complete",
               success=False)
    run_export(malformed, malformed_output, "--require-lossless")
    malformed_capture = json.loads(
        malformed_output.read_text(encoding="utf-8"))["metadata"][
            "gpgpu_capture"]
    assert len(malformed_capture["incomplete"]) >= 3

    loss = root / "loss.ndjson"
    loss.write_text(json.dumps({"summary": True, "device_id": 0,
                                "records": 0, "dropped": 1,
                                "errors": 0}) + "\n", encoding="utf-8")
    run_export(loss, root / "loss.json", "--require-lossless",
               success=False)

    def reject(name: str, bad_rows: list[dict], *flags: str) -> None:
        path = root / (name + ".ndjson")
        target = root / (name + ".json")
        path.write_text("".join(json.dumps(row) + "\n" for row in bad_rows),
                        encoding="utf-8")
        run_export(path, target, *flags, success=False)
        assert not target.exists(), name

    complete_summary = {"summary": True, "device_id": 0,
                        "records": 1, "dropped": 0, "errors": 0}
    reject("summary-count", [record(1, 1), {**complete_summary,
                                             "records": 2}])
    for bad_frequency in (0, -1, True, 1 << 32, "1000000000"):
        reject(f"model-frequency-{str(bad_frequency).lower()}",
               [record(1, 1),
                {**complete_summary, "model_clock_hz": bad_frequency}])
    reject("missing-summary", [record(1, 1)])
    reject("duplicate-summary", [record(1, 1), complete_summary,
                                 complete_summary])
    reject("mixed-device", [record(1, 1), record(2, 2, device_id=1),
                            {**complete_summary, "records": 2}])
    reject("bool-integer", [record(1, 1, seqno=True), complete_summary])
    reject("uint32-overflow", [record(1, 1, engine_id=1 << 32),
                               complete_summary])
    reject("unknown-version", [record(1, 1, version=3),
                               complete_summary])
    reject("host-fast-cycle", [record(5, 1, work_kind=3, cycle_valid=1,
                                      gpu_cycle=1), complete_summary])
    reject("cycle-clock-reverse", [cycle("issue", 4, cycle_end=3),
                                    {**complete_summary, "records": 0,
                                     "cycle_records": 1,
                                     "cycle_dropped": 0}])
    reject("cycle-summary-count", [cycle("issue", 4),
                                   {**complete_summary, "records": 0,
                                    "cycle_records": 0,
                                    "cycle_dropped": 0}])
    reject("truncated-engine", [record(4, 1, seqno=2),
                                 record(5, 2, seqno=2),
                                 {**complete_summary, "records": 2}],
           "--require-complete")

    duplicate = root / "duplicate.ndjson"
    duplicate.write_text(json.dumps(complete_summary) + "\n",
                         encoding="utf-8")
    duplicate_result = subprocess.run(
        [str(EXPORTER), str(source), str(duplicate),
         "-o", str(root / "duplicate.json")],
        text=True, capture_output=True)
    assert duplicate_result.returncode != 0
    assert "duplicate device" in duplicate_result.stderr

    # Identical local seqno/epoch values on six cards remain six kernels.
    card_paths = []
    for device in range(6):
        card = root / f"card-{device}.ndjson"
        card_rows = [
            cycle("kernel_begin", 0, device_id=device, worker_id=8),
            cycle("kernel_end", 3, device_id=device, worker_id=8),
            {"summary": True, "device_id": device, "records": 0,
             "cycle_records": 2, "cycle_dropped": 0,
             "dropped": 0, "errors": 0},
        ]
        card.write_text("".join(json.dumps(row) + "\n" for row in card_rows),
                        encoding="utf-8")
        card_paths.append(str(card))
    six_output = root / "six.json"
    result = subprocess.run(
        [str(EXPORTER), *card_paths, "-o", str(six_output),
         "--expect-devices", "6", "--require-complete",
         "--require-lossless"], text=True, capture_output=True)
    assert result.returncode == 0, result.stderr
    six = json.loads(six_output.read_text(encoding="utf-8"))
    assert len(six["metadata"]["gpgpu_cycle_analysis"]["kernels"]) == 6
    assert six["metadata"]["gpgpu_capture"]["devices"] == list(range(6))

    reject("cycle-buffer-overrun", [
        cycle("issue", 1),
        {**complete_summary, "records": 0, "cycle_records": 1,
         "cycle_dropped": 1}], "--require-lossless")

print("GPGPU TRACE EXPORT TEST PASS")
