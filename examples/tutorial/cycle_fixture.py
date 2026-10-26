#!/usr/bin/env python3
"""Validate live U47 Cycle records with the unchanged formal exporter."""

import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
EXPORTER = ROOT / "scripts/export-gpgpu-trace.py"


def invoke(paths, output, *flags):
    return subprocess.run([sys.executable, str(EXPORTER),
                           *(str(path) for path in paths),
                           "-o", str(output), *flags],
                          capture_output=True, text=True)


def write_rows(path, rows):
    path.write_text("".join(json.dumps(row, separators=(",", ":")) + "\n"
                            for row in rows))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("directory", type=Path)
    parser.add_argument("devices", type=int)
    parser.add_argument("--expect-overflow", action="store_true")
    args = parser.parse_args()
    files = [args.directory / f"device-{card}.ndjson"
             for card in range(args.devices)]
    if not all(path.is_file() for path in files):
        raise SystemExit("U47 live capture file missing")
    captures = []
    for card, path in enumerate(files):
        rows = [json.loads(line) for line in path.read_text().splitlines()]
        if not rows or rows[-1].get("summary") is not True or \
                rows[-1].get("device_id") != card:
            raise SystemExit("U47 capture has no matching terminal summary")
        if any(row.get("version") != 2 or row.get("device_id") != card
               for row in rows[:-1]):
            raise SystemExit("U47 capture contains foreign or non-v2 data")
        captures.append(rows)
    output = args.directory / "cycle.json"
    flags = ("--expect-devices", str(args.devices), "--require-lossless",
             "--require-complete")
    result = invoke(files, output, *flags,
                    "--cycle-summary", args.directory / "cycle-summary.json")
    if args.expect_overflow:
        if result.returncode == 0 or output.exists() or not any(
                rows[-1]["cycle_dropped"] for rows in captures):
            raise SystemExit("bounded capture did not reject overflow")
        print("TU CYCLE NEGATIVE PASS overflow rejected")
        return
    if result.returncode:
        raise SystemExit(result.stderr or result.stdout)
    if not all(rows[-1]["cycle_records"] == len(rows) - 1 and
               rows[-1]["cycle_dropped"] == 0 and
               rows[-1]["dropped"] == 0 and rows[-1]["errors"] == 0
               for rows in captures):
        raise SystemExit("U47 summary count or loss mismatch")
    events = [row["event"] for rows in captures for row in rows[:-1]]
    required = {"kernel_begin", "kernel_end", "worker_begin", "worker_end",
                "resident", "retire", "issue", "load_issue",
                "load_complete", "scoreboard_wait", "idle"}
    if not required <= set(events):
        raise SystemExit(f"U47 missing live transitions: {required-set(events)}")
    exported = json.loads(output.read_text())
    capture = exported["metadata"]["gpgpu_capture"]
    if capture["cycle_dropped"] or capture["incomplete"] or \
            capture["cycle_records"] != sum(len(rows)-1 for rows in captures):
        raise SystemExit("U47 formal exporter mismatch")
    first = captures[0]
    missing = first[:-2] + [{**first[-1],
                             "cycle_records": len(first) - 2}]
    for name, rows in (("missing-terminal", missing),
                       ("malformed", [{**first[0], "slot_id": 32}] +
                        first[1:])):
        bad = args.directory / f"negative-{name}.ndjson"
        rejected = args.directory / f"negative-{name}.json"
        write_rows(bad, rows)
        outcome = invoke([bad], rejected, "--require-lossless",
                         "--require-complete")
        if outcome.returncode == 0 or rejected.exists():
            raise SystemExit(f"strict exporter accepted {name}")
    print(result.stdout.strip())
    print(f"TU CYCLE FIXTURE PASS devices={args.devices} "
          f"records={capture['cycle_records']} dropped=0 "
          "errors=0 incomplete=0")
    print("TU CYCLE NEGATIVE PASS missing-terminal malformed rejected")


if __name__ == "__main__":
    main()
