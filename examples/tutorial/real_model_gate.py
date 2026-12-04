#!/usr/bin/env python3
"""Fresh production Qwen gate for the cumulative U59/U60 reference runs."""

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

from build import qemu_files

ROOT = Path(__file__).resolve().parents[2]
OUTPUT = ROOT / "build/tutorial-system/real-model"
EXPECTED = [108386, 6313, 104139, 111728, 103929, 101037, 11319, 151645]
INPUT_DIRS = (ROOT / "rscvos/os", ROOT / "rscvos/userspace",
              ROOT / "rscvos/opensbi-1.2",
              ROOT / "shared")
INPUT_FILES = (ROOT / "rscvos/build.sh", ROOT / "rvosgpgpu.sh",
               ROOT / "scripts/build-rvosgpgpu.sh",
               ROOT / "scripts/run-rvosgpgpu.sh",
               ROOT / "scripts/lib/rvosgpgpu-qemu.sh",
               ROOT / "scripts/prepare-qwen-assets.py",
               ROOT / "scripts/prepare-qwen-shards.sh",
               ROOT / "scripts/compare-qwen-hidden.sh",
               ROOT / "scripts/export-gpgpu-trace.py",
               ROOT / "examples/tutorial/real_model_gate.py",
               ROOT / "examples/tutorial/build.py",
               ROOT / "examples/tutorial/qemu_build.py",
               ROOT / "examples/tutorial/Makefile",
               ROOT / "tgpgpuos/Makefile.rvosgpgpu",
               ROOT / "model-assets/SHA256SUMS")
SKIP_PARTS = {"build", "output", "logs", "cache", "bin", "packagecache",
              ".wraplock", "__pycache__", ".git", ".venv", "pyvenv"}
SOURCE_SUFFIXES = {".c", ".h", ".S", ".s", ".py", ".sh", ".mk",
                   ".dts", ".dtsi", ".ld", ".lds", ".json", ".txt",
                   ".inc", ".in", ".toml"}


def source_fingerprint():
    paths = set(INPUT_FILES)
    qemu_root = ROOT / "tgpgpuos"
    paths.update(path for path in qemu_files()
                 if path != qemu_root / "GNUmakefile" and
                 not SKIP_PARTS.intersection(path.relative_to(qemu_root).parts))
    for directory in INPUT_DIRS:
        paths.update(path for path in directory.rglob("*") if path.is_file()
                     and not SKIP_PARTS.intersection(path.relative_to(directory).parts)
                     and (path.suffix in SOURCE_SUFFIXES or path.name.startswith(
                         ("Makefile", "meson.build", "configure"))))
    digest = hashlib.sha256()
    for path in sorted(paths):
        digest.update(str(path.relative_to(ROOT)).encode() + b"\0")
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest(), len(paths)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def invoke(command, log, env=None):
    with log.open("w", encoding="utf-8") as output:
        result = subprocess.run(command, cwd=ROOT, env=env,
                                stdout=output, stderr=subprocess.STDOUT)
    if result.returncode:
        tail = log.read_text(errors="replace").splitlines()[-24:]
        raise RuntimeError(f"{command[0]} exited {result.returncode}: " +
                           " | ".join(tail))


def tokens(serial, prefix, suffix, count):
    values = re.findall(rf"^{re.escape(prefix)} .* id=(\d+) {suffix}$",
                        serial, re.MULTILINE)
    if len(values) != count:
        raise RuntimeError(f"{prefix}: expected {count}, observed {len(values)}")
    return [int(value) for value in values]


PERF_FIELDS = ("prompt", "generated", "ttft_ms", "prefill_tps_milli",
               "decode_tps_milli", "e2e_tps_milli", "prefill_us",
               "decode_us", "total_us")
PERF_COUNTS = {"regression": (20, 8, 27), "challenge": (29, 42, 70)}


def parse_performance(serial, devices):
    records = {}
    lines = re.findall(r"^QWEN PERF mode=.*$", serial, re.MULTILINE)
    if len(lines) != 2:
        raise RuntimeError("expected exactly two production QWEN PERF records")
    pattern = re.compile(r"QWEN PERF mode=(regression|challenge) execution=user " +
                         " ".join(rf"{field}=(\d+)" for field in PERF_FIELDS))
    for line in lines:
        match = pattern.fullmatch(line)
        if not match or match.group(1) in records:
            raise RuntimeError("duplicate or malformed production QWEN PERF record")
        mode = match.group(1)
        values = dict(zip(PERF_FIELDS, map(int, match.groups()[1:])))
        prompt, generated, steps = PERF_COUNTS[mode]
        prefill = values["prefill_us"]
        decode = values["decode_us"]
        total = values["total_us"]
        expected = {"prefill_tps_milli": prompt * 1_000_000_000 // prefill,
                    "decode_tps_milli": (generated - 1) * 1_000_000_000 // decode,
                    "e2e_tps_milli": generated * 1_000_000_000 // total} if min(
                        prefill, decode, total) > 0 else {}
        if (values["prompt"], values["generated"]) != (prompt, generated) or \
                total != prefill + decode or not expected or \
                values["ttft_ms"] != prefill // 1000 or \
                any(values[key] != number or number <= 0
                    for key, number in expected.items()):
            raise RuntimeError(f"{mode} production performance arithmetic failed")
        values["decode_steps"] = generated - 1
        values["gpu_steps"] = steps
        values["tok_s"] = {key.removesuffix("_tps_milli"): f"{number / 1000:.3f}"
                            for key, number in expected.items()}
        records[mode] = values
    if set(records) != set(PERF_COUNTS):
        raise RuntimeError("production performance modes incomplete")
    graph_lines = re.findall(r"^QWEN GRAPH mode=.*$", serial, re.MULTILINE)
    graph_pattern = re.compile(
        r"QWEN GRAPH mode=(regression|challenge) execution=user "
        r"decode_graph_launches=(\d+) nodes=(\d+) submissions=(\d+) "
        r"legacy=(\d+) saved=(\d+) waits=(\d+)")
    if len(graph_lines) != 2:
        raise RuntimeError("expected exactly two production QWEN GRAPH records")
    for line in graph_lines:
        match = graph_pattern.fullmatch(line)
        if not match:
            raise RuntimeError("malformed production QWEN GRAPH record")
        mode = match.group(1)
        if "graph" in records[mode]:
            raise RuntimeError("duplicate production QWEN GRAPH mode")
        launches, nodes, submissions, legacy, saved, waits = map(int, match.groups()[1:])
        steps = PERF_COUNTS[mode][2]
        if (launches, nodes, submissions, legacy, saved) != (
                steps * devices, steps * 219, steps * devices,
                steps * 220, steps * (220 - devices)) or waits <= 0:
            raise RuntimeError(f"{mode} production Graph contract failed")
        records[mode]["graph"] = dict(decode_graph_launches=launches, nodes=nodes,
                                      submissions=submissions, legacy=legacy,
                                      saved=saved, waits=waits)
    return records


def run_case(card_count, run_id, directory, trace, performance=False):
    label = f"{run_id}-d{card_count}"
    environment = os.environ.copy()
    environment.update(RVOSGPGPU_DEVICE_COUNT=str(card_count),
                       RVOSGPGPU_QWEN_DIAGNOSTIC="0" if performance else "1",
                       RVOSGPGPU_RUN_LABEL=label,
                       RVOSGPGPU_TRACE=str(trace), RVOSGPGPU_CYCLE_TRACE="0",
                       RVOSGPGPU_TRACE_INTERRUPTS="0")
    if performance:
        environment.pop("RVOSGPGPU_FIRMWARE", None)
    log = directory / f"production-{card_count}.log"
    started = time.time_ns()
    invoke([str(ROOT / "rvosgpgpu.sh"), "run"], log, environment)
    serial_path = ROOT / "logs" / f"qwen-nihao-{label}.serial.log"
    if not serial_path.is_file() or serial_path.stat().st_mtime_ns < started:
        raise RuntimeError("production serial missing or predates this run")
    serial = serial_path.read_bytes().replace(b"\0", b"").replace(
        b"\r", b"").decode("utf-8", errors="replace")
    regression = tokens(serial, "QWEN CHAT TOKEN", "PASS", 8)
    challenge = tokens(serial, "QWEN CHALLENGE TOKEN", "GENERATED", 42)
    chat_start = re.findall(
        r"^QWEN CHAT START .* prompt=(\d+) generate=(\d+)$",
        serial, re.MULTILINE)
    challenge_start = re.findall(
        r"^QWEN CHALLENGE START .* prompt=(\d+) max_new=(\d+) "
        r"oracle=none$", serial, re.MULTILINE)
    chat_prefill = len(re.findall(r"^QWEN PREFILL pos=", serial,
                                  re.MULTILINE))
    challenge_prefill = len(re.findall(r"^QWEN CHALLENGE PREFILL pos=",
                                       serial, re.MULTILINE))
    steps = len(re.findall(r"^QWEN STEP pos=", serial, re.MULTILINE))
    unexpected = re.findall(r"^(?:.*(?: FAIL|ERROR:)|panic:).*$", serial,
                            re.MULTILINE)
    if regression != EXPECTED or challenge[-1] != 151645 or \
            chat_start != [("20", "8")] or \
            challenge_start != [("29", "48")] or \
            (chat_prefill, challenge_prefill, steps) != (20, 29, 97) or \
            unexpected or \
            f"RVOSGPGPU_RUN_PASS devices={card_count} " not in log.read_text():
        raise RuntimeError("production runner or token contract failed")
    runner = log.read_text()
    text_lines = re.findall(r"^RVOS_(?:OUTPUT|CHALLENGE)_TEXT=.*$", runner,
                            re.MULTILINE)
    if performance and (len(text_lines) != 2 or not text_lines[0].startswith(
            "RVOS_OUTPUT_TEXT=") or not text_lines[1].startswith(
                "RVOS_CHALLENGE_TEXT=")):
        raise RuntimeError("production tokenizer text missing")
    performance_records = parse_performance(serial, card_count) if performance else None
    memory_lines = re.findall(r"^RVOSGPGPU_MEMORY .*$", runner, re.MULTILINE)
    worker_config = {"fast_threads": 8, "warp_workers": 8,
                     "resident_warps_per_sm": 8,
                     "global_mem_latency_cycles": 32}
    if performance:
        if len(memory_lines) != 1 or any(
                not re.search(rf"\b{key}={value}\b", memory_lines[0])
                for key, value in worker_config.items()):
            raise RuntimeError("production worker configuration missing or changed")
    trace_evidence = None
    if trace:
        paths = re.findall(r"^GPU_TRACE_PATH=(.+)$", log.read_text(),
                           re.MULTILINE)
        if len(paths) != 1:
            raise RuntimeError("formal trace exporter did not return one path")
        trace_path = Path(paths[0])
        if (not trace_path.is_file() or
                trace_path.stat().st_mtime_ns < started):
            raise RuntimeError("formal trace export missing")
        capture = json.loads(trace_path.read_text())["metadata"]["gpgpu_capture"]
        if (capture["devices"] != list(range(card_count)) or
                capture["dropped"] or capture["errors"] or
                capture["incomplete"] or capture["cycle_dropped"] or
                capture["cycle_records"] or
                not capture["records"] or
                not capture["rv32_copy_overlap_count"] or
                not capture["host_fast_copy_overlap_count"]):
            raise RuntimeError("formal trace integrity or overlap failed")
        trace_evidence = {"path": str(trace_path),
                          "sha256": sha256(trace_path),
                          "capture": capture}
    return {"devices": card_count, "run_label": label,
            "serial": str(serial_path), "serial_sha256": sha256(serial_path),
            "runner_log": str(log), "runner_sha256": sha256(log),
            "regression_tokens": regression, "challenge_tokens": challenge,
            "prompt_tokens": {"regression": 20, "challenge": 29},
            "prefill_records": {"regression": chat_prefill,
                                "challenge": challenge_prefill},
            "generated_tokens": {"regression": len(regression),
                                 "challenge": len(challenge)},
            "gpu_step_records": steps,
            "unexpected_error_lines": unexpected,
            "worker_config": worker_config,
            "memory_lines": memory_lines,
            "perf_lines": re.findall(r"^QWEN PERF .*$", serial, re.MULTILINE),
            "performance": performance_records, "output_text": text_lines,
            "graph_lines": re.findall(r"^QWEN GRAPH .*$", serial, re.MULTILINE),
            "stage_lines": re.findall(r"^QWEN STAGE READY .*$", serial,
                                      re.MULTILINE),
            "trace": trace_evidence}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--mode", choices=["correctness", "performance"],
                        default="correctness")
    parser.add_argument("--unit", choices=["59", "60"])
    parser.add_argument("--devices", type=int, choices=[1, 6], required=True)
    parser.add_argument("--trace", type=int, choices=[0, 1])
    parser.add_argument("--tutorial-source")
    args = parser.parse_args()
    performance = args.mode == "performance"
    if performance:
        if args.unit or args.tutorial_source or args.trace not in (None, 0):
            parser.error("performance accepts only --devices")
    elif not args.unit or args.trace is None or not args.tutorial_source:
        parser.error("correctness requires --unit, --trace and --tutorial-source")
    trace = 0 if performance else args.trace
    fingerprint, source_count = source_fingerprint()
    OUTPUT.mkdir(parents=True, exist_ok=True)
    prefix = f"perf-d{args.devices}" if performance else f"u{args.unit}"
    directory = Path(tempfile.mkdtemp(prefix=f"{prefix}-{fingerprint[:12]}-",
                                      dir=OUTPUT))
    metadata = {"status": "pass", "mode": args.mode, "unit": args.unit,
                "requested_devices": args.devices,
                "tutorial_source": args.tutorial_source,
                "production_input_sha256": fingerprint,
                "production_input_files": source_count,
                "asset_revision": "c540970f9e29518b1d8f06ab8b24cba66ad77b6d",
                "diagnostic": 0 if performance else 1, "trace": trace,
                "cycle_trace": 0, "interrupt_trace": 0 if performance else None,
                "clock_basis": "RVOS guest mtime converted to microseconds",
                "scope": "production regression/challenge tok/s" if performance else
                         "exact tokens and hidden/KV bits",
                "full_logits_compared": False, "runs": []}
    lock_path = Path("/home/rdpuser/.local/state/rvosgpgpu/operation.lock")
    if not lock_path.is_file():
        raise RuntimeError(f"server operation lock missing: {lock_path}")
    with lock_path.open("a+") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        invoke([sys.executable, str(ROOT / "scripts/prepare-qwen-assets.py"),
                "--check"], directory / "assets.log")
        metadata["asset_check_log_sha256"] = sha256(directory / "assets.log")
        assets_manifest = ROOT / "model-assets/SHA256SUMS"
        metadata["assets"] = {"manifest_sha256": sha256(assets_manifest),
                              "verified_files": assets_manifest.read_text().splitlines()}
        build_environment = os.environ.copy()
        if performance:
            for name in ("MAKEFLAGS", "MAKEOVERRIDES", "MFLAGS",
                         "RVOSGPGPU_FIRMWARE", "RVOSGPGPU_TRACE_DIR"):
                build_environment.pop(name, None)
            build_environment.update(RVOSGPGPU_TRACE="0",
                                     RVOSGPGPU_CYCLE_TRACE="0",
                                     RVOSGPGPU_TRACE_INTERRUPTS="0")
        build_environment["RVOSGPGPU_QWEN_DIAGNOSTIC"] = "0" if performance else "1"
        invoke([str(ROOT / "rvosgpgpu.sh"), "build"], directory / "build.log",
               build_environment)
        metadata["production_build_log_sha256"] = sha256(directory / "build.log")
        after_build, _ = source_fingerprint()
        if after_build != fingerprint:
            raise RuntimeError("production input fingerprint changed during build")
        metadata["binaries"] = {
            name: {"path": str(path), "sha256": sha256(path)} for name, path in (
                ("firmware", ROOT / "rscvos/output/fw/fw.bin"),
                ("qemu", ROOT / "tgpgpuos/build/qemu-system-riscv64"),
                ("tgpuqwen", ROOT / "rscvos/userspace/bin/tgpuqwen"))}
        for cards in ([args.devices] if performance or args.devices == 1 else [1, 6]):
            metadata["runs"].append(run_case(cards, directory.name, directory,
                                              trace, performance))
        if not performance:
            if args.devices == 6:
                one, six = metadata["runs"]
                if (one["regression_tokens"] != six["regression_tokens"] or
                        one["challenge_tokens"] != six["challenge_tokens"]):
                    raise RuntimeError("single/six token sequences differ")
                pair = one["serial"], six["serial"]
                prefix = "compare"
            else:
                one = metadata["runs"][0]
                pair = one["serial"], one["serial"]
                prefix = "validate"
            for option, name in (([], "hidden"), (["--kv"], "kv")):
                invoke([str(ROOT / "scripts/compare-qwen-hidden.sh"), *option,
                        *pair], directory / f"{prefix}-{name}.log")
        final_fingerprint, _ = source_fingerprint()
        if final_fingerprint != fingerprint:
            raise RuntimeError("production input fingerprint changed during run")
        fcntl.flock(lock, fcntl.LOCK_UN)
    (directory / "evidence.json").write_text(
        json.dumps(metadata, ensure_ascii=False, indent=2) + "\n")
    if performance:
        run = metadata["runs"][0]
        for mode in PERF_COUNTS:
            values = run["performance"][mode]
            rates = values["tok_s"]
            print(f"TU QWEN PERF devices={args.devices} mode={mode} "
                  f"prompt={values['prompt']} generated={values['generated']} "
                  f"steps={values['gpu_steps']} prefill_tok_s={rates['prefill']} "
                  f"decode_tok_s={rates['decode']} e2e_tok_s={rates['e2e']}")
        print(*run["output_text"], sep="\n")
        print(f"TU QWEN PERF PASS devices={args.devices} source={fingerprint[:16]} "
              f"evidence={directory / 'evidence.json'}")
    else:
        print(f"TU REAL MODEL PASS unit={args.unit} devices={args.devices} "
              f"scope=tokens-hidden-kv trace={args.trace} source={fingerprint[:16]} "
              f"tutorial={args.tutorial_source} evidence={directory / 'evidence.json'}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"TU REAL MODEL FAIL {error}", file=sys.stderr)
        raise SystemExit(1)
