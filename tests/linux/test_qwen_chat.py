#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the real serial console on a disposable NVMe copy."""
import os
from pathlib import Path
import pty
import select
import signal
import subprocess
import tempfile
import termios
import time

import check


def tokenizer(tmp):
    with (tmp / "qwen_vocab.inc").open("wb") as vocab:
        subprocess.run(["python3", "userspace/qwen/build_vocab.py"], stdout=vocab, check=True)
    binary = tmp / "tokenizer-test"
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                    "-Iuserspace/qwen", "-I", tmp, "tests/linux/qwen_tokenizer.c",
                    "userspace/qwen/tokenizer.c", "-o", binary], check=True)
    if subprocess.check_output([binary]).decode() != "café 中文 🐈 123 <|im_end|>\n":
        raise RuntimeError("UTF-8 token round trip failed")
    print("PASS Qwen tokenizer, NFC, split UTF-8 and special-token isolation", flush=True)


def session(tmp):
    disk = tmp / "chat.img"
    check.fresh_disk(disk)
    log = check.bootlog.create(check.LOG / "chat")
    env = dict(os.environ, OUT=str(check.OUT), TGPU_NVME=str(disk),
               TGPU_UART_DIR=str(log), LOG_LEVEL="WARN", TGPU_QWEN_CARDS="auto")
    master, slave = pty.openpty()
    attrs = termios.tcgetattr(slave)
    proc = subprocess.Popen(["bash", "platform/qemu/virt.sh"], stdin=slave,
                            stdout=slave, stderr=slave, env=env, start_new_session=True)
    pending = bytearray()

    def expect(marker):
        deadline = time.monotonic() + 90
        while marker.encode() not in pending:
            if proc.poll() is not None or time.monotonic() >= deadline:
                raise RuntimeError(f"Expected {marker!r} in {log}, got {pending[-400:]!r}")
            if select.select([master], [], [], 0.25)[0]:
                pending.extend(os.read(master, 8192))
        before, _, pending[:] = pending.partition(marker.encode())
        return before.decode().replace("\r", "")

    def send(line):
        os.write(master, (line + "\r").encode())

    try:
        expect("按 Enter 进入命令行")
        send("")
        expect("~ # ")
        send("qwen tgpu=2")
        expect("Usage: qwen tgpu=1 | qwen tgpu=6")
        expect("~ # ")
        for cards in (1, 6):
            send(f"qwen tgpu={cards}")
            expect(f"Qwen2-0.5B-Instruct | tgpu={cards}")
            expect("You > ")
            for question, keyword in (("我叫小林。请只回复我的名字。", "小林"),
                                      ("我刚才说我叫什么？", "小林"),
                                      ("/clear", None),
                                      ("What is the capital of Japan? Answer in one word.", "Tokyo")):
                send(question)
                if keyword:
                    expect("Qwen > ")
                    reply = expect("You > ").strip()
                    if keyword not in reply:
                        raise RuntimeError(f"{question} -> {reply!r}")
                else:
                    expect("已清空对话")
                    expect("You > ")
            send("/exit")
            expect("~ # ")
            print(f"PASS chat tgpu={cards}, follow-up, clear, English, exit", flush=True)
        send("tgpu-vec-add 5")
        expect("32/32 lanes")
        send("poweroff -f")
        expect("reboot: Power down")
        if proc.wait(timeout=10) or attrs != termios.tcgetattr(slave):
            raise RuntimeError("Guest shutdown or TTY restoration failed")
    finally:
        if proc.poll() is None:
            os.killpg(proc.pid, signal.SIGTERM)
            proc.wait(timeout=10)
        os.close(master)
        os.close(slave)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="tgpu-chat-") as tmp:
        tokenizer(Path(tmp))
        session(Path(tmp))
