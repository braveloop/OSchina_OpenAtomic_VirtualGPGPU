#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the interactive console without a boot disk."""
import io
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "platform/qemu"))
from console import Console


class ConsoleTest(unittest.TestCase):
    def setUp(self):
        self.out = io.BytesIO()
        self.tty = Console(True, self.out.write)

    def test_boot_seconds_span_both_uarts_and_stop_before_enter(self):
        se = io.BytesIO(
            b"2026-12-19T23:59:59.900000Z TGPU BROM: checking GBI A\r\n"
            b"2026-12-19T23:59:59.954321Z TGPU PM: hart gate closed\r\n")
        ap = io.BytesIO(
            b"2026-12-20T00:00:00.020000Z \r\n"
            b"2026-12-20T00:00:00.020123Z U-Boot SPL\r\n"
            b"2026-12-20T00:00:03.000000Z TGPU: OS slot A confirmed\r\n"
            b"2026-12-20T00:00:03.025678Z Run tgpu-vec-add 0\r\n")
        tty = Console(True, self.out.write, ap)
        tty.drain_se(se)
        tty.ap(b"\r")
        self.assertIn("[0.120000s] [SE → AP]", self.out.getvalue().decode())
        tty.ap(b"\nU-Boot SPL\r\nTGPU: OS slot A confirmed\r\nRun tgpu-")
        self.assertNotIn("已就绪", self.out.getvalue().decode())
        tty.ap(b"vec-add 0\r\n~ # ")
        seen = self.out.getvalue().decode()
        self.assertIn("2026-12-19 23:59:59.900000 UTC", seen)
        self.assertIn("[0.000000s] [SE] [INFO] [BROM] TGPU BROM:", seen)
        self.assertIn("[0.054321s] [SE] [INFO] [PM] TGPU PM:", seen)
        self.assertIn("[0.120123s] [AP] [INFO] [SPL] U-Boot SPL", seen)
        self.assertIn("[3.100000s] [AP] [INFO] [INIT] TGPU: OS slot A confirmed", seen)
        self.assertIn("[3.125678s] [AP] [INFO] [INIT] Run tgpu-vec-add 0", seen)
        self.assertIn("启动耗时 3.126 秒", seen)
        tty.keys(b"\r")
        tty.ap(b"id\r\nuid=0\r\n~ # ")
        self.assertEqual(self.out.getvalue()[len(seen.encode()):], b"~ # id\r\nuid=0\r\n~ # ")

    def test_failed_ap_log_does_not_block_shell_or_reuse_wrong_time(self):
        ap = io.BytesIO(b"2026-12-19T08:00:00Z U-Boot SPL\r\n")
        tty = Console(True, self.out.write, ap)
        tty.ap(b"U-Boot SPL\r\n")
        ap.close()
        tty.ap(b"Starting kernel ...\r\nRun tgpu-vec-add 0\r\n~ # ")
        self.assertEqual(self.out.getvalue().decode().count("估算"), 1)
        tty.keys(b"\r")
        self.assertEqual(tty.keys(b"id\r"), b"id\r")

    def test_handoff_and_activation(self):
        self.tty.drain_se(io.BytesIO(b"2026-12-19T13:00:00Z TGPU BROM: GBI B verified\r\n"))
        self.assertFalse(self.tty.keys(b"echo early\r"))
        for byte in b"\r\nU-Boot SPL\r\nRun tgpu-vec-add [card ordinal]\r\n~ # ":
            self.tty.ap(bytes([byte]))
        seen = self.out.getvalue().decode()
        self.assertLess(seen.index("GBI B verified"), seen.index("SE → AP"))
        self.assertLess(seen.index("SE → AP"), seen.index("U-Boot SPL"))
        self.assertEqual(seen.count("SE → AP"), 1)
        self.assertIn("按 Enter", seen)
        self.assertNotIn("~ #", seen)
        self.assertFalse(self.tty.keys(b"unexpected\r"))
        self.assertFalse(self.tty.keys(b"\r"))
        self.assertTrue(self.out.getvalue().endswith(b"~ # "))
        self.assertEqual(self.tty.keys(b"ls\r\x03"), b"ls\r\x03")
        self.tty.ap(b"\x1b[K~ # ")
        self.assertTrue(self.out.getvalue().endswith(b"\x1b[K~ # "))

    def test_no_ap_on_rejection(self):
        self.tty.drain_se(io.BytesIO(b"2026-12-19T13:00:00Z TGPU BROM: Authentication Fail\r\n"))
        self.assertIn(b"Authentication Fail", self.out.getvalue())
        self.assertNotIn(b"AP", self.out.getvalue())
        self.assertNotIn("启动耗时", self.out.getvalue().decode())
        self.assertFalse(self.tty.keys(b"\r"))

    def test_filter_keeps_zero_handoff_errors_and_shell(self):
        tty = Console(True, self.out.write, io.BytesIO(
            b"2026-12-19T12:00:01Z <7>calling  init_foo\r\n"
            b"2026-12-19T12:00:02Z <3>pci error\r\n"
            b"2026-12-19T12:00:03Z Run tgpu-vec-add 0\r\n"), level="ERROR")
        tty.drain_se(io.BytesIO(b"2026-12-19T12:00:00Z [DEBUG] [BROM] start\r\n"))
        tty.ap(b"<7>calling  init_foo\r\n<3>pci error\r\nRun tgpu-vec-add 0\r\n~ # ")
        seen = self.out.getvalue().decode()
        self.assertNotIn("init_foo", seen)
        self.assertNotIn("[DEBUG]", seen)
        self.assertIn("[1.000000s] [SE → AP]", seen)
        self.assertIn("[2.000000s] [AP] [ERROR] [PCIE] pci error", seen)
        self.assertIn("启动耗时 3.000 秒", seen)
        tty.keys(b"\r")
        tty.ap(b"[DEBUG] [S1] shell bytes\n")
        self.assertTrue(self.out.getvalue().endswith(b"~ # [DEBUG] [S1] shell bytes\n"))

    def test_filter_does_not_hide_recovery_commands(self):
        tty = Console(True, self.out.write, level="ERROR")
        tty.ap(b"TGPU: minifastboot\n")
        self.assertEqual(tty.keys(b"getvar:slot-count\r"), b"getvar:slot-count\n")
        tty.ap(b"OKAY2\n")
        self.assertTrue(self.out.getvalue().endswith(b"OKAY2\n"))

    def test_production_cannot_activate(self):
        self.tty.ap(b"TGPU: OS slot A confirmed\r\nTGPU: production guest shell disabled\r\n")
        self.tty.ap(b"Run tgpu-vec-add [card ordinal]\r\n")
        self.assertNotIn(b"Enter", self.out.getvalue())
        self.assertEqual(self.out.getvalue().decode().count("启动耗时"), 1)
        self.assertFalse(self.tty.keys(b"\r"))
        self.assertFalse(self.tty.keys(b"id\r"))

    def test_recovery_input_ends_on_retry(self):
        self.tty.ap(b"TGPU: minifastboot\n")
        self.assertEqual(self.tty.keys(b"getvar:slot-count\r"), b"getvar:slot-count\n")
        self.tty.ap(b"OKAY\nTGPU: NVMe boot_a attempt 1\n")
        self.assertFalse(self.tty.keys(b"test"))

    def test_pipe_does_not_require_an_extra_enter(self):
        pipe = Console(False, self.out.write)
        pipe.ap(b"Run tgpu-vec-add [card ordinal]\n~ # ")
        self.assertEqual(pipe.keys(b"poweroff -f\n"), b"poweroff -f\n")
        self.assertNotIn(b"Enter", self.out.getvalue())


if __name__ == "__main__":
    unittest.main()
