#!/usr/bin/env python3
"""Replay reviewed chapter sources into an isolated development workspace."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
from build import input_manifest, source_paths, stage_table
from chapter_sources import (apply_chapter_file, hash_bytes, historical_blocks,
                             load_chapter_sources, profile_state, state_digest,
                             verify_frozen)

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
DOCUMENTS = ROOT / "manuscripts"
OUTPUT = ROOT / "build/tutorial-replay"
OWNER = "rvos-gpgpu-doc-replay-v1"
FORBIDDEN_PARTS = {".git", ".venv", "__pycache__", "build", "output"}
# QEMU's Meson configure reads these fifteen reviewed VDSO inputs even for
# the softmmu target. They are source assets, not replay build outputs.
VDSO_ASSETS = {
    "tgpgpuos/linux-user/aarch64/vdso-be.so",
    "tgpgpuos/linux-user/aarch64/vdso-le.so",
    "tgpgpuos/linux-user/arm/vdso-be32.so",
    "tgpgpuos/linux-user/arm/vdso-be8.so",
    "tgpgpuos/linux-user/arm/vdso-le.so",
    "tgpgpuos/linux-user/hppa/vdso.so",
    "tgpgpuos/linux-user/i386/vdso.so",
    "tgpgpuos/linux-user/loongarch64/vdso.so",
    "tgpgpuos/linux-user/ppc/vdso-32.so",
    "tgpgpuos/linux-user/ppc/vdso-64.so",
    "tgpgpuos/linux-user/ppc/vdso-64le.so",
    "tgpgpuos/linux-user/riscv/vdso-32.so",
    "tgpgpuos/linux-user/riscv/vdso-64.so",
    "tgpgpuos/linux-user/s390x/vdso.so",
    "tgpgpuos/linux-user/x86_64/vdso.so",
}


def digest_bytes(value):
    return hashlib.sha256(value).hexdigest()


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def command(*args, log, env=None):
    print("+", *map(str, args), flush=True)
    with log.open("x", encoding="utf-8") as output:
        result = subprocess.run([str(item) for item in args],
                                stdout=output, stderr=subprocess.STDOUT,
                                env=env)
    if result.returncode:
        raise SystemExit(f"replay command failed ({result.returncode}): {log}")


def source_blocks(document, unit, allowed, expected_sha):
    frozen = document.read_bytes()
    if digest_bytes(frozen) != expected_sha:
        raise SystemExit(f"unit document changed after snapshot: {document}")
    try:
        return [(name, body.decode("utf-8")) for name, body in
                historical_blocks(frozen, str(document), unit, allowed)]
    except ValueError as error:
        raise SystemExit(str(error)) from error


def reviewed_sources(ordered_units, through_position, table):
    """Copy support/test inputs; teaching implementations come from chapters."""
    selected = ordered_units[through_position]
    # The reference manifest enumerates the shared build inputs, but no
    # reference-profile byte is admitted into the replay workspace.
    files = input_manifest(selected, "reference", table)
    for unit in ordered_units[:through_position + 1]:
        for path in source_paths(unit, "reference", table):
            name = str(path.relative_to(ROOT))
            files.setdefault(name, digest(path))
    for name in ("examples/tutorial/Makefile", "examples/tutorial/run.py",
                 "examples/tutorial/replay_docs.py",
                 "examples/tutorial/chapter_sources.py",
                 "examples/tutorial/support/tu_device_abi.h"):
        files.setdefault(name, digest(ROOT / name))
    return dict(sorted((name, sha) for name, sha in files.items()
                       if not name.startswith("examples/tutorial/reference/")))


def checked_source(name, expected):
    relative = Path(name)
    if (relative.is_absolute() or not relative.parts or
            any(part in ("", ".", "..") for part in relative.parts) or
            relative.parts[0] in {"docs", "model-assets"} or
            any(part in FORBIDDEN_PARTS for part in relative.parts) or
            relative.suffix in {".o", ".a", ".elf", ".map"} or
            (relative.suffix == ".so" and name not in VDSO_ASSETS)):
        raise SystemExit(f"unreviewed replay input: {name}")
    if len(expected) != 64 or not re.fullmatch(r"[0-9a-f]{64}", expected):
        raise SystemExit(f"invalid replay input hash: {name}")
    current = ROOT
    if current.is_symlink() or not current.is_dir():
        raise SystemExit(f"source root is not a real directory: {current}")
    for part in relative.parts[:-1]:
        current /= part
        if current.is_symlink() or not current.is_dir():
            raise SystemExit(f"source parent is absent or symlinked: {current}")
    source = current / relative.name
    if (source.is_symlink() or not source.is_file() or
            not stat.S_ISREG(source.stat().st_mode) or digest(source) != expected):
        raise SystemExit(f"source bytes or type changed: {source}")
    return source


def prepare_output():
    current = ROOT
    for part in OUTPUT.relative_to(ROOT).parts:
        current /= part
        if current.is_symlink():
            raise SystemExit(f"replay output ancestor is symlinked: {current}")
        if current.exists() and not current.is_dir():
            raise SystemExit(f"replay output ancestor is not a directory: {current}")
    OUTPUT.mkdir(parents=True, exist_ok=True)


def copy_reviewed_sources(workspace, inputs):
    copied = {}
    for name, expected in inputs.items():
        source = checked_source(name, expected)
        target = workspace / name
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.exists() or target.is_symlink():
            raise SystemExit(f"replay copy target already exists: {target}")
        shutil.copy2(source, target)
        if target.is_symlink() or digest(target) != expected:
            raise SystemExit(f"replay copy changed source bytes: {target}")
        copied[name] = expected
    return copied


def replay(through, last_only=False):
    table, _ = stage_table()
    by_id = {unit["id"]: unit for unit in table["units"]}
    ordered_units = [by_id[chapter["unit_id"]] for chapter in table["chapters"]
                     if chapter["unit_id"] is not None]
    ids = [unit["id"] for unit in ordered_units]
    replay_mode = "cumulative" if last_only else "full"
    number = f"{through:02d}"
    if number not in ids:
        raise SystemExit("replay unit is outside the manifest")
    through_position = ids.index(number)
    try:
        sidecars, frozen, expected_states = load_chapter_sources(ROOT, table)
    except ValueError as error:
        raise SystemExit(f"chapter-source audit failed: {error}") from error
    if number not in expected_states:
        raise SystemExit(f"UNIT {number} is beyond the continuous whole-source prefix")
    documents = []
    for unit in ordered_units[:through_position + 1]:
        if unit["status"] != "implemented":
            raise SystemExit(f"unit {unit['id']} is not implemented")
        document = DOCUMENTS / unit["document"]
        if not document.is_file():
            raise SystemExit(f"missing unit document: {document}")
        documents.append((unit, document,
                          hash_bytes(frozen[str(document.relative_to(ROOT))])))
    inputs = reviewed_sources(ordered_units, through_position, table)
    for name, expected in inputs.items():
        checked_source(name, expected)
    # Parse the historical fences before creating any replay output.
    parsed_blocks = []
    for unit, document, sha in documents:
        allowed = set(unit["development_modules"] + unit["device_modules"] +
                      unit["device_headers"] + unit.get("user_modules", []))
        parsed_blocks.append(source_blocks(document, unit["id"], allowed, sha))
    for (unit, _, _), blocks in zip(documents, parsed_blocks):
        historical = {name for name, _ in blocks}
        overlap = historical & {item["path"] for item in sidecars[unit["id"]]
                                if item["mode"] != "unchanged"}
        if overlap:
            raise SystemExit(f"historical/sidecar double write in {unit['id']}: {overlap}")
    snapshot = digest_bytes(json.dumps({
        "documents": [(unit["id"], sha) for unit, _, sha in documents],
        "sources": inputs, "replay_script": digest(Path(__file__)),
        "chapter_source_snapshot": {name: hash_bytes(data)
                                    for name, data in sorted(frozen.items())},
        "mode": replay_mode},
        sort_keys=True, separators=(",", ":")).encode())
    target = OUTPUT / snapshot
    prepare_output()
    if target.exists() or target.is_symlink():
        raise SystemExit(f"replay snapshot already exists; will not overwrite: {target}")
    target.mkdir()
    (target / "owner.json").write_text(
        json.dumps({"owner": OWNER, "snapshot_sha256": snapshot}, indent=2) + "\n")
    workspace = target / "workspace"
    workspace.mkdir()
    original_hashes = copy_reviewed_sources(workspace, inputs)
    (target / "copied-source-manifest.json").write_text(
        json.dumps(original_hashes, ensure_ascii=False, sort_keys=True, indent=2) + "\n")
    evidence = {"owner": OWNER, "through": number,
                "mode": replay_mode, "executed_units": [],
                "executed_configurations": [],
                "snapshot_sha256": snapshot,
                "qemu_cache_root": str(ROOT / "build/tutorial-system/qemu-cache"),
                "documents": [{"unit": unit["id"],
                               "path": str(document.relative_to(ROOT)),
                               "sha256": sha}
                              for unit, document, sha in documents],
                "copied_source_count": len(original_hashes),
                "copied_source_manifest_sha256": digest_bytes(json.dumps(
                    original_hashes, sort_keys=True).encode()),
                "chapter_source_inventory_sha256": hash_bytes(
                    frozen["website/source_blocks.json"]),
                "blocks": [], "runs": []}
    for (unit, document, sha), blocks in zip(documents, parsed_blocks):
        try:
            verify_frozen(ROOT, frozen)
        except ValueError as error:
            raise SystemExit(f"chapter-source snapshot changed: {error}") from error
        number = unit["id"]
        for name, body in blocks:
            path = workspace / "examples/tutorial/development" / name
            if path.is_symlink() or (path.exists() and not path.is_file()):
                raise SystemExit(f"invalid historical replay target: {path}")
            before = digest(path) if path.exists() else None
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(body, encoding="utf-8")
            evidence["blocks"].append({
                "unit": number, "path": name, "mode": "replace",
                "document_sha256": sha, "block_sha256": digest_bytes(body.encode()),
                "source_before_sha256": before,
                "source_after_sha256": digest(path)})
        for item in sidecars[number]:
            if item["mode"] == "unchanged":
                continue
            name = item["path"]
            try:
                before, after = apply_chapter_file(
                    workspace / "examples/tutorial/development", item,
                    frozen[item["source"]])
            except ValueError as error:
                raise SystemExit(str(error)) from error
            evidence["blocks"].append({
                "unit": number, "path": name, "mode": item["mode"],
                "document_sha256": sha, "source": item["source"],
                "sidecar_sha256": item["sha256"],
                "source_before_sha256": before,
                "source_after_sha256": after})
        for name in (unit["development_modules"] + unit["device_modules"] +
                     unit["device_headers"] + unit.get("user_modules", [])):
            path = workspace / "examples/tutorial/development" / name
            if path.is_symlink() or not path.is_file():
                raise SystemExit(f"chapter omitted required implementation: {number}:{name}")
        try:
            actual_state = state_digest(profile_state(
                workspace / "examples/tutorial/development"))
        except ValueError as error:
            raise SystemExit(str(error)) from error
        if actual_state != expected_states[number]:
            raise SystemExit(f"chapter-source cumulative state mismatch: {number}")
        evidence.setdefault("chapter_states", []).append({
            "unit": number, "state_sha256": actual_state})
        (target / "replay-provenance.json").write_text(
            json.dumps(evidence, ensure_ascii=False, indent=2) + "\n")
        if last_only and number != f"{through:02d}":
            continue
        for count in unit["device_counts"]:
            log = target / f"unit{number}.devices{count}.log"
            args = ["make", "-C", workspace / "examples/tutorial", "run",
                    f"UNIT={number}", "PROFILE=development"]
            if count:
                args.append(f"DEVICES={count}")
            command(*args, log=log, env=dict(
                os.environ,
                RVOSGPGPU_QEMU_CACHE_ROOT=evidence["qemu_cache_root"]))
            content = log.read_text(encoding="utf-8", errors="replace")
            built = re.search(
                rf"^TU BUILD PASS unit={number} profile=development "
                r"source=([0-9a-f]{16}) firmware_sha256=([0-9a-f]{64}) "
                r"qemu_sha256=([0-9a-f]{64})$", content, re.MULTILINE)
            passed = re.search(
                rf"^TU RUN PASS unit={number} profile=development "
                rf"devices={count} markers=(\d+) serial=(\S+)$",
                content, re.MULTILINE)
            if not built or not passed:
                raise SystemExit(f"replay run lacks exact build/run markers: {log}")
            serial = Path(passed.group(2))
            if (not serial.is_file() or
                    not serial.resolve().is_relative_to(workspace.resolve())):
                raise SystemExit(f"replay serial is outside its workspace: {serial}")
            evidence["runs"].append({"unit": number, "devices": count,
                                     "log": str(log), "log_sha256": digest(log),
                                     "source_fingerprint": built.group(1),
                                     "firmware_sha256": built.group(2),
                                     "qemu_sha256": built.group(3),
                                     "guest_markers": int(passed.group(1)),
                                     "serial": str(serial),
                                     "serial_sha256": digest(serial)})
            evidence["executed_configurations"].append(
                {"unit": number, "devices": count})
            (target / "replay-provenance.json").write_text(
                json.dumps(evidence, ensure_ascii=False, indent=2) + "\n")
        evidence["executed_units"].append(number)
        (target / "replay-provenance.json").write_text(
            json.dumps(evidence, ensure_ascii=False, indent=2) + "\n")
    try:
        verify_frozen(ROOT, frozen)
    except ValueError as error:
        raise SystemExit(f"chapter-source snapshot changed: {error}") from error
    if last_only:
        print(f"TU DOC REPLAY PASS mode=cumulative through={through:02d} "
              f"executed_units={','.join(evidence['executed_units'])} "
              f"snapshot={snapshot} runs={len(evidence['runs'])} "
              f"provenance={target / 'replay-provenance.json'}")
    else:
        print(f"TU DOC REPLAY PASS through={through:02d} snapshot={snapshot} "
              f"runs={len(evidence['runs'])} "
              f"provenance={target / 'replay-provenance.json'}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(
        description="Replay reviewed chapter files through a stable UNIT ID.")
    parser.add_argument("--through", required=True, type=int)
    parser.add_argument("--last-only", action="store_true",
                        help="apply every chapter but run only the final unit")
    options = parser.parse_args()
    replay(options.through, last_only=options.last_only)
