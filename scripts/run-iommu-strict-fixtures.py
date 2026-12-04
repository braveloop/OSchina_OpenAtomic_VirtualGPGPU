#!/usr/bin/env python3
"""Build four isolated CQ illegal-command fail-stop guests on the server."""

import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/iommu-strict"
BOOT_SECONDS = 120
BUILD_SECONDS = 1800
MAX_SERIAL = 2 * 1024 * 1024


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def source_digest(paths):
    value = hashlib.sha256()
    for path in paths:
        item = ROOT / path
        value.update(path.encode() + b"\0" + bytes.fromhex(digest(item)))
    return value.hexdigest()


def value(line, key, *, hexadecimal=False):
    match = re.search(r"(?:^| )" + re.escape(key) + r"=(0x[0-9a-f]+|[0-9a-f]+)", line)
    if not match:
        raise RuntimeError(f"missing {key}: {line}")
    token = match.group(1)
    return int(token, 16 if hexadecimal or token.startswith("0x") else 10)


def validate(serial, family, mode):
    prefix = "IOMMU STRICT" if family == "prod" else "TU IOMMU STRICT"
    reason = ("map publication fence" if mode == 1 else
              "unmap invalidation fence")
    failstop = ("IOMMU FAILSTOP " if family == "prod" else
                "TU IOMMU FAILSTOP ") + reason
    lines = serial.replace("\0", "").replace("\r", "").splitlines()
    if any("UNEXPECTED_RETURN" in line or "TU RUN PASS" in line or
           "RVOSGPGPU_RUN_PASS" in line for line in lines):
        raise RuntimeError("unexpected return or normal PASS in fail-stop boot")
    selected = {}
    for kind in ("PRE", "INJECT", "RETAIN"):
        hits = [line for line in lines if line.startswith(prefix + " " + kind + " ")]
        if len(hits) != 1:
            raise RuntimeError(f"expected one {kind} record, got {len(hits)}")
        selected[kind] = hits[0]
    if sum(line.startswith(failstop) for line in lines) != 1:
        raise RuntimeError(f"missing exact fail-stop reason: {failstop}")
    pre, injection, retained = (selected[kind] for kind in
                                ("PRE", "INJECT", "RETAIN"))
    if (value(pre, "mode") != mode or value(injection, "mode") != mode or
            value(retained, "mode") != mode):
        raise RuntimeError("wrong selected failure site")
    if value(injection, "cmd_ill") != 1:
        raise RuntimeError("actual CQ CMD_ILL was not observed")
    if value(injection, "cqcsr", hexadecimal=True) & (1 << 10) == 0 or \
       value(retained, "cqcsr", hexadecimal=True) & (1 << 10) == 0:
        raise RuntimeError("CMD_ILL was absent from the CQ status")
    for key in ("occupied", "active", "iova"):
        if value(pre, key, hexadecimal=(key == "iova")) != \
           value(retained, key, hexadecimal=(key == "iova")):
            raise RuntimeError(f"{key} changed after quarantine")
    if value(pre, "quarantine") != 0 or \
       value(pre, "pte", hexadecimal=True) != \
           value(retained, "pte", hexadecimal=True) or \
       value(pre, "pa", hexadecimal=True) != \
       value(retained, "backing", hexadecimal=True) or \
       value(retained, "quarantine") != 1 or \
       value(pre, "occupied") < 1:
        raise RuntimeError("backing/IOVA ownership was not retained")
    if mode == 1 and (value(pre, "pte", hexadecimal=True) & 1 == 0 or
                      value(retained, "pte", hexadecimal=True) & 1 == 0):
        raise RuntimeError("map publication PTE was not retained")
    if mode == 2 and (value(pre, "pte", hexadecimal=True) != 0 or
                      value(retained, "pte", hexadecimal=True) != 0 or
                      value(pre, "active") < 1):
        raise RuntimeError("unmap retained record/PTE-cleared state absent")


def build_guest(family, mode, name):
    env = os.environ.copy()
    if family == "prod":
        env["RVOS_IOMMU_STRICT_MODE"] = str(mode)
        env["RVOS_IOMMU_FIXTURE"] = "0"
        env["SKIP_QEMU_BUILD"] = "1"
        env["JOBS"] = "4"
        command = [str(ROOT / "rscvos/build.sh")]
        cwd = ROOT / "rscvos"
        firmware = ROOT / "rscvos/output/fw/fw.bin"
        qemu = ROOT / "tgpgpuos/build/qemu-system-riscv64"
    else:
        env["TU_IOMMU_STRICT_MODE"] = str(mode)
        command = [sys.executable, str(ROOT / "examples/tutorial/build.py"),
                   "--unit", "05", "--profile", "reference"]
        cwd = ROOT
        firmware = qemu = None
    with (OUT / f"{name}.build.log").open("wb") as log:
        subprocess.run(command, cwd=cwd, env=env, stdout=log,
                       stderr=subprocess.STDOUT, timeout=BUILD_SECONDS,
                       check=True)
    if family == "tu":
        log_text = (OUT / f"{name}.build.log").read_text(errors="replace")
        matches = re.findall(r"TU BUILD PASS unit=05 profile=reference "
                             r"source=([0-9a-f]{16}) ", log_text)
        if len(matches) != 1:
            raise RuntimeError("tutorial build lacked exact source fingerprint")
        work = ROOT / "build/tutorial-system/reference/05" / matches[0]
        firmware = work / "fw.bin"
        qemu = Path(json.loads((work / "qemu-cache-provenance.json").read_text())
                    ["binary"])
    if not firmware.is_file() or not qemu.is_file():
        raise RuntimeError("source-built firmware/QEMU missing")
    return firmware, qemu


def boot(family, mode, name, firmware, qemu):
    serial = OUT / f"{name}.serial.log"
    serial.write_bytes(b"")
    device = ("gpgpu,vram_size=4294967296,addr=1.0" if family == "prod"
              else "tu-device,addr=1.0")
    args = [str(qemu), "-M", "rscvos,iommu=on", "-m", "1G",
            "-smp", "8" if family == "prod" else "1", "-bios", "none",
            "-drive", f"if=pflash,bus=0,unit=0,format=raw,file={firmware}",
            "-device", device, "-display", "none", "-serial", f"file:{serial}",
            "-serial", "null", "-serial", "null", "-monitor", "none",
            "-parallel", "none"]
    process = subprocess.Popen(args, cwd=ROOT)
    deadline = time.monotonic() + BOOT_SECONDS
    try:
        while time.monotonic() < deadline:
            if serial.stat().st_size > MAX_SERIAL:
                raise RuntimeError("serial byte cap exceeded")
            output = serial.read_bytes().decode("utf-8", errors="replace")
            if "UNEXPECTED_RETURN" in output or "TU RUN PASS" in output or \
               "RVOSGPGPU_RUN_PASS" in output:
                raise RuntimeError("guest returned instead of stopping")
            try:
                validate(output, family, mode)
            except RuntimeError:
                if process.poll() is not None:
                    raise RuntimeError("QEMU exited before the strict fail-stop proof")
                time.sleep(0.1)
                continue
            else:
                if process.poll() is not None:
                    raise RuntimeError("QEMU exited after fail-stop marker")
                until = time.monotonic() + 0.5
                while time.monotonic() < until:
                    if process.poll() is not None:
                        raise RuntimeError("QEMU exited after fail-stop marker")
                    if serial.stat().st_size > MAX_SERIAL:
                        raise RuntimeError("serial byte cap exceeded")
                    time.sleep(0.1)
                validate(serial.read_bytes().decode("utf-8", errors="replace"),
                         family, mode)
                if process.poll() is not None:
                    raise RuntimeError("QEMU exited after fail-stop marker")
                return
        validate(serial.read_bytes().decode("utf-8", errors="replace"),
                 family, mode)
        raise RuntimeError("QEMU did not reach fail-stop before timeout")
    finally:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    for family in ("prod", "tu"):
        for mode, operation in ((1, "map"), (2, "unmap")):
            name = f"{family}-{operation}"
            firmware, qemu = build_guest(family, mode, name)
            source = source_digest(
                ["shared/riscv_iommu_abi.h",
                 "scripts/run-iommu-strict-fixtures.py",
                 "rscvos/os/drivers/iommu/riscv_iommu.c" if family == "prod" else
                 "examples/tutorial/reference/kernel/iommu.c",
                 "rscvos/os/Makefile" if family == "prod" else
                 "examples/tutorial/build.py",
                 "rscvos/os/init/main.c" if family == "prod" else
                 "examples/tutorial/support/tu_main.c"])
            boot(family, mode, name, firmware, qemu)
            print(f"IOMMU STRICT EXPECTED_FAILSTOP_PASS case={name} "
                  f"fixture_source_sha256={source} firmware_sha256={digest(firmware)} "
                  f"qemu_sha256={digest(qemu)} serial={OUT / (name + '.serial.log')}",
                  flush=True)


if __name__ == "__main__":
    main()
