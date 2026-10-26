#!/usr/bin/env python3
"""Boot a source-built cumulative unit and require its fixed test markers."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

from build import build, selected_unit, stage_table, trace_mode


def pending_range(table):
    pending = [item["id"] for item in table["units"]
               if item["status"] == "pending"]
    return f"{pending[0]}..{pending[-1]}" if pending else "none"


def cards_match(output, count):
    records = re.findall(
        r"^TU S01 CARD bdf=(\d+):(\d+)\.(\d+) bar2=(0x[0-9a-f]+) "
        r"size=(0x[0-9a-f]+)$", output, re.MULTILINE)
    expected = [("0", str(index + 1), "0",
                 f"0x{0x400000000 + index * 0x100000000:016x}",
                 "0x0000000100000000") for index in range(count)]
    return records == expected


def run(stage_id, profile, device_count=None):
    if profile == "development" and int(stage_id) >= 59:
        raise SystemExit("U59/U60 development profile is build-only")
    firmware, qemu, work, stage = build(stage_id, profile)
    allowed = stage["device_counts"]
    if allowed == [0]:
        if device_count is not None:
            raise SystemExit("unit 00 has no GPU PCI device; omit DEVICES")
        count = 0
    else:
        count = allowed[-1] if device_count is None else device_count
        if count not in allowed:
            raise SystemExit("unit requires DEVICES=" +
                             " or ".join(map(str, allowed)))
    serial = work / f"stage.devices{count}.serial.log"
    serial.write_bytes(b"")
    cycle_directory = None
    environment = os.environ.copy()
    if stage_id == "47" and trace_mode(stage_id):
        cycle_directory = Path(tempfile.mkdtemp(
            prefix=f"cycle.devices{count}.", dir=work))
        environment["TU_CYCLE_DIR"] = str(cycle_directory)
    devices = []
    for ordinal in range(count):
        devices += ["-device", f"tu-device,addr={ordinal + 1}.0"]
    machine = "rscvos,iommu=on" if int(stage_id) >= 4 else "rscvos,iommu=off"
    args = [str(qemu), "-M", machine, "-m", "1G", "-smp", "1",
            "-bios", "none", "-drive",
            f"if=pflash,bus=0,unit=0,format=raw,file={firmware}",
            *devices, "-display", "none", "-serial", f"file:{serial}",
            "-serial", "null", "-serial", "null", "-monitor", "none",
            "-parallel", "none"]
    print("+", " ".join(args), flush=True)
    process = subprocess.Popen(args, env=environment)
    deadline = time.monotonic() + (420 if int(stage_id) >= 58 else 120)
    output = ""
    try:
        while time.monotonic() < deadline:
            output = serial.read_bytes().replace(b"\0", b"").replace(
                b"\r", b"").decode("utf-8", errors="replace")
            if re.search(r"^TU (?:STAGE FAIL stage=|UNIT FAIL unit=|BASE FAIL unit=)|^panic:|^Stack overflow", output,
                         re.MULTILINE):
                raise RuntimeError("unit kernel reported failure")
            found = re.findall(r"^TU (?:STAGE PASS stage|UNIT PASS unit|BASE PASS unit)=\d{2}$",
                               output, re.MULTILINE)
            if found == stage["assertions"] and cards_match(output, count):
                if stage_id == "60":
                    marker = ("TU U60 TRACE ON version=1 scope=production-gate"
                              if trace_mode(stage_id) else
                              "TU U60 TRACE OFF version=1")
                    if marker not in output:
                        raise RuntimeError("U60 Trace mode marker missing")
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                if stage.get("real_model_gate"):
                    if stage["real_model_gate"] != "tokens-hidden-kv":
                        raise RuntimeError("unknown mandatory real-model gate")
                    subprocess.run([sys.executable,
                                    str(Path(__file__).parent /
                                        "real_model_gate.py"),
                                    "--unit", stage_id,
                                    "--devices", str(count),
                                    "--trace", str(trace_mode(stage_id)),
                                    "--tutorial-source", work.name],
                                   check=True)
                if stage_id == "46":
                    marker = ("TU U46 TRACE ON version=1 records-per-card=5"
                              if trace_mode(stage_id) else
                              "TU U46 TRACE OFF version=1")
                    if marker not in output:
                        raise RuntimeError("U46 Trace mode marker missing")
                    if trace_mode(stage_id):
                        subprocess.run([sys.executable,
                                        str(Path(__file__).parent /
                                            "trace_fixture.py"), str(serial),
                                        str(work / f"trace.devices{count}"),
                                        "--check-negative"], check=True)
                if stage_id == "47":
                    marker = ("TU U47 CYCLE ON version=2 cards="
                              if trace_mode(stage_id) else
                              "TU U47 CYCLE OFF version=2 cards=") + str(count)
                    if marker not in output or \
                            "TU U47 CHECK single-cta=1 lanes=32 numeric=1" \
                            not in output:
                        raise RuntimeError("U47 Cycle mode or numeric marker missing")
                    if cycle_directory:
                        command = [sys.executable,
                                   str(Path(__file__).parent /
                                       "cycle_fixture.py"),
                                   str(cycle_directory), str(count)]
                        if environment.get("TU_CYCLE_EXPECT_OVERFLOW") == "1":
                            command.append("--expect-overflow")
                        subprocess.run(command, check=True)
                print(f"TU RUN PASS unit={stage_id} profile={profile} "
                      f"devices={count} markers={len(found)} "
                      f"serial={serial}")
                return
            if process.poll() is not None:
                raise RuntimeError(f"QEMU exited early: {process.returncode}")
            time.sleep(0.2)
        raise RuntimeError("timeout waiting for cumulative unit markers")
    except RuntimeError as error:
        print(f"TU RUN FAIL unit={stage_id} profile={profile}: {error}",
              file=sys.stderr)
        for line in output.splitlines()[-40:]:
            print(line, file=sys.stderr)
        raise SystemExit(1) from error
    finally:
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def run_implemented(profile):
    table, _ = stage_table()
    units = {item["id"]: item for item in table["units"]}
    implemented = [chapter["unit_id"] for chapter in table["chapters"]
                   if chapter["unit_id"] is not None and
                   units[chapter["unit_id"]]["status"] == "implemented"]
    for stage_id in implemented:
        stage = units[stage_id]
        if profile == "development" and int(stage_id) >= 59:
            _, _, work, _ = build(stage_id, profile)
            print(f"TU BUILD-ONLY unit={stage_id} profile=development "
                  f"source={work.name}")
            continue
        for count in stage["device_counts"]:
            run(stage_id, profile, None if count == 0 else count)
    outcome = "RUN+BUILD-ONLY" if profile == "development" else "PASS"
    print(f"TU IMPLEMENTED {outcome} units={','.join(implemented)} "
          f"profile={profile}; units={pending_range(table)} pending")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--unit")
    parser.add_argument("--stage")
    parser.add_argument("--profile", default="development")
    parser.add_argument("--devices", type=int)
    parser.add_argument("--implemented", action="store_true")
    parser.add_argument("--all", action="store_true")
    parser.add_argument("--final", action="store_true")
    options = parser.parse_args()
    unit_id = selected_unit(options.unit, options.stage)
    if options.final or options.all:
        table, _ = stage_table()
        label = "FINAL" if options.final else "RUN-ALL"
        if pending_range(table) != "none":
            raise SystemExit(f"TU {label} UNAVAILABLE: units {pending_range(table)} "
                             "are pending; the production QEMU/kernel is not a unit fallback")
        run_implemented(options.profile)
        if options.profile == "development":
            print(f"TU {label} BUILD-ONLY units=59..60 "
                  "profile=development; no final run PASS")
        else:
            print(f"TU {label} PASS units=00..60 profile={options.profile}")
        raise SystemExit(0)
    if options.implemented:
        run_implemented(options.profile)
    else:
        run(unit_id, options.profile, options.devices)
