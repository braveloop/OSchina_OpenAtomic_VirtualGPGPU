#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run tests inside a signed RV64 VM. A console echo is not a test result."""
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/linux"))
import check

CASES = {
    "kunit": [("module", "true")],
    "kselftest": [("hwprobe", "hwprobe"), ("tgpu_ioctl", "tgpu_ioctl")],
    "ltp": [(case, f"cd /tmp && LTP_TIMEOUT_MUL=10 {case}")
            for case in ("getpid01", "mmap01", "eventfd01")],
    "isolation": [("memory", "tgpu-memory-test")],
    "managed": [("managed", "echo 1 > /sys/kernel/tracing/events/tgpu/enable && "
                 "tgpu-vec-add 0 managed && grep page_fault /sys/kernel/tracing/trace")],
    "flr": [("flr", "tgpu-vec-add 5 && "
             "echo flr > /sys/bus/pci/devices/0000:01:00.0/reset_method && "
             "echo 1 > /sys/bus/pci/devices/0000:01:00.0/reset && "
             "tgpu-vec-add 0 && tgpu-vec-add 5")],
}


def validate(name, output):
    if name in ("tgpu_ioctl", "hwprobe"):
        n = 9 if name == "tgpu_ioctl" else 5
        check.require(output, "TAP version 13", f"1..{n}")
        if (re.findall(r"^ok (\d+)\b", output, re.M) != [str(i+1) for i in range(n)]
                or re.search(r"^not ok|# SKIP|Bail out!", output, re.M | re.I)):
            raise RuntimeError(f"{name}: incomplete TAP results")
    elif name == "memory":
        check.require(output, "TGPU memory PASS")
    elif name == "managed":
        check.require(output, "accel0 managed RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94")
        if output.count("tgpu_job: page_fault ") != 3:
            raise RuntimeError("expected three recoverable page faults")
    elif name == "flr":
        peer = "accel5 dma RV32 vec_add: 32/32 lanes, C[0]=6 C[31]=99"
        check.require_order(output, peer, "accel0 dma RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94", peer)
    elif name != "module":
        check.require(output, "LTP version: 20250130")
        if not re.search(r"^passed\s+[1-9]\d*\s*$", output, re.M) or re.search(
                r"^(failed|broken|skipped|warnings)\s+[1-9]|TFAIL|TBROK", output, re.M):
            raise RuntimeError(f"{name}: incomplete LTP summary")


def run(suite):
    cases = CASES[suite]
    # Keep shell lines short and emit the exit code immediately. The split
    # prefix prevents the tty's echo of a command from matching a marker.
    commands = []
    for name, command in cases:
        commands += [f'echo "BEGIN-"{name}', command, f'echo "END-"{name}-$?']
    check.LOG.mkdir(exist_ok=True)
    path = check.LOG / f"{suite}.log"
    print(f"Serial log: {path}", flush=True)
    log = check.boot(suite, "reboot: Power down", "\n".join(commands),
                     forbidden=("stop unconfirmed:", "shutdown unconfirmed:"), timeout=120)
    check.check_shutdown(log)
    check.require(log, "Linux on verified NVMe root")
    if suite == "kunit":
        # Discard the early empty built-in plan, parse the module's KTAP.
        tap = log.split("TGPU: Linux on verified NVMe root", 1)[1].split(check.READY, 1)[0]
        check.require(tap, "# Subtest: tgpu", "ok 1 tgpu_vram_leaf",
                      "ok 2 tgpu_managed_transition", "ok 3 tgpu_ring_capacity")
        if "not ok" in tap or "# SKIP" in tap:
            raise RuntimeError("KUnit reported failed or skipped cases")
        subprocess.run([sys.executable, "-B",
                        ROOT / "linux-6.18/tools/testing/kunit/kunit.py", "parse"],
                       input=tap, text=True, check=True)
    skipped = False
    for name, _ in cases:
        match = re.search(rf"^BEGIN-{name}\n(.*?)^END-{name}-(\d+)$", log, re.M | re.S)
        if not match:
            raise RuntimeError(f"{name}: missing test start or exit status")
        body, code = match.groups()
        if (suite, code) in (("ltp", "32"), ("kselftest", "4")):
            print(f"SKIP {name}")
            skipped = True
            continue
        if code != "0":
            raise RuntimeError(f"{name}: guest returned {code}\n{body[-1200:]}")
        validate(name, body)
        print(f"PASS {name}")
    return 4 if skipped else 0


if __name__ == "__main__":
    sys.exit(run(sys.argv[1]))
