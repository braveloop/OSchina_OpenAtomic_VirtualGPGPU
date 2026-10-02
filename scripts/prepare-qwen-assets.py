#!/usr/bin/env python3
"""Prepare the pinned Qwen2-0.5B-Instruct assets with checked, atomic output."""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ASSETS = ROOT / "model-assets"
REVISION = "c540970f9e29518b1d8f06ab8b24cba66ad77b6d"
MODEL = "Qwen/Qwen2-0.5B-Instruct"
WEIGHTS_SHA = "b48c0aa5edfca38c413ace70357fb91f826d56b359dfec58c20f52c804e7a327"
SINCOS_SHA = "5d927716f64b35190df93ca10e3a70af89497b7f32f499e52b920242b8253462"
WEIGHTS_SIZE = 2520669696
SINCOS_SIZE = 524288
TOKENIZER = (
    "config.json", "generation_config.json", "merges.txt",
    "tokenizer.json", "tokenizer_config.json", "vocab.json",
)


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(8 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def verified(path, size, sha):
    return path.is_file() and path.stat().st_size == size and digest(path) == sha


def publish(candidate, target, size, sha):
    if not verified(candidate, size, sha):
        raise RuntimeError(f"generated {target.name} differs from pinned SHA256SUMS")
    if target.exists():
        if not verified(target, size, sha):
            raise RuntimeError(f"existing {target} conflicts; move it aside manually")
        return
    os.replace(candidate, target)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--snapshot", type=Path, help="offline pinned HF snapshot")
    parser.add_argument("--cache-dir", type=Path, help="HF download cache")
    parser.add_argument("--check", action="store_true", help="verify installed assets only")
    parser.add_argument("--verify-reproduction", action="store_true",
                        help="regenerate both assets and compare against installed files")
    args = parser.parse_args()

    weights = ASSETS / "qwen2-0.5b-fp32.bin"
    sincos = ASSETS / "sincos.bin"
    if args.check:
        subprocess.run(["sha256sum", "-c", "SHA256SUMS"], cwd=ASSETS,
                       check=True)
        print(f"QWEN_ASSETS_PASS revision={REVISION}")
        return

    snapshot = args.snapshot
    if snapshot is None:
        try:
            from huggingface_hub import snapshot_download
        except ImportError as error:
            raise RuntimeError("install huggingface_hub or pass --snapshot") from error
        snapshot = Path(snapshot_download(
            repo_id=MODEL, revision=REVISION,
            cache_dir=str(args.cache_dir) if args.cache_dir else None,
            allow_patterns=["*.safetensors", "*.json", "*.txt", "LICENSE"],
        ))
    if not snapshot.is_dir():
        raise RuntimeError(f"snapshot directory missing: {snapshot}")
    for name in TOKENIZER:
        upstream = snapshot / name
        checked_in = ASSETS / "tokenizer" / name
        if not upstream.is_file() or not checked_in.is_file() or \
                digest(upstream) != digest(checked_in):
            raise RuntimeError(f"pinned tokenizer conflict: {name}")
    if digest(snapshot / "LICENSE") != digest(ASSETS / "LICENSE.Qwen2-0.5B-Instruct"):
        raise RuntimeError("pinned model LICENSE conflicts with checked-in copy")
    if weights.exists() and not verified(weights, WEIGHTS_SIZE, WEIGHTS_SHA):
        raise RuntimeError(f"existing {weights} conflicts; move it aside manually")
    if sincos.exists() and not verified(sincos, SINCOS_SIZE, SINCOS_SHA):
        raise RuntimeError(f"existing {sincos} conflicts; move it aside manually")

    with tempfile.TemporaryDirectory(prefix="qwen-assets-", dir=ASSETS) as work:
        stage = Path(work)
        if args.verify_reproduction or not weights.exists():
            parts = stage / "parts"
            subprocess.run([sys.executable,
                            str(ROOT / "linux-gpgpu-driver/tools/dump_weights.py"),
                            "--snapshot", str(snapshot), "--revision", REVISION,
                            "--out", str(parts)], check=True)
            candidate = stage / "qwen2-0.5b-fp32.bin"
            ordered = [parts / "embedding.bin"] + [
                parts / f"layer_{i:02d}.bin" for i in range(24)
            ] + [parts / "final_norm.bin", parts / "lm_head.bin"]
            with candidate.open("wb") as output:
                for part in ordered:
                    with part.open("rb") as source:
                        shutil.copyfileobj(source, output, 8 * 1024 * 1024)
            publish(candidate, weights, WEIGHTS_SIZE, WEIGHTS_SHA)
        if args.verify_reproduction or not sincos.exists():
            binary = stage / "generate-sincos"
            candidate = stage / "sincos.bin"
            subprocess.run(["cc", "-std=c11", "-O0", "-o", str(binary),
                            str(ROOT / "scripts/generate-qwen-sincos.c"),
                            "-lm"], check=True)
            subprocess.run([str(binary), str(candidate)], check=True)
            publish(candidate, sincos, SINCOS_SIZE, SINCOS_SHA)
    subprocess.run(["sha256sum", "-c", "SHA256SUMS"], cwd=ASSETS, check=True)
    if args.verify_reproduction:
        print(f"QWEN_ASSET_REPRODUCTION_PASS revision={REVISION} "
              "weights=2520669696 sincos=524288")
    print(f"QWEN_ASSETS_PASS revision={REVISION}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"QWEN_ASSETS_FAIL {error}", file=sys.stderr)
        sys.exit(1)
