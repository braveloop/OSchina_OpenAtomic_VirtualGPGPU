#!/usr/bin/env python3
"""Add RV64 Linux tracefs events to one unpaused TCG capture (no icount)."""
from decimal import Decimal
import json
from pathlib import Path
import re
import sys

# All timestamp pairs below come from the synchronous TRACE_COMMIT path.
# A device event may inherit the previous guest_tick. Never use it as a sample.
LINE = re.compile(r"-(\d+)\s+\[(\d+)\].*?\s(\d+\.\d+): "
                  r"(tgpu_job: |tracing_mark_write: tgpu )(\w+)\s+(.*)")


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
    events = []
    for line in (folder / "guest.ftrace").read_text().splitlines():
        match = LINE.search(line)
        if not match:
            raise ValueError(f"malformed guest record: {line!r}")
        tid, cpu, ts, source, stage, values = match.groups()
        ns = int(Decimal(ts) * 1_000_000_000)
        fields = dict(s.split("=", 1) for s in values.split())
        args = {k: int(v, 16 if k == "bdf" else 10) for k, v in fields.items()}
        args.update(guest_mono_ns=ns, cpu=int(cpu), task_id=int(tid))
        kmd = source.startswith("tgpu_job")
        events.append({"pid": 1001 if kmd else 1000,
                       "tid": int(tid) if int(tid) else 1000000 + int(cpu),
                       "ts": (ns + offset) / 1000, "ph": "i", "s": "t",
                       "name": stage, "cat": "Linux KMD" if kmd else "libtgpu",
                       "args": args})
    if not events:
        raise ValueError("guest trace is empty")
    capture = data["metadata"]["gpgpu_capture"]
    capture["clock_domains"]["guest_tick"] = "Linux ktime_get_ns at guest record creation"
    capture["linux_correlation"] = dict(method="minimum observed host_ns - guest_mono_ns",
                                        samples=len(offsets), offset_ns=offset,
                                        spread_ns=max(offsets)-offset, events=len(events))
    data["traceEvents"].extend(events)
    data["traceEvents"].sort(key=lambda e: e.get("ts", 0))
    with (folder / "perfetto.json").open("w") as target:
        json.dump(data, target, separators=(",", ":"))
    print("Linux clock correlation:", capture["linux_correlation"])


if __name__ == "__main__":
    merge(Path(sys.argv[1]))
