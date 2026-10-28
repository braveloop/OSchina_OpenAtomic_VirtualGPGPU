#!/usr/bin/env python3
"""Focused QMP/qtest check for the RVOS CPU and GPU model frequency."""

import json
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def socket_file(path: Path):
    sock = socket.socket(socket.AF_UNIX)
    for _ in range(100):
        try:
            sock.connect(str(path))
            return sock.makefile("rwb", buffering=0), sock
        except (FileNotFoundError, ConnectionRefusedError):
            time.sleep(0.05)
    sock.close()
    raise RuntimeError(f"socket did not appear: {path}")


def qmp(stream, command: str, **arguments):
    request = {"execute": command, "arguments": arguments}
    stream.write((json.dumps(request) + "\n").encode())
    while True:
        response = json.loads(stream.readline())
        if "return" in response or "error" in response:
            return response


def qtest(stream, command: str) -> int:
    stream.write((command + "\n").encode())
    response = stream.readline().decode().strip().split()
    assert response[0] == "OK", (command, response)
    return int(response[1], 0) if len(response) > 1 else 0


def check(binary: Path, frequency: int) -> None:
    with tempfile.TemporaryDirectory() as directory:
        qmp_path = Path(directory) / "qmp.sock"
        test_path = Path(directory) / "test.sock"
        process = subprocess.Popen([
            str(binary), "-M", f"rscvos,model-clock-hz={frequency}",
            "-m", "1G", "-smp", "2", "-bios", "none", "-S",
            "-device", "gpgpu,id=gpu0,vram_size=67108864,addr=1.0",
            "-display", "none", "-serial", "none", "-monitor", "none",
            "-qmp", f"unix:{qmp_path},server=on,wait=off",
            "-qtest", f"unix:{test_path},server=on,wait=off",
        ], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        try:
            qmp_io, qmp_sock = socket_file(qmp_path)
            test_io, test_sock = socket_file(test_path)
            try:
                assert "QMP" in json.loads(qmp_io.readline())
                assert "return" in qmp(qmp_io, "qmp_capabilities")
                cpus = qmp(qmp_io, "query-cpus-fast")["return"]
                assert len(cpus) == 2, cpus
                paths = ["/machine", "/machine/peripheral/gpu0"] + [
                    cpu["qom-path"] for cpu in cpus]
                for path in paths:
                    response = qmp(qmp_io, "qom-get", path=path,
                                   property="model-clock-hz")
                    assert response.get("return") == frequency, (path, response)
                    rejected = qmp(qmp_io, "qom-set", path=path,
                                   property="model-clock-hz", value=123)
                    assert "error" in rejected, (path, rejected)

                # Bus 0, slot 1, function 0 in rscvos ECAM.
                config = 0x30000000 + (1 << 15)
                qtest(test_io, f"writel {config + 0x10:#x} 0x40000000")
                qtest(test_io, f"writew {config + 0x04:#x} 0x0002")
                assert qtest(test_io, "readl 0x4000080c") == frequency
                qtest(test_io, "writel 0x4000080c 0x00000001")
                assert qtest(test_io, "readl 0x4000080c") == frequency
            finally:
                qmp_io.close()
                qmp_sock.close()
                test_io.close()
                test_sock.close()
        finally:
            process.terminate()
            try:
                _, error = process.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                _, error = process.communicate()
            assert process.returncode in (0, -15), error


def main() -> None:
    binary = Path(sys.argv[1])
    for frequency in (1_000_000_000, 500_000_000):
        check(binary, frequency)
    invalid = subprocess.run([
        str(binary), "-M", "rscvos,model-clock-hz=0", "-display", "none",
    ], capture_output=True, text=True, timeout=10)
    assert invalid.returncode != 0
    assert "model-clock-hz must be" in invalid.stderr
    print("RSCVOS_MODEL_CLOCK_PASS frequencies=1000000000,500000000")


if __name__ == "__main__":
    main()
