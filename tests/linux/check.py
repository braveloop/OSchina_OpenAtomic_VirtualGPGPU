#!/usr/bin/env python3
"""Run a complete guest or stop at a specific authenticated-boot failure."""
import os
import json
import hashlib
import struct
import zlib
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "platform/qemu"))
import bootlog

OUT = Path(os.environ.get("OUT", ROOT / "build/linux-stack")).resolve()
LOG = Path(os.environ.get("TGPU_TEST_LOG", OUT / "test-logs"))
SLOTS = (0x40000, 0x440000)
READY = "Run tgpu-vec-add"
AUTH_FAIL = "TGPU BROM: Authentication Fail"


def fresh_disk(dest):
    subprocess.run(["cp", "--sparse=always", "--reflink=auto", OUT / "nvme.img", dest],
                   check=True)
    with dest.open("r+b") as f:
        f.seek(16367 << 20)
        f.write((OUT / "misc.init").read_bytes())


def boot(name, expected, command=None, forbidden=(), timeout=60, prompt=READY, **images):
    logfile = LOG / (name + ".log")
    env = {k: v for k, v in os.environ.items()
           if k not in ("TGPU_FLASH", "TGPU_OTP", "TGPU_NVME", "TGPU_BROM",
                        "TGPU_TEST_EMPTY_PORT", "TGPU_IOMMU_STOP_DELAY_US")}
    session = bootlog.create(LOG / name)
    env.update(OUT=str(OUT), TGPU_UART_DIR=str(session), **images)
    # NVMe now has persistent A/B metadata. Tests never alter the live disk.
    with tempfile.TemporaryDirectory(prefix="tgpu-boot-") as scratch, (session / "qemu.log").open("wb") as diagnostics:
        if "TGPU_NVME" not in env:
            env["TGPU_NVME"] = Path(scratch) / "nvme.img"
            fresh_disk(env["TGPU_NVME"])
        p = subprocess.Popen(["bash", "platform/qemu/virt.sh", "batch"], cwd=ROOT,
                             env=env, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                             stderr=diagnostics)
        try:
            deadline = time.monotonic() + timeout
            while True:
                se = bootlog.plain(session, "se")
                ap = bootlog.plain(session, "ap")
                # Only the AP UART can accept a command, including recovery.
                if command and prompt in ap:
                    payload = command if isinstance(command, bytes) else (command + "\npoweroff -f\n").encode()
                    p.stdin.write(payload)
                    p.stdin.flush()
                    command = None
                observed = se if expected == AUTH_FAIL else ap
                if expected in observed and not command:
                    if expected.startswith("reboot: ") and p.wait(timeout=10):
                        raise RuntimeError(f"QEMU failed, see {session}/qemu.log")
                    break
                if p.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError(f"{name}: missing {expected!r}, see {session}")
                time.sleep(0.05)
        finally:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
            p.stdin.close()
            # Preserve plain-text test artifacts and TAP/trace consumers, even
            # when an expected failure halted ROM before the AP was released.
            se = bootlog.plain(session, "se")
            ap = bootlog.plain(session, "ap")
            log = se + ap
            logfile.write_text(log)

        early = re.compile(r"^(?:TGPU (?:BROM|SE|PM):|\[(?:DEBUG|TRACE)\] \[(?:BROM|AUTH|SE|PM)\] )")
        if any(early.match(line) for line in ap.splitlines()):
            raise RuntimeError(f"{name}: early firmware on AP, see {session}")
        if any(not early.match(line) for line in se.splitlines() if line):
            raise RuntimeError(f"{name}: unexpected SE output, see {session}")
        if expected == AUTH_FAIL:
            if ap:
                raise RuntimeError(f"{name}: AP ran after a ROM failure, see {session}")
        elif not re.search(r"TGPU BROM: GBI [AB] verified", se) or "U-Boot SPL" not in ap:
            raise RuntimeError(f"{name}: missing SE/AP handoff, see {session}")
        for bad in ("Kernel panic", "BUG:", "WARNING:", *forbidden):
            if bad in log:
                raise RuntimeError(f"{name}: unexpected {bad!r} in {logfile}")
        return log


def require(log, *items):
    for s in items:
        if s not in log:
            raise RuntimeError(f"Missing {s!r}, see {LOG}")


def require_order(log, *markers):
    cursor = 0
    for marker in markers:
        index = log.find(marker, cursor)
        if index < 0:
            raise RuntimeError(f"Missing or out of order: {marker!r}, see {LOG}")
        cursor = index + len(marker)


def decode(ids):
    # Invert the byte-to-Unicode alphabet used by the pinned Qwen BPE.
    direct = [*range(33, 127), *range(161, 173), *range(174, 256)]
    extra = [i for i in range(256) if i not in direct]
    alphabet = {chr(i): i for i in direct}
    alphabet.update({chr(256 + n): i for n, i in enumerate(extra)})
    vocab = json.loads((ROOT / "model-assets/tokenizer/vocab.json").read_text())
    lookup = {v: k for k, v in vocab.items()}
    data = bytes(alphabet[c] for i in ids if i not in (151645, 151643) for c in lookup[i])
    # The token cap can cut off a multibyte character at the end.
    import codecs
    return codecs.getincrementaldecoder("utf-8")().decode(data)


# Host-only references, never passed to the guest. The standard case was
# recorded before batching. Regression and challenge come from RVOS
# (qwen-nihao-iommu-normal-full-78cd42-1.serial.log).
QWEN_CASES = {
    "standard": (12, [
        104455, 9909, 9286, 16488, 21392, 3837, 102500, 15469, 7552, 101158, 104564,
        99361, 3837, 99652, 32555, 104564, 100006, 105717, 103971, 100168, 3837,
        100630, 108272, 5373, 101128, 5373, 113272, 5373, 100134, 5373, 113272, 5373,
    ]),
    "regression": (20, [108386, 6313, 104139, 111728, 103929, 101037, 11319, 151645]),
    "challenge": (29, [
        101916, 105133, 20412, 105681, 9370, 3837, 104404, 101281, 99225, 101047,
        105681, 99225, 99804, 45861, 112228, 3837, 68536, 92894, 102284, 9370,
        99225, 99804, 45861, 99260, 99534, 3837, 101886, 105681, 99225, 99804,
        45861, 33126, 45861, 3837, 108478, 99250, 105797, 101047, 99632, 99759,
        1773, 151645,
    ]),
}


def benchmark():
    tiling = os.environ.get("TGPU_FAST_TILING", "default")
    if tiling not in ("default", "compact"):
        sys.exit("TGPU_FAST_TILING must be default or compact")
    profile = os.environ.get("TGPU_QWEN_PROFILE", "standard")
    mode = os.environ.get("TGPU_QWEN_SUBMIT", "batch")
    layout = os.environ.get("TGPU_QWEN_LAYOUT", "both")
    if profile not in QWEN_CASES or mode not in ("batch", "single") or layout not in ("1", "6", "both"):
        sys.exit("Expected standard/regression/challenge, batch/single, and 1/6/both")
    prompt_len, expected = QWEN_CASES[profile]
    subprocess.run([sys.executable, "scripts/model/prepare-qwen-assets.py", "--check"],
                   cwd=ROOT, check=True)
    subprocess.run(["bash", "scripts/model/prepare-qwen-shards.sh"], cwd=ROOT, check=True)
    for cards in ((1, 6) if layout == "both" else (int(layout),)):
        name = f"qwen-{cards}-{profile}-{mode}-{tiling}"
        print(f"Running {name} ...", flush=True)
        log = boot(name, "reboot: Power down", f"tgpu-qwen {cards} {profile} {mode}",
                   timeout=240, TGPU_QWEN_CARDS=str(cards))
        require(log, "Linux on verified NVMe root", "QWEN_IDS ", f"QWEN cards={cards} ")
        stats = re.search(rf"QWEN cards={cards} input=(\d+) generated=(\d+) "
                          r"prefill_ns=(\d+) decode_ns=(\d+)", log)
        if not stats:
            raise RuntimeError(f"{name}: missing timings in {LOG}")
        inputs, n, prefill, elapsed = map(int, stats.groups())
        ids = list(map(int, re.search(r"QWEN_IDS ([0-9 ]+)", log).group(1).split()))
        if len(ids) != n or n < 2 or len(set(ids)) < 2 or min(prefill, elapsed) <= 0:
            raise RuntimeError(f"{name}: invalid result in {LOG}")
        if inputs != prompt_len or ids != expected:
            raise RuntimeError(f"{name}: prompt length or output IDs differ from reference")
        counters = re.search(rf"QWEN_PERF profile={profile} submit={mode} fast=(\d+) "
                             r"doorbells=(\d+) exec_ns=(\d+)", log)
        if not counters:
            raise RuntimeError(f"{name}: missing perf counters")
        fast, doorbells, exec_ns = map(int, counters.groups())
        if mode == "batch":
            require(log, "QWEN_BATCH rejected malformed second IB before submission")
            if doorbells >= fast:
                raise RuntimeError(f"{name}: no doorbell reduction")
        print(f"{name}: {fast} Host Fast ops, {doorbells} doorbells, device {exec_ns/1e9:.3f} s")
        print(f"{name}: {inputs} in, {n} out, TTFT {prefill/1e6:.2f} ms, "
              f"prefill {inputs*1e9/prefill:.2f} tok/s, "
              f"decode {(n-1)*1e9/elapsed:.2f} tok/s ({elapsed/1e6/(n-1):.2f} ms/tok), "
              f"total {(prefill+elapsed)/1e9:.3f} s, output {n*1e9/(prefill+elapsed):.2f} tok/s",
              flush=True)
        print(decode(ids), flush=True)
    print("PASS all greedy token IDs match the reference")


def check_shutdown(shutdown, final="reboot: Power down"):
    # All six PCI functions must have stopped with a fresh generation
    # before translation goes away, including when tracing is enabled.
    marker = "shutdown: DDTP=OFF CQ/FQ/PQ stopped"
    require_order(shutdown, marker, final)
    cards = re.findall(r"tgpu 0000:(0[1-6]):00\.0: stopped: rings=off IRQ=off "
                       r"BME=0 gen=(\d+)->(\d+)", shutdown.split(marker)[0])
    if (sorted(bdf for bdf, _, _ in cards) != [f"0{i}" for i in range(1, 7)] or
            any(int(new) != ((int(old) + 1) & 0xffffffff) for _, old, new in cards)):
        raise RuntimeError(f"Incomplete GPU shutdown before IOMMU stop: {cards}")


def restart():
    # virt.sh uses -no-reboot. Stop at the actual Linux restart boundary.
    final = "reboot: Restarting system"
    log = boot("restart", final, b"reboot -f\n",
               forbidden=("stop unconfirmed:", "shutdown unconfirmed:"))
    check_shutdown(log, final)
    print("PASS Linux restart, six DMA clients stopped before IOMMU shutdown")


def stop_timeout():
    # Longer than the Linux 150 ms per-queue timeout. Poweroff still proceeds
    # because PCI shutdown callbacks cannot veto a system poweroff.
    log = boot("queue-timeout", "reboot: Power down", "true",
               forbidden=("CQ/FQ/PQ stopped", "stop unconfirmed:"),
               TGPU_IOMMU_STOP_DELAY_US="500000")
    require_order(log, "queue stop timeout: qcsr=0x48",
                  "queue stop timeout: qcsr=0x4c",
                  "shutdown unconfirmed: DDTP=0 CQ=-110 FQ=-110 PQ=0",
                  "reboot: Power down")
    if log.count("retaining queue #") != 2:
        raise RuntimeError(f"Missing retained queue pages in {LOG}/queue-timeout.log")
    print("PASS IOMMU stop timeout, retained CQ/FQ memory, no false success")


def smoke():
    log = boot("linux", "reboot: Power down", """
for arg in $(cat /proc/cmdline); do
    case "$arg" in
        tgpu.slot=*) slot=${arg#*=} ;;
        tgpu.version=*) version=${arg#*=} ;;
        tgpu.seq=*) seq=${arg#*=} ;;
    esac
done
if /sbin/boot-ok "$slot" "$version" "$seq"; then poweroff -f; else echo "STALE-"REFUSED; fi
echo 1 > /sys/kernel/tracing/events/tgpu/enable
for i in 0 1 2 3 4 5; do tgpu-vec-add $i & done
wait
tgpu-vec-add 0 managed
tgpu-memory-test
grep page_fault /sys/kernel/tracing/trace
cat /sys/bus/pci/devices/0000:01:00.0/reset_method
echo flr > /sys/bus/pci/devices/0000:01:00.0/reset_method && echo 1 > /sys/bus/pci/devices/0000:01:00.0/reset && tgpu-vec-add 0 && tgpu-vec-add 5 && echo "FLR-"OK
echo 0000:01:00.0 > /sys/bus/pci/drivers/tgpu/unbind
grep 'tgpu_job: stop_' /sys/kernel/tracing/trace
echo 0000:01:00.0 > /sys/bus/pci/drivers/tgpu/bind && tgpu-vec-add 0 && echo "REBIND-"OK
""", TGPU_IOMMU_STOP_DELAY_US="3000",
               forbidden=("shutdown unconfirmed:", "queue stop timeout:", "stop unconfirmed:"))
    if "tgpu.life=1" in log:
        require_order(log, "[DEBUG] [BROM] M-mode verifier",
                      "[DEBUG] [SPL] loaded opensbi dst=0x80100000 bytes=",
                      "[DEBUG] [NVME] admin SQ/CQ online", "[DEBUG] [AVB] avb_slot_verify",
                      "<7>initcall ", "compute ring base=", READY)
    require_order(log, "\nFLR-OK\n", "tgpu_job: stop_drained bdf=0100 ",
                  "tgpu_job: stop_irqs bdf=0100 ", "tgpu_job: stop_done bdf=0100 ",
                  "\nREBIND-OK\n")
    check_shutdown(log.split("\nREBIND-OK\n", 1)[1])
    require(log, "TGPU memory PASS", "GBI A verified", "sha256,rsa3072:fit+ sha256+",
            "TGPU: S2 AVB verified", "TGPU: init verified vbmeta digest",
            "system_a -> verity", "vendor_a -> verity", "product_a -> verity",
            "U-Boot SPL", "sha256,rsa3072:spl+ OK", "OpenSBI v",
            "TGPU: NVMe boot_", " confirmed", "nvme0n1: p1 p2 p3 p4 p5 p6",
            "Linux on verified NVMe root", "\nFLR-OK\n",
            "accel0 managed RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94")
    require_order(log, "TGPU PCIe: RP 00:09.0 link ready", "RID=0700 BAR0=40100000",
                  "DDT2 active, NVMe RID=0700 only", "07:00.0 ready, NSID=1",
                  "S1 misc committed", "S2 AVB verified", "handoff slot=a",
                  "shutdown complete, RDY=0 BME=0 DDTP=OFF", "Starting kernel",
                  "nvme nvme0: pci function 0000:07:00.0", "nvme0n1: p1 p2",
                  "OS slot A confirmed", "\nSTALE-REFUSED\n")
    groups = re.findall(r"pci 0000:0[1-7]:00\.0: Adding to iommu group (\d+)", log)
    if len(set(groups)) != 7 or log.count("tgpu_job: page_fault ") != 3:
        raise RuntimeError(f"Check IOMMU groups or Managed faults in {LOG}/linux.log")
    for i in range(6):
        require(log, f"accel{i}, 4096 MiB, translated DMA, 4 MSI-X, signed RV32",
                f"accel{i} dma RV32 vec_add: 32/32 lanes, C[0]={i+1} C[31]={i+94}")
    print("PASS Linux, six PCIe GPUs, DMA/streams, context isolation/VM_BIND, 3 Managed faults, FLR, rebind and ordered shutdown")


def capture():
    (OUT / "trace").mkdir(exist_ok=True)
    folder = Path(tempfile.mkdtemp(prefix="capture-", dir=OUT / "trace"))
    log = boot("trace", "reboot: Power down", """
echo mono > /sys/kernel/tracing/trace_clock
echo 1 > /sys/kernel/tracing/events/tgpu/enable
export TGPU_TRACE_RUNTIME=1
for i in 0 1 2 3 4 5; do tgpu-vec-add $i; done
tgpu-vec-add 0 managed
echo 0 > /sys/kernel/tracing/tracing_on
cat /sys/kernel/tracing/trace
""", TGPU_TRACE="1", TGPU_CYCLE_TRACE="1",
               TGPU_TRACE_DIR=folder, TGPU_TRACE_CAPACITY="4096",
               TGPU_CYCLE_TRACE_CAPACITY="8192")
    check_shutdown(log)
    require(log, "tgpu enqueue", "tgpu ioctl_return", "tgpu_job: doorbell",
            "tgpu_job: page_fault", "tgpu_job: fence_done")
    (folder / "guest.ftrace").write_text("\n".join(
        line for line in log.splitlines()
        if "tgpu_job: " in line or "tracing_mark_write: tgpu " in line) + "\n")
    for i in range(6):
        require(log, f"accel{i} dma RV32 vec_add: 32/32")
        file = folder / f"gpgpu-trace-device-{i}.ndjson"
        records = [json.loads(s) for s in file.read_text().splitlines()]
        if not any(r.get("record_type") == "cycle" and r["dispatch_id"] for r in records):
            raise RuntimeError(f"{file} has no identified cycle events")
        stages = {r["stage"] for r in records if r.get("dispatch_id") and "stage" in r}
        if not {4, 5, 6, 7, 17} <= stages:
            raise RuntimeError(f"{file} missing stage, saw {stages}")
    subprocess.run([sys.executable, "scripts/trace/export-gpgpu-trace.py",
                    str(folder / "*.ndjson"), "--expect-devices", "6",
                    "--require-lossless", "--require-complete",
                    "--linux", "-o", folder / "timeline.json",
                    "--cycle-summary", folder / "cycles.json"], check=True, cwd=ROOT)
    subprocess.run([sys.executable, "scripts/trace/merge-linux-trace.py", folder], check=True, cwd=ROOT)
    print("PASS trace:", folder)


def sign_fixture(tmp, firmware=None, version=None):
    # A valid outer signature is necessary to exercise SPL independently.
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec, utils

    blob = bytearray((OUT / "flash.bin").read_bytes())
    key = serialization.load_pem_private_key((OUT / "keys/boot.key").read_bytes(), None)
    for slot in SLOTS:
        if firmware is not None:
            used = 0
            for index in (4, 5):
                item = slot + 128 + 56 * index
                offset, size = struct.unpack_from("<II", blob, item)
                part = firmware[used:used+size]
                if len(part) != size:
                    raise ValueError("fixture size mismatch")
                blob[slot + offset:slot + offset + size] = part
                blob[item + 8:item + 56] = hashlib.sha384(part).digest()
                used += size
            if used != len(firmware):
                raise ValueError("unconsumed fixture bytes")
        if version is not None:
            struct.pack_into("<I", blob, slot + 12, version)
        sig = key.sign(bytes(blob[slot:slot+512]), ec.ECDSA(hashes.SHA384()))
        r, s = utils.decode_dss_signature(sig)
        blob[slot+512:slot+608] = r.to_bytes(48, "big") + s.to_bytes(48, "big")
    file = tmp / "fixture.bin"
    file.write_bytes(blob)
    return file


def security(tmp):
    def rejected(name, reason=None, **images):
        log = boot(name, AUTH_FAIL, forbidden=("OpenSBI v", "Starting kernel"), **images)
        if reason:
            require_order(log, "checking GBI A", reason, "GBI A rejected, trying B",
                          reason, "GBI B rejected", AUTH_FAIL)
        print("PASS", name, flush=True)

    def corrupt(file, *offsets):
        dest = tmp / file
        if file == "nvme.img":
            fresh_disk(dest)
        else:
            subprocess.run(["cp", "--sparse=always", "--reflink=auto", OUT / file, dest],
                           check=True)
        with dest.open("r+b") as f:
            for offset in offsets:
                f.seek(offset)
                byte = f.read(1)[0]
                f.seek(offset)
                f.write(bytes([byte ^ 1]))
        return dest

    log = boot("pcie-empty", "TGPU storage: root port failed", TGPU_TEST_EMPTY_PORT="1",
               forbidden=("DDT2 active", "TGPU NVMe:", "S1 misc committed", "Starting kernel"))
    require(log, "RP 00:09.0 slot empty")
    # Invalidate the primary and backup GPT signatures on a disposable disk.
    log = boot("nvme-layout", "shutdown complete, RDY=0 BME=0 DDTP=OFF",
               TGPU_NVME=corrupt("nvme.img", 512, (16 << 30) - 512),
               forbidden=("S1 misc committed", "Starting kernel"))
    require_order(log, "07:00.0 ready", "invalid NVMe layout", "shutdown complete")
    print("PASS empty PCIe port and invalid GPT cleanup", flush=True)
    for name, offset, reason in (("S1-header", 480, "GBI trust check failed"),
                                 ("S2-body", 4098, "bad payload digest, SE"),
                                 ("S2-pm", 0x11002, "bad payload digest, PM"),
                                 ("S2-pbl", 0x21002, "bad payload digest, SPL"),
                                 ("S2-runtime", 0x100002, "bad payload digest, FIT head"),
                                 ("S2-uboot", 0x200002, "bad payload digest, FIT tail"),
                                 ("S3-key", 24, "GBI trust check failed"),
                                 ("S3-root", 608, "GBI trust check failed")):
        rejected(name, reason, TGPU_FLASH=corrupt("flash.bin", *(s + offset for s in SLOTS)))
    firmware = bytearray((OUT / "firmware.itb").read_bytes())
    sig = subprocess.check_output(["fdtget", "-t", "bx", OUT / "firmware.itb",
                                   "/configurations/boot/signature-1", "value"])
    signature = bytes(int(b, 16) for b in sig.split())
    firmware[firmware.index(signature)] ^= 1
    log = boot("S2-spl", "SPL: failed to boot", TGPU_FLASH=sign_fixture(tmp, firmware),
               forbidden=("OpenSBI v", "Starting kernel"))
    require(log, "GBI A verified", "Failed to verify required signature")
    print("PASS S2-spl", flush=True)
    for name, start, offset in (("S2-os", 1, 1024), ("boot-chain", 9, 8192),
                                ("init_boot", 137, 4200), ("vendor_boot", 169, 4200),
                                ("dtbo", 201, 128), ("vbmeta", 205, 320)):
        disk = corrupt("nvme.img", (start << 20) + offset)
        log = boot(name, READY, TGPU_NVME=disk)
        require(log, "OS slot A rejected", "OS slot B confirmed", "vendor_b -> verity")
        if name != "S2-os":
            require(log, "AVB verification failed")
        print("PASS", name, "fallback", flush=True)
    disk = corrupt("nvme.img", (1 << 20) + 1024, (5 << 20) + 1024)
    log = boot("S2-recovery", "TGPU: minifastboot", TGPU_NVME=disk,
               forbidden=("Starting kernel",))
    require(log, "OS slot A rejected", "OS slot B rejected", "OS Authentication Fail")
    data = (OUT / "s2-0.itb").read_bytes()
    command = f"download:{len(data):08x}\n".encode() + data + b"flash:s2_a\nset_active:a\n"
    log = boot("S2-repair", READY, command, prompt="TGPU: minifastboot", TGPU_NVME=disk)
    require(log, "OKAY", "OS slot A confirmed")
    log = boot("S2-confirmed", READY, TGPU_NVME=disk)
    require(log, "boot_a previously confirmed", "slot=a remaining=6 success=1")
    print("PASS signed S2 repair and confirmed slot", flush=True)
    misc = 16367 << 20
    with disk.open("rb") as f:
        f.seek(misc)
        copies = [f.read(512), f.read(512)]
    latest = max(copies, key=lambda record: struct.unpack_from("<I", record, 4)[0])
    if latest[24] or log.count("OS slot A confirmed") != 1:
        raise RuntimeError("boot-ok did not clear the confirmed A handoff counter")
    disk = corrupt("nvme.img", misc + 512)
    log = boot("misc-backup", READY, TGPU_NVME=disk)
    require(log, "OS slot A confirmed")
    # Break system_a only after a confirmed boot. B must remain usable.
    with disk.open("r+b") as f:
        f.seek((208 << 20) + 1024)
        byte = f.read(1)[0]
        f.seek(-1, os.SEEK_CUR)
        f.write(bytes([byte ^ 1]))
    for attempt in range(1, 4):
        log = boot(f"S9-confirmed-{attempt}", "root verification failed", TGPU_NVME=disk,
                   forbidden=("OS slot A confirmed", "NVMe boot_b"))
        require(log, "slot=a remaining=6 success=1", f"pending={attempt}\n")
    log = boot("S9-confirmed-fallback", READY, TGPU_NVME=disk,
               forbidden=("NVMe boot_a previously confirmed",))
    require_order(log, "slot A disabled after 3 unacknowledged handoffs",
                  "NVMe boot_b attempt 1", "OS slot B confirmed")
    print("PASS confirmed slot failure budget and fallback", flush=True)
    boot("misc-invalid", "TGPU: minifastboot", TGPU_NVME=corrupt("nvme.img", misc, misc+512),
         forbidden=("Starting kernel",))
    lp = (207 << 20) + 3 * 4096
    log = boot("lp-backup", READY, TGPU_NVME=corrupt("nvme.img", lp))
    require(log, "primary LP rejected, trying backup")
    boot("lp-invalid", "root verification failed", TGPU_NVME=corrupt("nvme.img", lp, lp+8192),
         forbidden=("Linux on verified NVMe root",))
    print("PASS misc and LP redundancy", flush=True)
    otp = bytearray((OUT / "otp.bin").read_bytes())
    with (OUT / "flash.bin").open("rb") as f:
        f.seek(SLOTS[0] + 12)
        version = int.from_bytes(f.read(4), "little")
    if version >= 32:
        raise ValueError("S4 needs a development image below the 32-bit fuse limit")
    otp[56:60] = ((1 << (version + 1)) - 1).to_bytes(4, "little")
    test_otp = tmp / "test.otp"
    test_otp.write_bytes(otp)
    rejected("S4-rollback", "firmware below rollback floor", TGPU_OTP=test_otp)
    log = boot("S4-os", "TGPU: OS Authentication Fail", TGPU_OTP=test_otp,
               TGPU_FLASH=sign_fixture(tmp, version=version+1), forbidden=("Starting kernel",))
    require(log, "OS slot A rejected", "OS slot B rejected")
    print("PASS S4-os", flush=True)
    root = corrupt("nvme.img", 208 * 1024**2 + 1024)
    log = boot("S5-root", "root verification failed", TGPU_NVME=root,
               forbidden=("Linux on verified NVMe root",))
    require(log, "corrupted")
    print("PASS S5-root", flush=True)
    for attempt in range(2, 8):
        log = boot(f"S9-retry{attempt}", "root verification failed", TGPU_NVME=root)
        require(log, f"NVMe boot_a attempt {attempt}", f"slot=a remaining={7-attempt} success=0")
    log = boot("S9-os", READY, TGPU_NVME=root)
    require(log, "NVMe boot_b attempt 1", "OS slot B confirmed", "tgpu.slot=1")
    with root.open("rb") as f:
        f.seek(16367 << 20)
        copies = [f.read(512), f.read(512)]
    if any(zlib.crc32(s[:508]) != struct.unpack_from("<I", s, 508)[0] for s in copies):
        raise RuntimeError("bad metadata checksum")
    latest = max(struct.unpack_from("<4I8B", s) for s in copies)
    if latest[2] != 1 or latest[5:8] != (0, 0, 0) or latest[9:] != (1, 1, 6):
        raise RuntimeError("B was not confirmed, counters: " + str(latest))
    print("PASS S9-os retries and acknowledgement", flush=True)
    unsigned = (OUT / "kernel/drivers/gpu/tgpu/tgpu.ko").stat().st_size
    if unsigned >= (OUT / "tgpu.ko").stat().st_size:
        raise ValueError("Expected a signed copy of the kernel module")
    # Corrupt only RAM-backed files in the running guest. Reload after each
    # failure so that an unrelated broken probe cannot pass a negative test.
    log = boot("S6-S7", "reboot: Power down", f"""
/bin/busybox rmmod tgpu || poweroff -f
head -c {unsigned} /lib/modules/tgpu.ko > /tmp/unsigned.ko
if insmod /tmp/unsigned.ko; then poweroff -f; fi
/bin/busybox cp /lib/firmware/tgpu/rv32.bin /tmp/fw
echo X | /bin/busybox dd of=/tmp/fw conv=notrunc
mount -o bind /tmp/fw /lib/firmware/tgpu/rv32.bin || poweroff -f
insmod /lib/modules/tgpu.ko || poweroff -f
[ ! -c /dev/accel/accel0 ] || poweroff -f
/bin/busybox rmmod tgpu && /bin/busybox umount /lib/firmware/tgpu/rv32.bin && insmod /lib/modules/tgpu.ko && tgpu-vec-add 0
""")
    require(log, "RV32 firmware refused", "accel0 dma RV32 vec_add: 32/32")
    if not re.search(r"unsigned module|Key was rejected|Loading of unsigned", log, re.I):
        raise RuntimeError("S6 unsigned module rejection was not observed")
    print("PASS S6-module S7-firmware", flush=True)
    otp = bytearray((OUT / "otp.bin").read_bytes())
    otp[4:8] = (2).to_bytes(4, "little")
    test_otp.write_bytes(otp)
    rejected("S8-unlocked", TGPU_OTP=test_otp)
    # Exercise the production lock with a disposable policy and test keys.
    otp[60:64] = (1).to_bytes(4, "little")
    (tmp / "otp.bin").write_bytes(otp)
    subprocess.run(["bash", "platform/boot/bootrom/build.sh", tmp,
                    ROOT / "u-boot-2025.10"], check=True, cwd=ROOT)
    prod = tmp / "brom.elf"
    log = boot("S8-production", "production guest shell disabled", TGPU_BROM=prod,
               TGPU_OTP=tmp / "otp.bin", forbidden=(READY, "=> ", "[DEBUG] [", "[TRACE] [",
                                                   "initcall_debug", "compute ring base="))
    require(log, "tgpu.life=2", " confirmed")
    rejected("S8-debug", TGPU_OTP=test_otp, TGPU_BROM=prod)
    print("PASS S8-production shell locked", flush=True)
    log = boot("S9-fallback", READY, TGPU_FLASH=corrupt("flash.bin", SLOTS[0]+4096))
    require(log, "GBI A rejected, trying B", "GBI B verified", "Linux on verified NVMe root")
    print("PASS S9-fallback", flush=True)
    test_otp.write_bytes(bytes(4096))
    rejected("S10-blank-prod", TGPU_OTP=test_otp, TGPU_BROM=prod)
    log = boot("S10-blank-dev", READY, TGPU_OTP=test_otp)
    require(log, "WARNING blank OTP", "GBI A verified", " verified, version ")
    print("PASS S10-blank-dev", flush=True)


if __name__ == "__main__":
    LOG.mkdir(exist_ok=True)
    if sys.argv[1:] == ["test"]:
        smoke()
        restart()
        stop_timeout()
    elif sys.argv[1:] == ["bench"]:
        benchmark()
    elif sys.argv[1:] == ["trace"]:
        capture()
    elif sys.argv[1:] == ["security"]:
        with tempfile.TemporaryDirectory(prefix="tgpu-images-") as temp:
            security(Path(temp))
    else:
        sys.exit("Specify test, bench, trace or security")
