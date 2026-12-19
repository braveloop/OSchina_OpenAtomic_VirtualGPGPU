#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host-side regression tests. No firmware image or writable boot disk needed."""
from contextlib import redirect_stdout
import io
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "platform/qemu"))
import bootlog


def line(second, text):
    return f"2026-12-19T10:11:{second:02d}.000000Z {text}\r\n".encode()


class UartLogTest(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.session = bootlog.create(self.root)
        self.se = self.session / "se.log"
        self.ap = self.session / "ap.log"

    def status(self):
        output = io.StringIO()
        with redirect_stdout(output):
            bootlog.report(bootlog.timeline(self.session))
        return output.getvalue()

    def test_partial_timestamp_and_line(self):
        row = line(1, "TGPU SE: RAM check passed")
        with self.se.open("rb") as src, self.se.open("ab", buffering=0) as writer:
            for chunk in (row[:8], row[8:-1]):
                writer.write(chunk)
                self.assertEqual(list(bootlog.records(src, "SE", True)), [])
            writer.write(row[-1:])
            records = list(bootlog.records(src, "SE", True))
            self.assertEqual([r[2] for r in records], ["TGPU SE: RAM check passed"])
            self.assertEqual(list(bootlog.records(src, "SE", True)), [])
        self.assertEqual(bootlog.plain(self.session, "se"), "TGPU SE: RAM check passed\n")

    def test_levels_and_linux_priorities(self):
        dev = bootlog.BootView("debug")
        self.assertIsNone(dev.format(0, "AP", "[TRACE] [AVB] read boot_a"))
        self.assertEqual(dev.format(0, "AP", "[DEBUG] [GPT] p1 s2_a"),
                         "[0.000000s] [AP] [DEBUG] [GPT] p1 s2_a")
        self.assertIn("[TRACE] [AVB]", bootlog.BootView("trace").format(
            0, "AP", "[TRACE] [AVB] read boot_a"))
        self.assertIn("[INFO] [LINUX]", dev.format(1, "AP", "<5>Linux version 6.18"))
        self.assertIn("[DEBUG] [GPU]", dev.format(2, "AP", "<7>tgpu 0000:01:00.0: BAR0"))
        self.assertIn("[WARN] [LINUX]", dev.format(2, "AP", "<4>warning"))
        self.assertIn("[ERROR] [BROM]", dev.format(3, "SE", "TGPU BROM: Authentication Fail"))
        self.assertTrue(bootlog.milestone("<6>tgpu 0000:01:00.0: accel0, 4096 MiB"))
        with self.assertRaises(SystemExit):
            bootlog.BootView("bogus")

    def test_normal_keeps_initcall_results_and_release_hides_debug(self):
        normal = bootlog.BootView("normal")
        self.assertIsNone(normal.format(0, "AP", "<7>calling  setup @ 1"))
        result = "<7>initcall setup returned 0 after 3 usecs"
        self.assertIn("[DEBUG] [INITCALL]", normal.format(0, "AP", result))
        self.assertIsNone(bootlog.BootView("release").format(0, "AP", result))
        self.assertIn("[WARN]", bootlog.BootView("warn").format(
            0, "SE", "TGPU BROM: GBI A rejected, trying B"))

    def test_latest_changes_without_mixing_sessions(self):
        self.se.write_bytes(line(1, "old"))
        rows = bootlog.timeline(self.session, True, self.root / "latest")
        self.assertEqual(next(rows)[2], "old")
        new = bootlog.create(self.root)
        (new / "ap.log").write_bytes(line(2, "new"))
        self.assertEqual(list(rows), [])
        self.assertEqual((self.root / "latest").resolve(), new)
        self.assertEqual(bootlog.plain(self.session, "se"), "old\n")

    def test_handoff_not_yet_observed(self):
        self.assertIn("等待首条日志", self.status())
        self.se.write_bytes(line(0, "TGPU BROM: GBI A verified"))
        self.assertIn("等待 AP", self.status())
        self.assertNotIn("拒绝启动", self.status())

    def test_status_counts_through_init_without_shell_traffic(self):
        self.se.write_bytes(line(1, "[DEBUG] [BROM] M-mode verifier entry") +
                            line(2, "TGPU BROM: GBI A verified"))
        for ready in ("Run tgpu-vec-add 0", "TGPU: production guest shell disabled"):
            self.ap.write_bytes(line(3, "") + line(4, "U-Boot SPL") +
                                line(5, "TGPU: OS slot A confirmed") +
                                line(6, ready) + line(7, "~ # id"))
            result = self.status()
            self.assertIn("SE 2　AP 3　合计 5", result)
            self.assertIn("启动耗时　5.000 秒", result)

    def test_early_failure_and_unexpected_release(self):
        self.se.write_bytes(line(0, "TGPU BROM: bad payload digest, PM") +
                            line(1, "TGPU BROM: Authentication Fail"))
        self.assertIn("bad payload digest, PM", self.status())
        self.assertIn("BROM 拒绝启动", self.status())
        self.ap.write_bytes(line(2, "U-Boot SPL 2025.10"))
        self.assertIn("异常交接", self.status())

    def test_firmware_and_os_slots_are_independent(self):
        self.se.write_bytes(line(0, "TGPU BROM: GBI A rejected, trying B") +
                            line(1, "TGPU BROM: GBI B verified"))
        self.ap.write_bytes(line(2, "U-Boot SPL 2025.10") +
                            line(3, "TGPU: OS slot A confirmed") +
                            line(4, "TGPU: root verification failed"))
        result = self.status()
        for field in ("NOR 固件包 B", "NVMe 系统槽 A", "GBI A rejected", "系统槽已确认"):
            self.assertIn(field, result)
        self.assertNotIn("root verification failed", result)

    def test_cleanup_does_not_hide_failed_partition_read(self):
        self.ap.write_bytes(line(1, "TGPU S1: invalid NVMe layout") +
                            line(2, "TGPU NVMe: shutdown complete, RDY=0 BME=0 DDTP=OFF"))
        self.assertIn("invalid NVMe layout", self.status())


if __name__ == "__main__":
    unittest.main()
