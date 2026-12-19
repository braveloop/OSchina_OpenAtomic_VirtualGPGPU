#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Allocate a private boot directory and read QEMU's two timestamped UARTs."""
import argparse
from datetime import datetime, timezone
import heapq
import os
from pathlib import Path
import re
import sys
import tempfile
import time


# QEMU timestamps the first byte of each TX line, in UTC. A console prompt
# can be visible before the newline arrives. Never parse an RX command stream.
STAMP = re.compile(rb"(?m)^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?Z) ")
MILESTONES = (
    "TGPU BROM:", "TGPU SE:", "TGPU PM:", "U-Boot SPL", "OpenSBI v",
    "U-Boot 20", "TGPU PCIe: RP ", "TGPU IOMMU:", "TGPU NVMe:", "TGPU:",
    "Starting kernel", "Linux version ", "Run /init ", "Run tgpu-vec-add",
    "reboot: ", "Kernel panic", "SPL: failed", "ERROR:", "TGPU storage:",
    "TGPU PCIe: link timeout", "TGPU S1:", "Failed to verify required signature",
)


def create(root):
    root = Path(root).resolve()
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    prefix = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ-")
    session = Path(tempfile.mkdtemp(prefix=prefix, dir=root))
    for uart in ("se", "ap"):
        (session / (uart + ".log")).touch(mode=0o600)
    # Publish only a complete pair, including when multiple tests start at once.
    link = session / ".latest"
    link.symlink_to(session.name)
    os.replace(link, root / "latest")
    return session


def plain(session, port):
    data = (session / (port + ".log")).read_bytes()
    return STAMP.sub(b"", data).replace(b"\r", b"").decode(errors="replace")


def records(src, port, follow):
    while True:
        offset = src.tell()
        line = src.readline()
        if not line:
            return
        # A single UART line can span many host writes, including its timestamp.
        if follow and not line.endswith(b"\n"):
            src.seek(offset)
            return
        match = STAMP.match(line)
        if match:
            stamp = datetime.fromisoformat(match[1].decode()[:-1] + "+00:00")
            body = line[match.end():].rstrip(b"\r\n").decode(errors="replace")
            yield stamp, port, body


def timeline(session, follow=False, latest=None):
    with (session / "se.log").open("rb") as se, (session / "ap.log").open("rb") as ap:
        while True:
            yield from heapq.merge(records(se, "SE", follow), records(ap, "AP", follow),
                                   key=lambda row: row[0])
            if not follow or (latest and latest.resolve() != session):
                return
            time.sleep(0.1)


def prefix(seconds, port):
    return f"[{seconds:.6f}s] [{port}] "


LEVELS = ("ERROR", "WARN", "INFO", "DEBUG", "TRACE")
TAGGED = re.compile(r"^\[(ERROR|WARN|INFO|DEBUG|TRACE)\] \[(\w+)\] (.*)$")
SYSLOG = re.compile(r"^<(\d{1,3})>")
STAGES = (("U-Boot SPL", "SPL"), ("OpenSBI v", "OpenSBI"), ("U-Boot 20", "U-BOOT"),
          ("Linux version ", "LINUX"), ("Run /init ", "INIT"), ("TGPU: init ", "INIT"),
          ("Run tgpu-vec-add ", "INIT"))
MODULES = (("TGPU BROM:", "BROM"), ("TGPU SE:", "SE"), ("TGPU PM:", "PM"),
           ("TGPU PCIe:", "PCIE"), ("TGPU IOMMU:", "IOMMU"), ("TGPU NVMe:", "NVME"),
           ("TGPU storage:", "STORAGE"), ("TGPU S1:", "S1"), ("TGPU: S1 ", "S1"),
           ("TGPU: NVMe boot_", "S1"), ("TGPU: S2 ", "S2"), ("TGPU: AVB ", "AVB"),
           ("tgpu ", "GPU"), ("nvme", "NVME"), ("pci ", "PCIE"), ("iommu:", "IOMMU"),
           ("riscv-iommu", "IOMMU"), ("TGPU: OS slot ", "S1"))


class BootView:
    """Presentation only. Never use a filtered record to decide boot state."""
    def __init__(self, level=None):
        name = (level or os.environ.get("LOG_LEVEL") or "DEBUG").upper()
        self.mode = name
        self.level = {"NORMAL": "DEBUG", "RELEASE": "INFO"}.get(name, name)
        if self.level not in LEVELS:
            raise SystemExit("LOG_LEVEL must be ERROR, WARN, INFO, DEBUG, TRACE, NORMAL or RELEASE")
        self.phase = "SPL"

    def format(self, seconds, port, line):
        if not line:
            return None
        tagged = TAGGED.match(line)
        if tagged:
            level, module, body = tagged.groups()
        else:
            pri = SYSLOG.match(line) if port == "AP" else None
            body = line[pri.end():] if pri else line
            if port == "AP":
                for marker, phase in STAGES:
                    if body.startswith(marker):
                        self.phase = phase
                        break
            module = "BROM" if port == "SE" else self.phase
            if body.startswith("TGPU: OS slot ") and body.endswith(" confirmed"):
                module = "INIT"
            else:
                for marker, tag in MODULES:
                    if body.startswith(marker):
                        module = tag
                        break
            if pri:
                level = ("ERROR", "ERROR", "ERROR", "ERROR", "WARN", "INFO",
                         "INFO", "DEBUG")[int(pri[1]) & 7]
                if body.startswith(("initcall ", "calling  ")):
                    module = "INITCALL"
            elif re.search(r"\b(?:ERROR|Error|failed|failure|refused|invalid|timeout|panic|"
                           r"Authentication Fail|bad payload|below rollback|not closed|"
                           r"slot empty|did not return to OFF)\b", body):
                level = "ERROR"
            elif re.search(r"\b(?:WARNING|WARN|rejected|disabled after|trying backup)\b", body):
                level = "WARN"
            else:
                level = "INFO"
        if LEVELS.index(level) > LEVELS.index(self.level):
            return None
        if self.mode == "NORMAL" and level == "DEBUG" and module == "INITCALL" and body.startswith("calling  "):
            return None
        return prefix(seconds, port) + f"[{level}] [{module}] {body}"


def milestone(line):
    line = SYSLOG.sub("", line)
    return (line.startswith(MILESTONES) or line.startswith("[DEBUG] [BROM] M-mode verifier")
            or (line.startswith("tgpu ") and ": accel" in line))


# The next useful check when the log ends at this stage. A missing banner
# alone is not proof of a failure (the guest may still be running).
CHECKS = (
    (("TGPU BROM:", "[DEBUG] [BROM] M-mode verifier"), "BROM", "核对 OTP、GBI 校验及备用包记录"),
    ("TGPU SE:", "SE", "查 RAM 检查和 PM 装载"),
    ("TGPU PM:", "PM", "查 PBL、控制树和 FIT 的校验结果"),
    ("U-Boot SPL", "PBL", "查 SPL 控制树和 FIT 签名"),
    ("OpenSBI v", "OpenSBI", "查下一阶段的入口地址和控制树"),
    ("U-Boot 20", "U-Boot", "查启动盘所在的 PCIe 端口"),
    ("TGPU NVMe: shutdown complete", "启动盘已交接", "查 booti 装载地址和内核入口"),
    (("TGPU PCIe:", "TGPU IOMMU:", "TGPU NVMe:"), "启动盘", "查 PCIe 链路、DMA 授权和 NVMe 队列"),
    (("TGPU: S1 ", "TGPU: NVMe boot_", "TGPU: OS slot "), "S1", "查 misc 选槽、剩余次数和 S2 校验"),
    ("TGPU: S2 ", "S2", "查 vbmeta、启动镜像和装载结果"),
    (("Starting kernel", "Linux version "), "Linux", "查内核入口、设备树和 /init"),
    (("Run /init ", "TGPU: init "), "init", "查根分区校验、挂载和切根"),
    (("TGPU: Linux on verified", "tgpu "), "GPU 驱动", "查六张卡的 probe 和 boot-ok"),
)


def report(rows):
    view = BootView()
    counts = {"SE": 0, "AP": 0}
    start = elapsed = None
    visible = 0
    stage, hint = "等待首条日志", "查 QEMU 启动错误、BROM 和两路串口后端"
    firmware = slot = "未确认"
    seen_spl = False
    rejected = False
    settled = False
    last = ""
    notes = []
    for stamp, port, line in rows:
        if start is None:
            start = stamp
        if line:
            counts[port] += 1
            visible += view.format((stamp - start).total_seconds(), port, line) is not None
        if port == "AP" and (line.startswith("Run tgpu-vec-add ") or
                             line == "TGPU: production guest shell disabled"):
            elapsed = (stamp - start).total_seconds()
            break
        if settled:
            continue  # Count remaining lines without overwriting the first failure or confirmation.
        line = SYSLOG.sub("", line)
        if not milestone(line):
            continue
        last = f"[{port}] {line}"
        if port == "SE":
            if line == "TGPU BROM: Authentication Fail":
                rejected = True
                continue
            if re.search(r"bad payload|failed|invalid|rejected|below rollback|not closed", line):
                notes.append(last)
            match = re.match(r"TGPU BROM: GBI ([AB]) verified\b", line)
            if match:
                firmware = match[1]
                stage, hint = "SE 验证通过", "等待 AP 的 U-Boot SPL，若持续无输出请查 hart 放行、SPL 入口和 AP 接线"
                continue
        else:
            seen_spl |= line.startswith("U-Boot SPL")
            if line.startswith("TGPU S1:"):
                stage, hint = "S1 报错", "查分区布局、misc 读写和 S1 的停止原因"
                settled = True
                continue
            if re.match(r"TGPU: OS slot [AB] (rejected|disabled)", line):
                notes.append(last)
            match = re.fullmatch(r"TGPU: OS slot ([AB]) confirmed", line)
            if match:
                slot = match[1]
                stage, hint = "系统槽已确认", ""
                settled = True
                if not seen_spl or firmware == "未确认":
                    hint = "启动记录不完整，缺少 SE 验证或 AP 的 SPL 横幅"
                continue
            if line.startswith(("TGPU storage:", "TGPU NVMe: handoff refused",
                                "TGPU: root verification failed", "TGPU: accelerator setup",
                                "Kernel panic", "SPL: failed", "Failed to verify required signature")):
                stage = f"{stage} 报错"
                settled = True
                continue
            if line.startswith("TGPU: OS Authentication Fail"):
                stage, hint = "系统槽不可用", "检查两槽的验证结果和恢复入口"
                continue
            if line.startswith("TGPU: minifastboot"):
                stage, hint = "开发态恢复", "在 AP 口查看恢复协议，等待修复后重新选槽"
                continue
        for prefix, label, check in CHECKS:
            if line.startswith(prefix):
                stage, hint = label, check
                break
    if rejected:
        stage, hint = "BROM 拒绝启动", "查看 SE 的首条拒绝原因，检查 OTP 与固件包"
        if seen_spl:
            hint = "异常交接，认证失败后仍有 SPL 输出，请检查放行条件和日志来源"
    print(f"启动阶段　{stage}　　NOR 固件包 {firmware}　　NVMe 系统槽 {slot}")
    print(f"串口非空行　SE {counts['SE']}　AP {counts['AP']}　合计 {sum(counts.values())}"
          f"　{view.mode} 显示 {visible} 行")
    if elapsed is not None:
        print(f"启动耗时　{elapsed:.3f} 秒")
    for note in dict.fromkeys(notes):
        print(f"异常记录　{note}")
    if last:
        print(f"阶段记录　{last}")
    if hint:
        print(f"继续检查　{hint}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, nargs="?")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--new", action="store_true", help="allocate a new session under directory")
    mode.add_argument("--status", action="store_true", help="explain the last boot stage and any fallback")
    mode.add_argument("--follow", "-f", action="store_true", help="follow complete lines as they arrive")
    parser.add_argument("--summary", action="store_true", help="show just boot milestones")
    parser.add_argument("--port", choices=("se", "ap"))
    args = parser.parse_args()
    root = Path(os.environ.get("OUT") or "build/linux-stack") / "boot-logs"
    if args.new:
        print(create(args.directory or root))
        return
    if args.status and (args.port or args.summary):
        parser.error("--status requires both complete UART logs")
    latest = root / "latest" if args.follow and not args.directory else None
    if latest and not latest.exists():
        print(f"等待启动　{latest}", file=sys.stderr, flush=True)
        while not latest.exists():
            time.sleep(0.1)
    while True:
        session = (args.directory or root / "latest").resolve()
        if not all((session / f"{p}.log").is_file() for p in ("se", "ap")):
            parser.error(f"missing UART logs in {session}")
        rows = timeline(session, args.follow, latest)
        if args.status:
            report(rows)
            return
        if args.follow:
            print(f"串口目录　{session}", file=sys.stderr, flush=True)
        start = None
        view = BootView()
        for stamp, port, line in rows:
            if start is None:
                start = stamp
            if args.port and port.lower() != args.port:
                continue
            formatted = view.format((stamp - start).total_seconds(), port, line)
            if formatted and (not args.summary or milestone(line)):
                print(formatted, flush=args.follow)
        if not latest:
            return


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
