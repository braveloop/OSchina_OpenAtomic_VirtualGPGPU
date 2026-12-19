#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run selected upstream/project suites and publish machine-readable results."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from xml.etree import ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]
BASE = Path(os.environ.get("OUT", ROOT / "build/linux-stack")).resolve()
WORK = BASE / "validation"
STACK = ["bash", "scripts/tgpu-linux.sh"]
TOOLS = ["bash", "tests/suites/tools.sh"]
GUEST = [sys.executable, "-B", "tests/suites/guest.py"]
SUITES = {
    "qemu": STACK + ["qtest"],
    "uboot": TOOLS + ["uboot"],
    "kunit": GUEST + ["kunit"],
    "kselftest": GUEST + ["kselftest"],
    "ltp": GUEST + ["ltp"],
    "igt": TOOLS + ["igt"],
    "runtime": STACK + ["test"],
    "security": STACK + ["security"],
}
HOST = {"qemu", "uboot"}


def execute(name, cmd, logs, out=BASE):
    path = logs / f"{name}.log"
    env = os.environ.copy()
    for key in ("TGPU_TRACE", "TGPU_CYCLE_TRACE", "TGPU_QWEN_CARDS", "TGPU_NVME_TRACE"):
        env.pop(key, None)
    env.update(OUT=str(out), TGPU_TEST_LOG=str(logs / "serial"))
    print(f"RUN   {name}  {path}", flush=True)
    start = time.monotonic()
    with path.open("w") as stream:
        try:
            code = subprocess.run(cmd, cwd=ROOT, env=env, stdout=stream,
                                  stderr=subprocess.STDOUT).returncode
        except OSError as exc:
            print(exc, file=stream)
            code = 1
    elapsed = round(time.monotonic() - start, 3)
    skipped = (name in ("kselftest", "ltp") and code == 4) or (name == "igt" and code == 77)
    status = "SKIP" if skipped else "FAIL" if code else "PASS"
    print(f"{status:5} {name}  {elapsed:.3f}s", flush=True)
    if status == "FAIL":
        print("\n".join(path.read_text(errors="replace").splitlines()[-10:]), flush=True)
    return dict(name=name, status=status, seconds=elapsed, log=str(path), exit_code=code)


def report(logs, results, builds):
    data = dict(suites=results, preparation=builds, logs=str(logs))
    suite = ET.Element("testsuite", name="VirtualGPGPU", tests=str(len(results)),
                       failures=str(sum(r["status"] == "FAIL" for r in results)),
                       skipped=str(sum(r["status"] == "SKIP" for r in results)),
                       time=str(round(sum(r["seconds"] for r in results), 3)))
    for r in results:
        case = ET.SubElement(suite, "testcase", name=r["name"], time=str(r["seconds"]))
        if r["status"] != "PASS":
            tag = "failure" if r["status"] == "FAIL" else "skipped"
            ET.SubElement(case, tag, message=r.get("reason", r["status"])).text = r["log"]
        ET.SubElement(case, "system-out").text = r["log"]
    ET.indent(suite)
    for filename, content in [("summary.json", json.dumps(data, indent=2)),
                              ("junit.xml", ET.tostring(suite, encoding="unicode"))]:
        (logs / filename).write_text(content + "\n")
        latest = WORK / (filename + ".tmp")
        latest.write_text(content + "\n")
        latest.replace(WORK / filename)
    print(f"Reports: {logs}/summary.json, {logs}/junit.xml", flush=True)


def run(selection):
    logs = Path(tempfile.mkdtemp(prefix=time.strftime("%Y%m%d-%H%M%S-"), dir=WORK))
    (logs / "serial").mkdir()
    results, builds = [], {}
    for name in selection:
        if name in HOST:
            results.append(execute(name, SUITES[name], logs))
    guest = [name for name in selection if name not in HOST]
    if "ltp" in guest:
        builds["ltp"] = execute("ltp-build", TOOLS + ["ltp"], logs)
        if builds["ltp"]["status"] != "PASS":
            results.append(dict(builds["ltp"], name="ltp", reason="LTP build failed"))
            guest.remove("ltp")
    if guest:
        cmd = STACK + ["validation-image"] + (["ltp"] if "ltp" in guest else [])
        builds["image"] = execute("image", cmd, logs)
        # The guest image reuses the base QEMU and U-Boot build products.
        d = os.open(BASE, os.O_RDONLY | os.O_DIRECTORY)
        try:
            fcntl.flock(d, fcntl.LOCK_SH)
            for name in guest:
                if builds["image"]["status"] != "PASS":
                    results.append(dict(builds["image"], name=name, seconds=0,
                                        reason="Signed test image build failed"))
                    continue
                out = BASE if name == "igt" else WORK
                results.append(execute(name, SUITES[name], logs, out))
        finally:
            os.close(d)
    report(logs, results, builds)
    for status in ("PASS", "FAIL", "SKIP"):
        print(status, sum(r["status"] == status for r in results))
    # A requested but skipped suite is incomplete, including on CI.
    return int(any(r["status"] != "PASS" for r in results))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("suite", choices=["all", *SUITES])
    target = parser.parse_args().suite
    WORK.mkdir(parents=True, exist_ok=True)
    with (WORK / ".suite.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            sys.exit(f"Validation already running under {WORK}")
        return run(list(SUITES) if target == "all" else [target])


if __name__ == "__main__":
    sys.exit(main())
