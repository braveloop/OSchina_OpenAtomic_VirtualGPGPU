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
        "virtual_ns": host_ns // 2, "cycle_valid": 1,
        "gpu_cycle": host_ns // 100, "payload": 0,
    }
    row.update(changes)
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
    rows.append({"summary": True, "device_id": 0, "records": len(rows),
                 "dropped": 0, "errors": 0})
    source.write_text("".join(json.dumps(row) + "\n" for row in rows),
                      encoding="utf-8")

    run_export(source, output, "--expect-devices", "1",
               "--require-lossless", "--require-complete",
               "--require-rv32-copy-overlap",
               "--require-host-fast-copy-overlap")
    result = json.loads(output.read_text(encoding="utf-8"))
    capture = result["metadata"]["gpgpu_capture"]
    assert capture["incomplete"] == []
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

print("GPGPU TRACE EXPORT TEST PASS")
