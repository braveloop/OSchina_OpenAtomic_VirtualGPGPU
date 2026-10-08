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
                (args.output_dir / "negative.json").exists()):
            raise SystemExit("strict exporter accepted missing terminal")
        print("TU TRACE NEGATIVE PASS missing-engine-end rejected")
    print(f"TU TRACE FIXTURE PASS devices={len(inputs)} records={5*len(inputs)}")


if __name__ == "__main__":
    main()
