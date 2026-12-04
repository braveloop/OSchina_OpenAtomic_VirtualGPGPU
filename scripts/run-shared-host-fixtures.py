#!/usr/bin/env python3
"""Build and boot the guarded six-card shared-host-RAM guest fixture."""

import hashlib
import os
from pathlib import Path
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/shared-host-fixtures"
FIRMWARE = ROOT / "rscvos/output/fw/fw.bin"
QEMU = ROOT / "tgpgpuos/build/qemu-system-riscv64"
BUILD_SECONDS = 1800
BOOT_SECONDS = 180
MAX_SERIAL = 2 * 1024 * 1024
PASS = {
    1: ("GPU_SHARED_HOST_PASS cards=1 import=ordered owner=detached "
        "rodata=preserved"),
    6: ("GPU_SHARED_HOST_PASS cards=6 readers=parallel raw=ordered "
        "disjoint=progress graph=ordered slots=32 lifetime=checked "
        "errors=contained frontier=513 pending=512"),
}


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def build():
    if not QEMU.is_file():
        raise RuntimeError(f"production QEMU missing: {QEMU}")
    env = os.environ.copy()
    env["RVOS_SHARED_HOST_FIXTURE"] = "1"
    env["RVOS_IOMMU_FIXTURE"] = "0"
    env["RVOS_IOMMU_STRICT_MODE"] = "0"
    env["SKIP_QEMU_BUILD"] = "1"
    env["JOBS"] = "4"
    with (OUT / "firmware.build.log").open("wb") as log:
        subprocess.run([str(ROOT / "rscvos/build.sh")], cwd=ROOT / "rscvos",
                       env=env, stdout=log, stderr=subprocess.STDOUT,
                       timeout=BUILD_SECONDS, check=True)
    if not FIRMWARE.is_file():
        raise RuntimeError("fixture firmware missing after build")


def validate(serial, cards):
    lines = serial.replace("\0", "").replace("\r", "").splitlines()
    if any("panic" in line.lower() or "FAIL" in line or
           "UNEXPECTED_RETURN" in line for line in lines):
        raise RuntimeError("guest printed panic or failure marker")
    matches = [line for line in lines if line.startswith("GPU_SHARED_HOST_")]
    if matches != [PASS[cards]]:
        raise RuntimeError(f"missing or duplicate shared-host PASS: {matches}")
    return PASS[cards]


def boot(cards):
    serial_path = OUT / f"{cards}-card.serial.log"
    serial_path.write_bytes(b"")
    devices = []
    for ordinal in range(cards):
        devices += ["-device", f"gpgpu,vram_size=4294967296,addr={ordinal + 1}.0"]
    command = [str(QEMU), "-M", "rscvos,iommu=on", "-m", "1G", "-smp", "8",
               "-bios", "none", "-drive",
               f"if=pflash,bus=0,unit=0,format=raw,file={FIRMWARE}",
               *devices, "-display", "none", "-serial", f"file:{serial_path}",
               "-serial", "null", "-serial", "null", "-monitor", "none",
               "-parallel", "none"]
    process = subprocess.Popen(command, cwd=ROOT)
    deadline = time.monotonic() + BOOT_SECONDS
    try:
        while time.monotonic() < deadline:
            if serial_path.stat().st_size > MAX_SERIAL:
                raise RuntimeError("serial byte cap exceeded")
            output = serial_path.read_bytes().decode("utf-8", errors="replace")
            if PASS[cards] + "\n" in output.replace("\r", ""):
                marker = validate(output, cards)
                if process.poll() is not None:
                    raise RuntimeError("QEMU exited unexpectedly after marker")
                return marker, serial_path
            if ("GPU_SHARED_HOST_FAIL" in output or "UNEXPECTED_RETURN" in output
                    or "panic" in output.lower() or " FAIL" in output):
                raise RuntimeError("guest reported failure before PASS")
            if process.poll() is not None:
                raise RuntimeError("QEMU exited before shared-host PASS")
            time.sleep(0.1)
        raise RuntimeError("timed out waiting for shared-host PASS")
    finally:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    build()
    for cards in (1, 6):
        marker, serial = boot(cards)
        print(f"{marker} firmware_sha256={sha256(FIRMWARE)} "
              f"qemu_sha256={sha256(QEMU)} serial={serial}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError,
            subprocess.TimeoutExpired) as error:
        print(f"GPU_SHARED_HOST_FIXTURE_FAIL {error}", file=sys.stderr)
        sys.exit(1)
