#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""One host terminal for an early TX-only UART and the interactive AP UART."""
from datetime import datetime, timezone
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import termios
import time
import tty

import bootlog


def display(data):
    sys.stdout.buffer.write(data)
    sys.stdout.buffer.flush()


class Console:
    def __init__(self, interactive, write=display, ap_log=None, level=None):
        self.interactive = interactive
        self.view = bootlog.BootView(level)
        self.write = write
        self.ap_log = ap_log
        self.start = None
        self.state = "se"
        self.pending = bytearray()

    def notice(self, text):
        self.write((text + "\r\n").encode())

    def elapsed(self, stamp):
        if self.start is None:
            self.start = stamp
            self.notice(f"[控制台] 串口计时起点 {stamp:%Y-%m-%d %H:%M:%S.%f} UTC")
        return (stamp - self.start).total_seconds()

    def drain_se(self, src, final=False):
        for stamp, _, line in bootlog.records(src, "SE", follow=not final):
            text = self.view.format(self.elapsed(stamp), "SE", line)
            if text:
                self.notice(text)

    def ap_elapsed(self, line=None):
        # QEMU writes stdout just before ap.log. Peek at the first timestamp
        # for handoff, then consume one record per line, including blank lines.
        if self.ap_log is not None:
            deadline = time.monotonic() + 0.025
            while True:
                try:
                    rows = bootlog.records(self.ap_log, "AP", follow=line is not None)
                    record = next(rows, None)
                    if line is None:
                        self.ap_log.seek(0)
                except (OSError, ValueError):
                    break
                if record is not None:
                    if line is None or record[2] == line.rstrip(b"\r").decode(errors="replace"):
                        return self.elapsed(record[0])
                    break
                if time.monotonic() >= deadline:
                    break
                time.sleep(0.0005)
            # A failed log must neither block the shell nor shift later stamps.
            self.ap_log = None
            self.notice("[控制台] AP 日志时间戳不可用，后续按宿主接收时间估算")
        return self.elapsed(datetime.now(timezone.utc))

    def ap(self, data):
        if self.state == "se":
            self.notice("\r\n" + bootlog.prefix(self.ap_elapsed(), "SE → AP") + "切换到 AP 串口 UART0")
            self.state = "boot"
        if self.state in ("shell", "locked"):
            self.write(data)
            return
        self.pending.extend(data)
        while b"\n" in self.pending:
            line, _, self.pending = self.pending.partition(b"\n")
            if self.state == "recovery" and line.startswith(b"TGPU: NVMe boot_"):
                self.state = "boot"
            if self.state == "enter":
                self.write(line + b"\n")
                continue
            seconds = self.ap_elapsed(line)
            if self.state != "boot":
                self.write(line + b"\n")
                continue
            text = self.view.format(seconds, "AP", line.rstrip(b"\r").decode(errors="replace"))
            if text:
                self.notice(text)
            # Only guest init can announce a development shell. A successful
            # slot confirmation also occurs in production, so it cannot do so.
            if line.rstrip() == b"TGPU: minifastboot":
                self.state = "recovery"
                self.notice("[AP] 已进入 minifastboot 恢复模式，可输入 getvar:slot-count")
                continue
            ready = f"[AP] Linux 已就绪，启动耗时 {seconds:.3f} 秒。"
            if line.startswith(b"Run tgpu-vec-add "):
                if self.interactive:
                    self.state = "enter"
                    self.notice(ready + "按 Enter 进入命令行。正常关机请执行 poweroff -f")
                    continue
                self.state = "shell"
                self.notice(ready + "命令行已接通，使用标准输入")
            elif line.rstrip() == b"TGPU: production guest shell disabled":
                self.state = "locked"
                self.notice(ready + "生产模式只显示日志，未开放命令行")
            else:
                continue
            self.flush()
            return

    def flush(self):
        if self.pending:
            self.write(bytes(self.pending))
            self.pending.clear()

    def keys(self, data):
        if self.state == "enter" and data in (b"\r", b"\n", b"\r\n"):
            self.state = "shell"
            self.flush()  # Release the guest's actual prompt, without a synthetic command.
        elif self.state == "shell":
            return data
        elif self.state == "recovery":
            # S1 terminates text commands with LF. Batch transfers bypass this UI.
            if self.interactive and data.endswith(b"\r"):
                return data[:-1] + b"\n"
            return data
        return b""


def relay(proc, se, console):
    poll = select.poll()
    ap = proc.stdout.fileno()
    poll.register(ap, select.POLLIN)
    reading = console.interactive
    if reading:
        poll.register(0, select.POLLIN)
    while True:
        # Leave piped commands unread until a guest command interpreter is ready.
        if not reading and console.state in ("shell", "recovery"):
            poll.register(0, select.POLLIN)
            reading = True
        ready = dict(poll.poll(10 if console.state == "se" else None))
        if 0 in ready:
            data = os.read(0, 4096)
            if console.interactive and (not data or b"\x1d" in data):
                return 0  # Ctrl+] stops even a guest parked in BootROM.
            if not data:
                poll.unregister(0)
                proc.stdin.close()
            elif payload := console.keys(data):
                proc.stdin.write(payload)
                proc.stdin.flush()
        data = os.read(ap, 16384) if ap in ready else None
        if console.state == "se":
            # Drain the last SE writes *after* observing the first AP byte.
            # A failed authentication produces no AP byte or handoff banner.
            console.drain_se(se, final=data is not None)
        if data == b"":
            console.flush()
            return proc.wait()
        if data:
            console.ap(data)


def main(logs, command):
    console = Console(os.isatty(0))
    saved = termios.tcgetattr(0) if console.interactive else None
    try:
        if saved:
            tty.setraw(0)
        console.notice(f"[SE] UART1  BROM / SE / PM    日志目录 {logs}")
        console.notice(f"[控制台] 日志显示 {console.view.mode}，原始串口记录保留全部级别")
        if saved:
            console.notice("[控制台] 启动期间忽略输入。卡死时按 Ctrl+] 强制退出虚拟机")
        with (logs / "se.log").open("rb") as se, (logs / "ap.log").open("rb") as ap, subprocess.Popen(
                command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            console.ap_log = ap
            try:
                return relay(proc, se, console)
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        proc.kill()
    finally:
        if saved:
            termios.tcsetattr(0, termios.TCSANOW, saved)


def shutdown(signum, frame):
    raise SystemExit(128 + signum)


if __name__ == "__main__":
    for sig in (signal.SIGHUP, signal.SIGTERM):
        signal.signal(sig, shutdown)
    try:
        sys.exit(main(Path(sys.argv[1]), sys.argv[2:]))
    except KeyboardInterrupt:
        sys.exit(130)
