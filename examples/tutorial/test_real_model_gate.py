#!/usr/bin/env python3
"""Small malformed-log checks for the production performance parser."""

import unittest

from real_model_gate import parse_performance


def record(mode, prompt, generated, steps, prefill_us, decode_us):
    total_us = prefill_us + decode_us
    perf = (f"QWEN PERF mode={mode} execution=user prompt={prompt} "
            f"generated={generated} ttft_ms={prefill_us // 1000} "
            f"prefill_tps_milli={prompt * 1_000_000_000 // prefill_us} "
            f"decode_tps_milli={(generated - 1) * 1_000_000_000 // decode_us} "
            f"e2e_tps_milli={generated * 1_000_000_000 // total_us} "
            f"prefill_us={prefill_us} decode_us={decode_us} total_us={total_us}")
    graph = (f"QWEN GRAPH mode={mode} execution=user "
             f"decode_graph_launches={steps} nodes={steps * 219} "
             f"submissions={steps} legacy={steps * 220} "
             f"saved={steps * 219} waits=1")
    return perf + "\n" + graph + "\n"


GOOD = ("QWEN PERF SNAPSHOT phase=baseline\n" +
        record("regression", 20, 8, 27, 10000, 7000) +
        record("challenge", 29, 42, 70, 29000, 41000))


class PerformanceParserTest(unittest.TestCase):
    def test_two_modes(self):
        parsed = parse_performance(GOOD, 1)
        self.assertEqual(parsed["regression"]["tok_s"]["decode"], "1000.000")
        self.assertEqual(parsed["challenge"]["gpu_steps"], 70)

    def test_snapshot_only(self):
        with self.assertRaises(RuntimeError):
            parse_performance("QWEN PERF SNAPSHOT phase=baseline\n", 1)

    def test_duplicate_mode(self):
        with self.assertRaises(RuntimeError):
            parse_performance(GOOD + record("regression", 20, 8, 27, 10000, 7000), 1)

    def test_decode_off_by_one(self):
        with self.assertRaises(RuntimeError):
            parse_performance(GOOD.replace("decode_tps_milli=1000000",
                                           "decode_tps_milli=1142857", 1), 1)

    def test_arithmetic(self):
        with self.assertRaises(RuntimeError):
            parse_performance(GOOD.replace("e2e_tps_milli=470588",
                                           "e2e_tps_milli=470589", 1), 1)

    def test_zero_time(self):
        with self.assertRaises(RuntimeError):
            parse_performance(GOOD.replace("prefill_us=10000", "prefill_us=0", 1), 1)

    def test_total_mismatch(self):
        with self.assertRaises(RuntimeError):
            parse_performance(GOOD.replace("total_us=17000", "total_us=17001", 1), 1)


if __name__ == "__main__":
    unittest.main()
