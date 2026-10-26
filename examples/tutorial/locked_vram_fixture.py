#!/usr/bin/env python3
"""Build and run the isolated LockedVRAM host oracle on the execution server.

This never uses or mutates the tutorial's immutable QEMU cache.  The selected
device C files are copied byte-for-byte into a private QEMU unit-test source
tree, then linked against QEMU's real qemuutil and generated headers.
"""

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import secrets
import shlex
import shutil
import stat
import subprocess

from build import jobs, qemu_files, stage_table
from chapter_sources import (load_chapter_sources, profile_state,
                             state_digest)
from qemu_build import (QEMU_SOURCE, qemu_configure,
                        tool_information)
from replay_docs import VDSO_ASSETS, checked_source

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = ROOT / "build/tutorial-locked-vram"
OWNER = "rvos-gpgpu-locked-vram-fixture-v1"
DEVICE = ("tu_memory.c", "tu_memory.h", "tu_vm.c", "tu_vm.h")
WORKER = ("tu_worker.c", "tu_worker.h", "tu_simt.c", "tu_simt.h",
          "tu_cta.c", "tu_cta.h", "tu_scoreboard.c", "tu_scoreboard.h",
          "tu_fp.c", "tu_fp.h")
SUPPORT = ("tu_device_abi.h", "tu_engine_abi.h")
FIXTURE = HERE / "tests/host/locked_vram.c"
PAIR = HERE / "tests/gpu/warp_resume_pair.S"
MESON_ANCHOR = "foreach test_name, extra: tests\n"


def sha(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def key_of(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True,
                                     separators=(",", ":")).encode()).hexdigest()


def regular(base, relative):
    """Do not follow links in a selected profile, shared input, or ancestor."""
    if relative.is_absolute() or ".." in relative.parts or not relative.parts:
        raise SystemExit(f"invalid fixture input: {relative}")
    current = base
    if current.is_symlink() or not current.is_dir():
        raise SystemExit(f"invalid fixture input root: {base}")
    for part in relative.parts:
        current /= part
        mode = current.lstat().st_mode
        if stat.S_ISLNK(mode):
            raise SystemExit(f"linked fixture input: {current}")
    if not stat.S_ISREG(mode):
        raise SystemExit(f"nonregular fixture input: {current}")
    return current


def command(args, *, cwd=None, timeout=None):
    print("+", *map(str, args), flush=True)
    subprocess.run([str(item) for item in args], cwd=cwd, check=True,
                   timeout=timeout)


def selected_stage(unit):
    table, stages = stage_table()
    stage = stages[unit]
    if stage["status"] != "implemented" or stage["device_level"] != 14:
        raise SystemExit(f"LockedVRAM requires implemented stage-14 UNIT {unit}")
    return table, stage


def selected_profile(table, stage, profile, implementation_root):
    if profile == "reference":
        if implementation_root is not None:
            raise SystemExit("reference profile forbids --implementation-root")
        root = regular(HERE, Path("reference/device/tu_vm.c")).parents[1]
    else:
        if implementation_root is None:
            raise SystemExit("development requires --implementation-root")
        root = implementation_root
        if not root.is_absolute() or root.is_symlink() or not root.is_dir():
            raise SystemExit("development implementation root must be a real absolute directory")
        _, _, expected = load_chapter_sources(ROOT, table)
        if stage["id"] not in expected or state_digest(profile_state(root)) != expected[stage["id"]]:
            raise SystemExit("development implementation does not match reviewed cumulative UNIT state")
    names = DEVICE + (WORKER if stage["id"] == "22" else ())
    approved = set(stage["device_modules"] + stage["device_headers"])
    if any(f"device/{name}" not in approved for name in names):
        raise SystemExit("selected stage omits required LockedVRAM device source")
    paths = {name: regular(root, Path("device") / name) for name in names}
    return root, paths


def qemu_inputs():
    observed = {}
    for directory, dirs, names in os.walk(QEMU_SOURCE, followlinks=False):
        dirs[:] = sorted(item for item in dirs if item not in
                         {"build", ".git", "__pycache__", ".venv"})
        for name in dirs + names:
            path = Path(directory) / name
            if path.is_symlink() or (name in names and not path.is_file()):
                raise SystemExit(f"linked or nonregular QEMU input: {path}")
    for path in qemu_files():
        relative = path.relative_to(ROOT)
        if path.is_symlink() or not path.is_file() or path.suffix in {
                ".o", ".a", ".elf", ".map"}:
            raise SystemExit(f"unreviewed QEMU fixture input: {relative}")
        if path.suffix in {".log", ".tmp", ".pyc", ".swp", ".bak"} or path.name.endswith("~"):
            raise SystemExit(f"generated QEMU fixture input: {relative}")
        if path.suffix == ".so" and str(relative) not in VDSO_ASSETS:
            raise SystemExit(f"unreviewed QEMU binary asset: {relative}")
        expected = sha(path)
        checked_source(str(relative), expected)
        observed[str(relative)] = expected
    return observed


def meson_overlay(stage):
    modules = ["tu_memory.c", "tu_vm.c"]
    if stage["id"] == "22":
        modules += ["tu_worker.c", "tu_simt.c", "tu_cta.c",
                    "tu_scoreboard.c", "tu_fp.c"]
    entries = [f"  meson.project_source_root() / 'hw/gpgpu/{name}'"
               for name in modules]
    if stage["id"] == "22":
        entries.append("  meson.project_source_root() / 'fpu/softfloat.c'")
    return ("tests += {'test-locked-vram': [\n" + ",\n".join(entries) +
            "\n]}\n")


def cross_information():
    result = {}
    for name in ("riscv64-unknown-elf-gcc", "riscv64-unknown-elf-objcopy"):
        found = shutil.which(name)
        if not found:
            raise SystemExit(f"LockedVRAM GPU assembler missing: {name}")
        path = Path(found).resolve()
        version = subprocess.run([str(path), "--version"], check=True,
                                 capture_output=True, text=True)
        result[name] = {"path": str(path), "sha256": sha(path),
                        "version": version.stdout.splitlines()[0]}
    return result


def inputs_for(stage, profile, selected):
    files = qemu_inputs()
    for name, path in selected.items():
        files[f"selected/device/{name}"] = sha(path)
    for name in SUPPORT:
        files[f"support/{name}"] = sha(regular(HERE, Path("support") / name))
    for relative in ("shared/gpgpu_abi.h", "shared/gpgpu_trace.h",
                     "shared/riscv_iommu_abi.h"):
        files[relative] = sha(regular(ROOT, Path(relative)))
    for path in (FIXTURE, PAIR, Path(__file__), HERE / "stages.json",
                 HERE / "curriculum_migration.json", HERE / "build.py",
                 HERE / "qemu_build.py", HERE / "chapter_sources.py",
                 HERE / "curriculum_contract.py", HERE / "replay_docs.py"):
        files[str(path.relative_to(ROOT))] = sha(regular(ROOT, path.relative_to(ROOT)))
    return {"owner": OWNER, "unit": stage["id"], "profile": profile,
            "device_level": stage["device_level"],
            "configure": qemu_configure(stage),
            "meson_overlay": meson_overlay(stage),
            "sources": dict(sorted(files.items())),
            "host": tool_information(),
            "cross": cross_information() if stage["id"] == "22" else {}}


def verify_compilation(built, source, stage):
    database = built / "compile_commands.json"
    if database.is_symlink() or not database.is_file():
        raise SystemExit("QEMU fixture compile database missing")
    records = json.loads(database.read_text())
    expected = {f"hw/gpgpu/{name}" for name in
                (["tu_memory.c", "tu_vm.c"] +
                 (["tu_worker.c", "tu_simt.c", "tu_cta.c",
                   "tu_scoreboard.c", "tu_fp.c"] if stage["id"] == "22" else []))}
    expected.add("tests/unit/test-locked-vram.c")
    seen = set()
    configured = qemu_configure(stage)[-1].removeprefix("--extra-cflags=")
    required = {flag for flag in configured.split()
                if flag.startswith("-DTU_")}
    for item in records:
        named = Path(item["file"])
        if not named.is_absolute():
            named = Path(item["directory"]) / named
        named = Path(os.path.abspath(named))
        if not named.is_relative_to(source):
            continue
        relative = str(named.relative_to(source))
        if relative not in expected:
            continue
        if named.is_symlink() or not named.is_file():
            raise SystemExit(f"invalid compiled fixture input: {relative}")
        if relative in seen:
            raise SystemExit(f"duplicate fixture compile input: {relative}")
        arguments = item.get("arguments") or shlex.split(item["command"])
        defines = {arg for arg in arguments if arg.startswith("-DTU_")}
        if defines != required:
            raise SystemExit(f"wrong stage/capability flags for {relative}: {defines}")
        seen.add(relative)
    if seen != expected:
        raise SystemExit(f"missing fixture compile inputs: {sorted(expected - seen)}")


def output_root():
    build = ROOT / "build"
    if build.is_symlink() or not build.is_dir():
        raise SystemExit("fixture requires an existing real build directory")
    if OUT.is_symlink() or (OUT.exists() and not OUT.is_dir()):
        raise SystemExit("foreign LockedVRAM output root")
    if not OUT.exists():
        OUT.mkdir()
        (OUT / "owner.json").write_text(json.dumps({"owner": OWNER}) + "\n")
    elif json.loads(regular(OUT, Path("owner.json")).read_text()) != {"owner": OWNER}:
        raise SystemExit("foreign LockedVRAM output owner")
    return OUT


def private_copy(work, stage, selected, evidence):
    source = work / "qemu-source"
    source.mkdir()
    original_qemu = {name: value for name, value in evidence["sources"].items()
                     if name.startswith("tgpgpuos/")}
    for name, expected in original_qemu.items():
        origin = checked_source(name, expected)
        target = source / Path(name).relative_to("tgpgpuos")
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(origin, target)
        if sha(target) != expected:
            raise SystemExit(f"QEMU input changed during fixture copy: {name}")
    copied = {"tgpgpuos/" + str(path.relative_to(source))
              for path in source.rglob("*") if path.is_file()}
    if copied != set(original_qemu):
        raise SystemExit("private QEMU copy is not the reviewed input set")
    for name, origin in selected.items():
        target = source / "hw/gpgpu" / name
        if target.exists() or target.is_symlink():
            raise SystemExit(f"QEMU source conflicts with fixture device file: {target}")
        shutil.copyfile(origin, target)
        if sha(target) != evidence["sources"][f"selected/device/{name}"]:
            raise SystemExit(f"device source changed during fixture copy: {name}")
    for name in SUPPORT:
        target = source / "hw/gpgpu" / name
        if target.exists() or target.is_symlink():
            raise SystemExit(f"QEMU source conflicts with fixture support file: {target}")
        shutil.copyfile(HERE / "support" / name, target)
        if sha(target) != evidence["sources"][f"support/{name}"]:
            raise SystemExit(f"support input changed during fixture copy: {name}")
    shared = work / "shared"
    shared.mkdir()
    for name in ("gpgpu_abi.h", "gpgpu_trace.h", "riscv_iommu_abi.h"):
        shutil.copyfile(ROOT / "shared" / name, shared / name)
        if sha(shared / name) != evidence["sources"][f"shared/{name}"]:
            raise SystemExit(f"shared input changed during fixture copy: {name}")
    if ((source / "tests/unit/test-locked-vram.c").exists() or
            (source / "tests/unit/test-locked-vram.c").is_symlink()):
        raise SystemExit("QEMU source already owns the LockedVRAM test name")
    shutil.copyfile(FIXTURE, source / "tests/unit/test-locked-vram.c")
    if sha(source / "tests/unit/test-locked-vram.c") != evidence["sources"][str(FIXTURE.relative_to(ROOT))]:
        raise SystemExit("host fixture changed during copy")
    meson = source / "tests/unit/meson.build"
    body = meson.read_text()
    if body.count(MESON_ANCHOR) != 1 or "test-locked-vram" in body:
        raise SystemExit("QEMU unit-test Meson anchor changed")
    expected_meson = body.replace(MESON_ANCHOR,
                                  evidence["meson_overlay"] + MESON_ANCHOR)
    meson.write_text(expected_meson)
    if meson.read_text() != expected_meson or meson.read_text().count("'test-locked-vram'") != 1:
        raise SystemExit("fixture Meson overlay not unique")
    expected_files = ({str(Path(name).relative_to("tgpgpuos"))
                       for name in original_qemu} |
                      {f"hw/gpgpu/{name}" for name in (*selected, *SUPPORT)} |
                      {"tests/unit/test-locked-vram.c"})
    actual_files = {str(path.relative_to(source)) for path in source.rglob("*")
                    if path.is_file() and not path.is_symlink()}
    if actual_files != expected_files or any(path.is_symlink()
                                              for path in source.rglob("*")):
        raise SystemExit("private QEMU source set differs from reviewed inputs and overlays")
    if {path.name for path in shared.iterdir()} != {"gpgpu_abi.h", "gpgpu_trace.h",
                                                     "riscv_iommu_abi.h"}:
        raise SystemExit("private shared-header set differs from reviewed inputs")
    return source


def gpu_pair(work, evidence):
    elf = work / "warp-resume-pair.elf"
    binary = work / "warp-resume-pair.bin"
    if sha(PAIR) != evidence["sources"][str(PAIR.relative_to(ROOT))] or \
            cross_information() != evidence["cross"]:
        raise SystemExit("GPU assembler or pair input drifted before compilation")
    command([evidence["cross"]["riscv64-unknown-elf-gcc"]["path"],
             "-nostdlib", "-march=rv32i_zicsr",
             "-mabi=ilp32", "-Wl,--build-id=none", "-Wl,-Ttext=0",
             "-Wl,-e,_start", PAIR, "-o", elf])
    if elf.read_bytes()[:6] != b"\x7fELF\x01\x01":
        raise SystemExit("LockedVRAM GPU pair is not little-endian ELF32")
    command([evidence["cross"]["riscv64-unknown-elf-objcopy"]["path"],
             "-O", "binary", "-j", ".text",
             elf, binary])
    if not binary.stat().st_size:
        raise SystemExit("empty LockedVRAM GPU pair")
    if sha(PAIR) != evidence["sources"][str(PAIR.relative_to(ROOT))] or \
            cross_information() != evidence["cross"]:
        raise SystemExit("GPU assembler or pair input drifted after compilation")
    return binary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--unit", choices=("19", "22"), required=True)
    parser.add_argument("--profile", choices=("reference", "development"),
                        required=True)
    parser.add_argument("--implementation-root", type=Path)
    args = parser.parse_args()
    table, stage = selected_stage(args.unit)
    _, selected = selected_profile(table, stage, args.profile,
                                   args.implementation_root)
    evidence = inputs_for(stage, args.profile, selected)
    if args.profile == "development":
        evidence["implementation_state_sha256"] = state_digest(
            profile_state(args.implementation_root))
    key = key_of(evidence)
    base = output_root()
    with (base / ".lock").open("a+b") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        work = base / f"{key}.{secrets.token_hex(8)}"
        work.mkdir()
        (work / "owner.json").write_text(json.dumps({"owner": OWNER,
                                                    "input_key": key}) + "\n")
    (work / "inputs.json").write_text(json.dumps(evidence, sort_keys=True,
                                                   indent=2) + "\n")
    source = private_copy(work, stage, selected, evidence)
    original_qemu = {name: value for name, value in evidence["sources"].items()
                     if name.startswith("tgpgpuos/")}
    if qemu_inputs() != original_qemu:
        raise SystemExit("QEMU source changed after fixture copy")
    for name, expected in original_qemu.items():
        target = source / Path(name).relative_to("tgpgpuos")
        if name == "tgpgpuos/tests/unit/meson.build":
            continue  # The private test registration is separately hashed.
        if not target.is_file() or target.is_symlink() or sha(target) != expected:
            raise SystemExit(f"QEMU fixture copy changed reviewed input: {name}")
    built = work / "qemu-build"
    built.mkdir()
    command([source / "configure", *evidence["configure"]], cwd=built)
    command(["ninja", "-C", built, "-j", str(jobs()), "tests/unit/test-locked-vram"])
    verify_compilation(built, source, stage)
    binary = built / "tests/unit/test-locked-vram"
    if not binary.is_file() or binary.is_symlink():
        raise SystemExit("LockedVRAM unit target missing after build")
    run_args = [binary, "--unit", stage["id"]]
    pair_sha = None
    if stage["id"] == "22":
        pair_binary = gpu_pair(work, evidence)
        pair_sha = sha(pair_binary)
        run_args += ["--pair", pair_binary]
    command(run_args, timeout=120)
    if inputs_for(stage, args.profile, selected) != {
            name: value for name, value in evidence.items()
            if name != "implementation_state_sha256"}:
        raise SystemExit("LockedVRAM inputs changed during fixture build or run")
    if evidence["profile"] == "development" and state_digest(
            profile_state(args.implementation_root)) != evidence["implementation_state_sha256"]:
        raise SystemExit("authored implementation drifted during fixture run")
    if pair_sha is not None and sha(pair_binary) != pair_sha:
        raise SystemExit("GPU pair binary changed after test")
    (work / "result.json").write_text(json.dumps({
        "owner": OWNER, "input_key": key, "unit": stage["id"],
        "profile": evidence["profile"], "test_binary_sha256": sha(binary),
        "gpu_pair_sha256": pair_sha}, sort_keys=True, indent=2) + "\n")
    print(f"TU LOCKED VRAM FIXTURE PASS unit={stage['id']} "
          f"profile={evidence['profile']} input={key} binary_sha256={sha(binary)} "
          f"gpu_pair_sha256={pair_sha} workspace={work}")


if __name__ == "__main__":
    main()
