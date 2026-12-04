#!/usr/bin/env python3
"""Build one cumulative RVOS/QEMU unit from its selected sources."""

import argparse
import copy
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from qemu_build import build_qemu, qemu_configure
from curriculum_contract import MIGRATION, capability_flags, validate_catalog

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
RSCVOS = ROOT / "rscvos"
OS = RSCVOS / "os"
QEMU_SOURCE = ROOT / "tgpgpuos"
OUTPUT = ROOT / "build/tutorial-system"
CROSS = "riscv64-unknown-elf-"
FLAGS = ["-nostdlib", "-fno-builtin", "-mcmodel=medany", "-g",
         "-ffunction-sections", "-fdata-sections",
         "-march=rv64imac_zicsr_zifencei", "-mabi=lp64"]
USER_SUPPORT = ["support/tu_uapi.h", "support/tu_userlib.h",
                "support/tu_userlib.c", "support/user.ld",
                "support/user_start.S"]


def command(*args, cwd=None):
    print("+", *map(str, args), flush=True)
    subprocess.run([str(arg) for arg in args], cwd=cwd, check=True)


def version_line(program):
    result = subprocess.run([program, "--version"], check=True,
                            capture_output=True, text=True)
    return result.stdout.splitlines()[0]


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def stage_table():
    data = json.loads((HERE / "stages.json").read_text())
    if data.get("version") != 2 or len(data.get("units", [])) != 61:
        raise SystemExit("unit manifest must declare version 2 and 61 units")
    units = data["units"]
    if any("features" in item for item in units):
        raise SystemExit("features are derived from chapter order, not supplied by units")
    for index, item in enumerate(units):
        if item.get("extends"):
            if index == 0 or item["extends"] != units[index - 1]["id"]:
                raise SystemExit("unit may extend only its immediate predecessor")
            previous = units[index - 1]
            inherited = copy.deepcopy(previous)
            for field in ("id", "slug", "title", "status", "document",
                          "device_level", "depends", "device_counts"):
                inherited[field] = item[field]
            for field in ("fixed_tests", "user_tests", "device_modules",
                          "device_headers", "gpu_tests", "gpu_fp_tests",
                          "development_modules", "provided_extra",
                          "user_modules", "shared_headers", "fixed_headers"):
                inherited[field] = [*inherited.get(field, []),
                                    *item.get("add_" + field, [])]
            inherited["user_gpu_blobs"].update(item.get("add_user_gpu_blobs", {}))
            if "real_model_gate" in item:
                inherited["real_model_gate"] = item["real_model_gate"]
            inherited["assertions"] = [*previous["assertions"],
                                       f"TU UNIT PASS unit={item['id']}"]
            units[index] = inherited
    if [item.get("id") for item in units] != [f"{index:02d}" for index in range(61)]:
        raise SystemExit("unit IDs must be unique and consecutive from 00 to 60")
    parts = data.get("parts", [])
    covered = []
    if len(parts) != 12:
        raise SystemExit("the 61 numbered chapters require exactly 12 reviewed parts")
    for part in parts:
        if (not re.fullmatch(r"part-\d{2}-[a-z0-9-]+", part.get("slug", "")) or
                not isinstance(part.get("title"), str) or
                not part["title"] or
                not re.fullmatch(r"\d{2}", part.get("first", "")) or
                not re.fullmatch(r"\d{2}", part.get("last", ""))):
            raise SystemExit("invalid part catalog entry")
        first, last = int(part["first"]), int(part["last"])
        if last - first + 1 not in (4, 5, 6, 7):
            raise SystemExit("each part must contain four to seven chapters")
        covered.extend((index, part["slug"]) for index in range(first, last + 1))
    if [index for index, _ in covered] != list(range(1, 62)):
        raise SystemExit("the part catalog must cover chapters 01..61 exactly once")
    chapters = data.get("chapters", [])
    if (len(chapters) != 62 or
            [item.get("id") for item in chapters] !=
            [f"{index:02d}" for index in range(62)] or
            chapters[0] != {"id": "00", "document": "preparation.md", "unit_id": "00"}):
        raise SystemExit("chapter catalog must enumerate 00..61")
    chapter_documents = set()
    mapped_units = []
    for index, chapter in enumerate(chapters):
        document = chapter.get("document")
        unit_id = chapter.get("unit_id")
        expected_document = ("preparation.md" if index == 0 else
                             "part-02-simt-execution/06-gpgpu-c-model.md"
                             if index == 6 else
                             next(slug for number, slug in covered
                                  if number == index) +
                             f"/{index:02d}-{units[int(unit_id)]['slug']}.md")
        if (set(chapter) != {"id", "document", "unit_id"} or
                not isinstance(document, str) or
                document in chapter_documents or
                (unit_id is None) != (index == 6) or
                document != expected_document):
            raise SystemExit(f"invalid chapter catalog entry {index:02d}")
        chapter_documents.add(document)
        if unit_id is not None:
            mapped_units.append(unit_id)
            if units[int(unit_id)]["document"] != document:
                raise SystemExit(f"unit document differs from chapter {index:02d}")
    if len(mapped_units) != 61 or set(mapped_units) != {
            f"{index:02d}" for index in range(61)}:
        raise SystemExit("each UNIT must map to one chapter")
    for position, unit_id in enumerate(mapped_units):
        units[int(unit_id)]["features"] = mapped_units[:position + 1]
    required = {"id", "slug", "title", "status", "document", "device_level",
                "depends", "development_modules", "provided_extra", "fixed_tests",
                "device_modules", "device_headers", "gpu_tests", "device_counts",
                "assertions"}
    allowed = required | {"features", "fixed_headers", "gpu_fp_tests", "user_tests",
                          "shared_headers", "user_modules", "user_gpu_blobs",
                          "real_model_gate"}
    for index, item in enumerate(units):
        if (not required <= item.keys() or not item.keys() <= allowed or
                item["document"] not in chapter_documents):
            raise SystemExit(f"invalid unit manifest entry {index:02d}")
        headers = item.get("fixed_headers", [])
        fp_tests = item.get("gpu_fp_tests", [])
        user_tests = item.get("user_tests", [])
        user_modules = item.get("user_modules", [])
        user_gpu_blobs = item.get("user_gpu_blobs", {})
        if (not isinstance(headers, list) or
                any(not isinstance(path, str) or
                    not re.fullmatch(r"tests/units/[A-Za-z0-9_]+\.h", path)
                    for path in headers) or
                len(headers) != len(set(headers))):
            raise SystemExit(f"invalid fixed-header list {index:02d}")
        if (not isinstance(fp_tests, list) or
                len(fp_tests) != len(set(fp_tests)) or
                any(path not in item["gpu_tests"] or not path.endswith(".S")
                    for path in fp_tests)):
            raise SystemExit(f"invalid RV32F program list {index:02d}")
        if (not isinstance(user_tests, list) or
                len(user_tests) != len(set(user_tests)) or
                any(not isinstance(path, str) or not re.fullmatch(
                    r"tests/user/u\d{2}\.c", path) for path in user_tests) or
                (index < 12 and user_tests)):
            raise SystemExit(f"invalid RV64 user program list {index:02d}")
        if (not isinstance(user_modules, list) or
                any(not isinstance(path, str) or not re.fullmatch(
                    r"user/[A-Za-z0-9_]+\.(?:c|h)", path)
                    for path in user_modules) or
                len(user_modules) != len(set(user_modules)) or
                (index < 21 and user_modules)):
            raise SystemExit(f"invalid profile user module list {index:02d}")
        if (not isinstance(user_gpu_blobs, dict) or
                (index < 22 and user_gpu_blobs) or
                (item["status"] != "implemented" and user_gpu_blobs)):
            raise SystemExit(f"invalid user GPU blob mapping {index:02d}")
        for program, blobs in user_gpu_blobs.items():
            if (not isinstance(program, str) or program not in user_tests or
                    not isinstance(blobs, list) or not blobs or
                    any(not isinstance(path, str) or not re.fullmatch(
                        r"tests/gpu/[A-Za-z0-9_]+\.S", path) or
                        path not in item["gpu_tests"] for path in blobs) or
                    len(blobs) != len(set(blobs))):
                raise SystemExit(f"invalid user GPU blob mapping {index:02d}")
        if item["status"] == "implemented" and index >= 23:
            position = mapped_units.index(item["id"])
            previous_gpu_blobs = (units[int(mapped_units[position - 1])].get(
                "user_gpu_blobs", {}) if position else {})
            if any(user_gpu_blobs.get(program) != blobs
                   for program, blobs in previous_gpu_blobs.items()):
                raise SystemExit(
                    f"missing cumulative user GPU blobs {index:02d}")
        if item["status"] == "implemented":
            if (not isinstance(item["device_level"], int) or
                    isinstance(item["device_level"], bool) or
                    item["device_level"] < 0 or
                    not isinstance(item["device_counts"], list) or
                    not item["device_counts"] or
                    any(type(count) is not int or not 0 <= count <= 6
                        for count in item["device_counts"]) or
                    len(set(item["device_counts"])) != len(item["device_counts"]) or
                    (index == 0 and item["device_counts"] != [0]) or
                    (index > 0 and 0 in item["device_counts"]) or
                    not item["development_modules"] or
                    not item["fixed_tests"] or
                    (any(count > 0 for count in item["device_counts"]) and
                     not item["device_modules"]) or
                    not item["assertions"] or
                    any(not isinstance(marker, str) or not re.fullmatch(
                        r"TU (?:STAGE PASS stage|UNIT PASS unit|BASE PASS unit)=\d{2}", marker)
                        for marker in item["assertions"]) or
                    any(units[int(dep)]["status"] != "implemented"
                        for dep in item["depends"]) or
                    (item["device_level"] < 8 and fp_tests)):
                raise SystemExit(f"implemented unit contract mismatch {index:02d}")
        elif (item["status"] != "pending" or headers or fp_tests or user_tests or
              user_modules or
              item["device_level"] is not None or
              item["device_counts"] or len(item["fixed_tests"]) != 1 or
              item["fixed_tests"][0] != f"tests/units/u{index:02d}.c" or
              item["development_modules"] or item["device_modules"] or
              item["device_headers"] or item["gpu_tests"]):
            raise SystemExit(f"pending unit contract mismatch {index:02d}")
    try:
        validate_catalog(data, json.loads(MIGRATION.read_text()),
                         check_sources=False)
    except ValueError as error:
        raise SystemExit(f"curriculum contract: {error}") from error
    return data, {item["id"]: item for item in units}


def selected_unit(unit, stage):
    if unit is not None and stage is not None and unit != stage:
        raise SystemExit("UNIT and STAGE select different programs")
    return unit or stage or "00"


def jobs():
    value = os.environ.get("RVOSGPGPU_BUILD_JOBS", "4")
    if not value.isdecimal() or int(value) < 1:
        raise SystemExit("RVOSGPGPU_BUILD_JOBS must be a positive integer")
    return int(value)


def check_dependencies():
    required = [CROSS + "gcc", CROSS + "objcopy", "make", "dtc", "ninja"]
    missing = [name for name in required if shutil.which(name) is None]
    if missing:
        raise SystemExit("missing build tools: " + ", ".join(missing))
    for path in (OS / "arch/riscv/kernel/os.ld", QEMU_SOURCE / "configure",
                 OS / "arch/riscv/boot/loader/start.s", HERE / "stages.json"):
        if not path.is_file():
            raise SystemExit(f"missing source dependency: {path}")


def source_paths(stage, profile, table):
    sources = [ROOT / item for item in table["provided_kernel"]]
    sources += [ROOT / item for item in stage["provided_extra"]]
    sources += [HERE / profile / item for item in stage["development_modules"]]
    for item in stage.get("user_modules", []):
        directory = HERE / profile / "user"
        path = HERE / profile / item
        if ((HERE / profile).is_symlink() or directory.is_symlink() or
                path.is_symlink() or not directory.is_dir() or
                not path.is_file() or path.resolve().parent != directory):
            raise SystemExit(f"profile user module escapes its source directory: {path}")
        sources.append(path)
    sources += [HERE / item for item in stage["fixed_tests"]]
    sources += [HERE / item for item in stage.get("fixed_headers", [])]
    if (HERE / "tests/units").is_symlink():
        raise SystemExit("fixed-test header directory is symlinked")
    for item in stage.get("fixed_headers", []):
        path = HERE / item
        if path.is_symlink() or path.resolve().parent != HERE / "tests/units":
            raise SystemExit(f"fixed-test header escapes its source directory: {path}")
    sources += [HERE / item for item in stage.get("gpu_tests", [])]
    if stage.get("user_gpu_blobs", {}):
        if ((HERE / "tests").is_symlink() or
                (HERE / "tests/gpu").is_symlink() or
                (HERE / "tests/user").is_symlink()):
            raise SystemExit("user GPU blob source directory is symlinked")
        for item in stage["user_gpu_blobs"]:
            path = HERE / item
            if path.is_symlink() or path.resolve().parent != HERE / "tests/user":
                raise SystemExit(f"user GPU blob owner escapes its source directory: {path}")
        for items in stage["user_gpu_blobs"].values():
            for item in items:
                path = HERE / item
                if path.is_symlink() or path.resolve().parent != HERE / "tests/gpu":
                    raise SystemExit(f"user GPU blob escapes its source directory: {path}")
    if stage.get("user_tests", []):
        sources += [HERE / item for item in USER_SUPPORT]
        sources += [HERE / item for item in stage["user_tests"]]
    sources += [HERE / profile / item for item in
                stage["device_modules"] + stage["device_headers"]]
    sources += [HERE / "support/tu_contract.h", HERE / "support/tu_device_abi.h",
                OS / "arch/riscv/kernel/os.ld",
                HERE / "stages.json", HERE / "build.py", HERE / "run.py",
                HERE / "qemu_build.py", HERE / "curriculum_contract.py",
                HERE / "curriculum_migration.json"]
    if int(stage["id"]) >= 46:
        sources.append(HERE / "support/tu_trace.h")
    if stage["id"] == "46":
        sources += [HERE / "trace_fixture.py",
                    ROOT / "scripts/export-gpgpu-trace.py"]
    if stage["id"] == "47":
        sources += [HERE / "cycle_fixture.py",
                    ROOT / "scripts/export-gpgpu-trace.py"]
    if stage.get("real_model_gate"):
        sources.append(HERE / "real_model_gate.py")
    sources += [HERE / item for item in stage.get("shared_headers", [])]
    for path in sources:
        if not path.is_file():
            raise SystemExit(f"missing stage source: {path}")
    return sources


def qemu_files():
    for base, dirs, names in os.walk(QEMU_SOURCE):
        dirs[:] = sorted(item for item in dirs if item not in
                         {"build", ".git", "__pycache__", ".venv"})
        for name in sorted(names):
            path = Path(base) / name
            if path.is_file():
                yield path


def source_tree_files(base):
    for directory, dirs, names in os.walk(base):
        dirs[:] = sorted(item for item in dirs if item not in
                         {"build", ".git", "__pycache__", ".venv"})
        for name in sorted(names):
            path = Path(directory) / name
            if path.is_file():
                yield path


def input_manifest(stage, profile, table):
    files = sorted(set(source_paths(stage, profile, table)) |
                   {OS / "arch/riscv/boot/loader/start.s", OS / "arch/riscv/boot/loader/boot.lds",
                    OS / "arch/riscv/boot/trusted_domain/startup.s",
                    OS / "arch/riscv/boot/trusted_domain/link.lds",
                    OS / "arch/riscv/boot/dts/rscvos_sbi.dts",
                    ROOT / "shared/gpgpu_abi.h",
                    ROOT / "shared/gpgpu_trace.h",
                    ROOT / "shared/riscv_iommu_abi.h",
                    *qemu_files(), *source_tree_files(OS / "include"),
                    *source_tree_files(RSCVOS / "opensbi-1.2")})
    return {str(path.relative_to(ROOT)): digest(path) for path in files}


def trace_mode(stage_id):
    value = os.environ.get("TU_TRACE", "0")
    if value not in ("0", "1"):
        raise SystemExit("TU_TRACE must be 0 or 1")
    return int(value) if stage_id in ("46", "47", "60") else 0


def iommu_strict_mode(stage_id, profile):
    value = os.environ.get("TU_IOMMU_STRICT_MODE", "0")
    if value not in ("0", "1", "2"):
        raise SystemExit("TU_IOMMU_STRICT_MODE must be 0, 1 (map), or 2 (unmap)")
    if value != "0" and (stage_id != "05" or profile != "reference"):
        raise SystemExit("IOMMU strict fixture requires U05 reference")
    return int(value)


def work_path(stage_id, profile, inputs):
    encoded = json.dumps({"inputs": inputs, "trace_mode": trace_mode(stage_id),
                          "iommu_strict_mode":
                          iommu_strict_mode(stage_id, profile)},
                         sort_keys=True, separators=(",", ":"))
    fingerprint = hashlib.sha256(encoded.encode()).hexdigest()[:16]
    return OUTPUT / profile / stage_id / fingerprint, fingerprint


def boot_components(work):
    boot = work / "boot"
    low = boot / "lowlevel"
    trusted = boot / "trusted"
    low.mkdir(parents=True, exist_ok=True)
    trusted.mkdir(parents=True, exist_ok=True)
    command(CROSS + "gcc", "-x", "assembler-with-cpp", "-c",
            OS / "arch/riscv/boot/loader/start.s", "-o", low / "start.o")
    command(CROSS + "gcc", "-nostdlib", "-T", OS / "arch/riscv/boot/loader/boot.lds",
            "-Wl,--gc-sections", low / "start.o", "-o", low / "fw.elf")
    command(CROSS + "objcopy", "-O", "binary", "-S", low / "fw.elf",
            low / "fw.bin")
    command(CROSS + "gcc", "-x", "assembler-with-cpp", "-c",
            OS / "arch/riscv/boot/trusted_domain/startup.s", "-o", trusted / "start.o")
    command(CROSS + "gcc", "-nostdlib", "-T",
            OS / "arch/riscv/boot/trusted_domain/link.lds", "-Wl,--gc-sections",
            trusted / "start.o", "-o", trusted / "fw.elf")
    command(CROSS + "objcopy", "-O", "binary", "-S",
            trusted / "fw.elf", trusted / "fw.bin")
    sbi_output = boot / "opensbi"
    command("make", "-C", RSCVOS / "opensbi-1.2", f"O={sbi_output}",
            f"CROSS_COMPILE={CROSS}", "PLATFORM=rscvos", "-j", jobs())
    sbi = sbi_output / "platform/rscvos/firmware/fw_jump.bin"
    dtb = boot / "rscvos_sbi.dtb"
    command("dtc", "-I", "dts", "-O", "dtb", "-o", dtb,
            OS / "arch/riscv/boot/dts/rscvos_sbi.dts")
    return low / "fw.bin", dtb, sbi, trusted / "fw.bin"


def build_gpu_blobs(stage, work):
    artifacts = []
    objects = []
    for item in stage.get("gpu_tests", []):
        source = HERE / item
        compile_source = source
        if source.name == "transformer_bundle.S":
            # One private Module image exposes one main entry.  Retain the
            # standalone operator sources and namespace their local labels
            # only in this generated dispatch image.
            operations = ("gemv_fp32", "rmsnorm_fp32", "attn_append",
                          "attn_qk", "attn_softmax", "attn_pv",
                          "swiglu_fp32", "residual_add", "rope_half",
                          "embedding_gather", "argmax_fp32")
            lines = [".option norvc", ".option norelax", ".section .text",
                     ".globl _start", "_start:", "    lw t6, 0(a0)",
                     "    addi a0, a0, 4"]
            for opcode, operation in enumerate(operations):
                lines += [f"    addi t5, x0, {opcode}",
                          f"    beq t6, t5, .Lbundle_{operation}"]
            lines.append("    ebreak")
            for operation in operations:
                body = (HERE / "tests/gpu" / f"{operation}.S").read_text()
                body = re.sub(r"(?m)^\s*\.(?:option|section|globl)\b[^\n]*\n",
                              "", body)
                body = re.sub(r"\.L([A-Za-z0-9_]+)",
                              lambda match: f".L{operation}_{match[1]}",
                              body)
                body = re.sub(r"(?m)^_start:",
                              f".Lbundle_{operation}:", body)
                lines.append(body)
            compile_source = work / "gpu-kernels" / "transformer-bundle-built.S"
            compile_source.parent.mkdir(parents=True, exist_ok=True)
            compile_source.write_text("\n".join(lines) + "\n")
        name = source.stem
        directory = work / "gpu-kernels"
        directory.mkdir(parents=True, exist_ok=True)
        elf = directory / f"{name}.elf"
        binary = directory / f"{name}.bin"
        wrapper = directory / f"{name}-embed.S"
        embedded = directory / f"{name}-embed.o"
        march = ("rv32if_zicsr" if item in stage.get("gpu_fp_tests", [])
                 else "rv32i_zicsr")
        gpu_flags = ["-nostdlib", f"-march={march}", "-mabi=ilp32",
                     "-Wl,--build-id=none", "-Wl,-Ttext=0", "-Wl,-e,_start"]
        link_command = [CROSS + "gcc", *gpu_flags, compile_source, "-o", elf]
        command(*link_command)
        if elf.read_bytes()[:6] != b"\x7fELF\x01\x01":
            raise SystemExit(f"GPU program is not little-endian ELF32: {elf}")
        copy_command = [CROSS + "objcopy", "-O", "binary", "-j", ".text",
                        elf, binary]
        command(*copy_command)
        if not binary.stat().st_size:
            raise SystemExit(f"empty RV32 GPU program: {source}")
        symbol = f"tu_gpu_{name}"
        wrapper.write_text(
            f'.section .rodata.tu_gpu,"a",@progbits\n.balign 4\n'
            f'.global {symbol}_start\n{symbol}_start:\n'
            f'.incbin "{binary}"\n'
            f'.global {symbol}_end\n{symbol}_end:\n')
        embed_command = [CROSS + "gcc", *FLAGS, "-c", wrapper, "-o", embedded]
        command(*embed_command)
        artifacts.append({"source": str(source.relative_to(ROOT)),
                          "source_sha256": digest(source),
                          "rv32_isa": march,
                          "rv32_elf": str(elf), "rv32_elf_sha256": digest(elf),
                          "rv32_binary": str(binary),
                          "rv32_binary_sha256": digest(binary),
                          "rv32_binary_size": binary.stat().st_size,
                          "symbols": [symbol + "_start", symbol + "_end"],
                          "link_command": list(map(str, link_command)),
                          "objcopy_command": list(map(str, copy_command)),
                          "embed_command": list(map(str, embed_command))})
        objects.append({"purpose": "kernel fixed-test GPU image",
                        "source": str(source.relative_to(ROOT)),
                        "sha256": digest(source), "generated_from": str(binary),
                        "object": str(embedded),
                        "object_sha256": digest(embedded),
                        "command": list(map(str, embed_command))})
    (work / "gpu-blobs.json").write_text(
        json.dumps(artifacts, ensure_ascii=False, indent=2) + "\n")
    return objects, artifacts


def build_user_blobs(stage, profile, work, gpu_artifacts):
    """Compile each reviewed RV64 U-mode program as a whole ELF image."""
    if not stage.get("user_tests", []):
        return []
    root = work / "user-programs"
    root.mkdir(parents=True, exist_ok=True)
    flags = [*FLAGS, "-msmall-data-limit=0", "-mno-relax",
             f"-DTU_STAGE={stage['device_level']}",
             f"-DTU_UNIT={int(stage['id'])}",
             *capability_flags(stage),
             f"-I{HERE / 'support'}", f"-I{OS / 'include'}"]
    if int(stage["id"]) >= 53:
        flags.append(f"-I{work}")
    if stage.get("user_modules", []):
        flags.append(f"-I{HERE / profile / 'user'}")
    records = []
    embedded_objects = []
    gpu_by_source = {item["source"]: item for item in gpu_artifacts}
    for item in stage["user_tests"]:
        name = Path(item).stem
        directory = root / name
        directory.mkdir(parents=True, exist_ok=True)
        source_files = [HERE / "support/user_start.S",
                        HERE / "support/tu_userlib.c",
                        *[HERE / profile / module for module in
                          stage.get("user_modules", []) if module.endswith(".c")],
                        HERE / item]
        object_records = []
        for index, source in enumerate(source_files):
            target = directory / f"{index:02d}-{source.stem}.o"
            args = [CROSS + "gcc", *flags, "-c", source, "-o", target]
            command(*args)
            object_records.append({"source": str(source.relative_to(ROOT)),
                                   "source_sha256": digest(source),
                                   "object": str(target),
                                   "object_sha256": digest(target),
                                   "command": list(map(str, args))})
        user_gpu_embeds = []
        for gpu_source in stage.get("user_gpu_blobs", {}).get(item, []):
            artifact = gpu_by_source[f"examples/tutorial/{gpu_source}"]
            binary = Path(artifact["rv32_binary"])
            if digest(binary) != artifact["rv32_binary_sha256"]:
                raise SystemExit(f"RV32 GPU image changed before user embedding: {binary}")
            symbol = f"tu_user_gpu_{Path(gpu_source).stem}"
            wrapper = directory / f"{Path(gpu_source).stem}-user-gpu.S"
            embedded_gpu = directory / f"{Path(gpu_source).stem}-user-gpu.o"
            wrapper.write_text(
                f'.section .rodata.tu_user_gpu,"a",@progbits\n.balign 4\n'
                f'.global {symbol}_start\n{symbol}_start:\n'
                f'.incbin "{binary}"\n'
                f'.global {symbol}_end\n{symbol}_end:\n')
            embed_gpu = [CROSS + "gcc", *flags, "-c", wrapper,
                         "-o", embedded_gpu]
            command(*embed_gpu)
            user_gpu_embeds.append({
                "purpose": "user ELF read-only GPU image",
                "gpu_source": artifact["source"],
                "gpu_source_sha256": artifact["source_sha256"],
                "rv32_isa": artifact["rv32_isa"],
                "gpu_link_command": artifact["link_command"],
                "gpu_objcopy_command": artifact["objcopy_command"],
                "gpu_elf": artifact["rv32_elf"],
                "gpu_elf_sha256": artifact["rv32_elf_sha256"],
                "gpu_binary": artifact["rv32_binary"],
                "gpu_binary_sha256": artifact["rv32_binary_sha256"],
                "gpu_binary_size": artifact["rv32_binary_size"],
                "wrapper": str(wrapper), "wrapper_sha256": digest(wrapper),
                "object": str(embedded_gpu),
                "object_sha256": digest(embedded_gpu),
                "command": list(map(str, embed_gpu)),
                "symbols": [symbol + "_start", symbol + "_end"]})
        elf = directory / f"{name}.elf"
        link = [CROSS + "gcc", *flags,
                "-Wl,--no-relax,--gc-sections,--build-id=none",
                "-T", HERE / "support/user.ld", "-o", elf,
                *[entry["object"] for entry in object_records],
                *[entry["object"] for entry in user_gpu_embeds]]
        command(*link)
        image = elf.read_bytes()
        if (len(image) < 64 or image[:6] != b"\x7fELF\x02\x01" or
                int.from_bytes(image[16:18], "little") != 2 or
                int.from_bytes(image[18:20], "little") != 243 or
                int.from_bytes(image[24:32], "little") != 0x10000):
            raise SystemExit(f"invalid RV64 U-mode ELF or entry address: {elf}")
        symbol = f"tu_user_{name}"
        wrapper = directory / f"{name}-embed.S"
        embedded = directory / f"{name}-embed.o"
        wrapper.write_text(
            f'.section .rodata.tu_user,"a",@progbits\n.balign 8\n'
            f'.global {symbol}_start\n{symbol}_start:\n'
            f'.incbin "{elf}"\n'
            f'.global {symbol}_end\n{symbol}_end:\n')
        embed = [CROSS + "gcc", *FLAGS, "-msmall-data-limit=0",
                 "-mno-relax", "-c", wrapper, "-o", embedded]
        command(*embed)
        records.append({"program": item,
                        "linker_script": "examples/tutorial/support/user.ld",
                        "linker_script_sha256": digest(HERE / "support/user.ld"),
                        "inputs": object_records,
                        "user_gpu_embeds": user_gpu_embeds,
                        "link_command": list(map(str, link)),
                        "elf": str(elf), "elf_sha256": digest(elf),
                        "elf_bytes": len(image),
                        "symbols": [symbol + "_start", symbol + "_end"],
                        "embed_command": list(map(str, embed)),
                        "embed_object": str(embedded),
                        "embed_object_sha256": digest(embedded)})
        embedded_objects.append({"source": item,
                                 "sha256": digest(HERE / item),
                                 "generated_from": str(elf),
                                 "object": str(embedded),
                                 "object_sha256": digest(embedded),
                                 "command": list(map(str, embed))})
    (work / "user-programs.json").write_text(
        json.dumps(records, ensure_ascii=False, indent=2) + "\n")
    return embedded_objects


def audit_user_kernel(elf, object_map, work):
    """Check the shared trap page and reject GP/TLS/relax relocations."""
    nm_command = [CROSS + "nm", "--defined-only", elf]
    nm_result = subprocess.run([str(item) for item in nm_command],
                               check=True, capture_output=True, text=True)
    required = {"trampoline", "_strampoline", "__alltraps",
                "__restore", "__switch"}
    symbols = {name: [] for name in required}
    for line in nm_result.stdout.splitlines():
        fields = line.split()
        if (len(fields) == 3 and fields[2] in symbols and
                re.fullmatch(r"[0-9a-fA-F]+", fields[0])):
            symbols[fields[2]].append(int(fields[0], 16))
    if any(len(values) != 1 for values in symbols.values()):
        raise SystemExit("U-mode kernel needs one trap/switch entry each")
    base = symbols["trampoline"][0]
    end = symbols["_strampoline"][0]
    if (base % 4096 or not 0 < end - base <= 4096 or
            any(not base <= symbols[name][0] < end or
                symbols[name][0] // 4096 != base // 4096
                for name in ("__alltraps", "__restore"))):
        raise SystemExit("U-mode trap entries do not fit one mapped page")
    relocation_commands = []
    forbidden = re.compile(r"R_RISCV_(?:RELAX|GPREL\w*|GOT\w*|"
                           r"TPREL\w*|TLS\w*|TLSDESC\w*)\b")
    for item in object_map:
        args = [CROSS + "readelf", "-rW", item["object"]]
        result = subprocess.run([str(part) for part in args], check=True,
                                capture_output=True, text=True)
        if forbidden.search(result.stdout):
            raise SystemExit(f"GP/TLS/relax relocation in {item['object']}")
        relocation_commands.append(list(map(str, args)))
    (work / "user-kernel-abi-audit.json").write_text(json.dumps({
        "trap_context_bytes": 296,
        "task_context_bytes": 112,
        "layout_assertions": "compiled from profile kernel/task.h",
        "trampoline_page_start": base,
        "trampoline_section_end": end,
        "symbols": {name: values[0] for name, values in symbols.items()},
        "symbol_command": list(map(str, nm_command)),
        "relocation_commands": relocation_commands,
        "forbidden_relocations": forbidden.pattern,
    }, indent=2) + "\n")


def fixed_test_symbols(paths):
    """Separate tu_main roots from device helpers called by those roots."""
    roots = []
    helpers = []
    for path in paths:
        if re.fullmatch(r"tests/kernel/stage\d{2}\.c", path):
            roots.append("tu_test_stage" + Path(path).stem[5:])
        elif re.fullmatch(r"tests/device/stage\d{2}\.c", path):
            helpers.append("tu_test_device_stage" + Path(path).stem[5:])
        elif re.fullmatch(r"tests/units/u\d{2}\.c", path):
            roots.append("tu_test_unit" + Path(path).stem[1:])
        elif path == "tests/units/u17_pool_base.c":
            roots.append("tu_test_pool_base")
        elif path == "tests/units/u18_free_base.c":
            roots.append("tu_test_free_base")
        elif path == "tests/units/tu_test_support.c":
            # Reviewed shared fixture implementation, not a tu_main entry.
            continue
        else:
            raise SystemExit(f"unknown fixed test entry: {path}")
    if (len(roots) != len(set(roots)) or
            len(helpers) != len(set(helpers)) or
            set(roots) & set(helpers)):
        raise SystemExit("duplicate fixed-test entry symbol")
    return roots, helpers


def audit_fixed_test_wiring(stage, object_map, elf, work):
    """Require every cumulative fixed test to be referenced by the real entry."""
    expected, expected_helpers = fixed_test_symbols(stage["fixed_tests"])
    main_items = [item for item in object_map if
                  item["source"] == "examples/tutorial/support/tu_main.c"]
    if len(main_items) != 1:
        raise SystemExit("fixed-test wiring needs exactly one tu_main object")
    main = main_items[0]
    main_object = Path(main["object"])
    if digest(main_object) != main["object_sha256"]:
        raise SystemExit("fixed-test main object changed after compilation")
    undefined_command = [CROSS + "nm", "-u", main_object]
    result = subprocess.run([str(part) for part in undefined_command],
                            check=True, capture_output=True, text=True)
    references = []
    for line in result.stdout.splitlines():
        fields = line.split()
        if (len(fields) == 2 and fields[0] == "U" and
                re.fullmatch(r"tu_test_(?:(?:stage|unit)\d{2}|pool_base|free_base)", fields[1])):
            references.append(fields[1])
    if sorted(references) != sorted(expected):
        raise SystemExit("fixed-test main references do not match unit " +
                         stage["id"] + ": " + ",".join(references))
    support_source = "examples/tutorial/tests/units/tu_test_support.c"
    support_expected = "tests/units/tu_test_support.c" in stage["fixed_tests"]
    support_items = [item for item in object_map if item["source"] == support_source]
    if len(support_items) != int(support_expected) or any(
            digest(Path(item["object"])) != item["object_sha256"]
            for item in support_items):
        raise SystemExit("fixed-test support object is absent or changed")
    helper_references = {}
    for symbol in expected_helpers:
        suffix = symbol.removeprefix("tu_test_device_stage")
        owner_source = f"examples/tutorial/tests/kernel/stage{suffix}.c"
        owners = [item for item in object_map if item["source"] == owner_source]
        if len(owners) != 1:
            raise SystemExit(f"device helper has no unique root: {symbol}")
        owner = owners[0]
        owner_object = Path(owner["object"])
        if digest(owner_object) != owner["object_sha256"]:
            raise SystemExit(f"device helper root object changed: {symbol}")
        found = subprocess.run([CROSS + "nm", "-u", owner_object], check=True,
                               capture_output=True, text=True)
        calls = [line.split()[1] for line in found.stdout.splitlines()
                 if len(line.split()) == 2 and line.split()[0] == "U"]
        if calls.count(symbol) != 1:
            raise SystemExit(f"device helper is not called by its root: {symbol}")
        helper_references[symbol] = owner_source
    defined_command = [CROSS + "nm", "--defined-only", elf]
    result = subprocess.run([str(part) for part in defined_command],
                            check=True, capture_output=True, text=True)
    definitions = []
    main_entry = []
    for line in result.stdout.splitlines():
        fields = line.split()
        if len(fields) != 3 or fields[1] not in {"T", "t"}:
            continue
        if re.fullmatch(r"tu_test_(?:(?:stage|unit|device_stage)\d{2}|pool_base|free_base)", fields[2]):
            definitions.append(fields[2])
        if fields[2] == "os_main":
            main_entry.append(fields[0])
    if sorted(definitions) != sorted(expected + expected_helpers) or len(main_entry) != 1:
        raise SystemExit("fixed-test ELF definitions or os_main mismatch for unit " +
                         stage["id"])
    (work / "fixed-test-wiring-audit.json").write_text(json.dumps({
        "unit": stage["id"],
        "expected": expected,
        "expected_device_helpers": expected_helpers,
        "device_helper_references": helper_references,
        "fixed_support_source": support_source if support_expected else None,
        "main_source": main["source"],
        "main_source_sha256": main["sha256"],
        "main_object": str(main_object),
        "main_object_sha256": main["object_sha256"],
        "undefined_command": list(map(str, undefined_command)),
        "main_references": references,
        "elf": str(elf),
        "elf_sha256": digest(elf),
        "defined_command": list(map(str, defined_command)),
        "elf_test_definitions": definitions,
        "os_main_address": main_entry[0],
    }, indent=2) + "\n")


def build_kernel(stage, profile, table, work):
    sources = source_paths(stage, profile, table)
    device_sources = {HERE / profile / item for item in stage["device_modules"]}
    gpu_sources = {HERE / item for item in stage.get("gpu_tests", [])}
    user_sources = {HERE / item for item in stage.get("user_tests", [])}
    if user_sources:
        user_sources.update(HERE / item for item in USER_SUPPORT)
    user_sources.update(HERE / profile / item for item in
                        stage.get("user_modules", []))
    kernel_sources = [path for path in sources if path.suffix in {".c", ".S"}
                      and path not in device_sources and path not in gpu_sources
                      and path not in user_sources]
    objects = work / "kernel-objects"
    objects.mkdir(parents=True, exist_ok=True)
    object_map = []
    kernel_flags = [*FLAGS, f"-DTU_STAGE={stage['device_level']}",
                    f"-DTU_UNIT={int(stage['id'])}",
                    *capability_flags(stage),
                    f"-DTU_IOMMU={int(stage['id']) >= 4:d}",
                    f"-DTU_IOMMU_STRICT_MODE={iommu_strict_mode(stage['id'], profile)}"]
    if stage["id"] in ("46", "47", "60"):
        kernel_flags.append(f"-DTU_TRACE={trace_mode(stage['id'])}")
    if stage.get("user_tests", []):
        kernel_flags += ["-msmall-data-limit=0", "-mno-relax"]
    kernel_includes = [f"-I{OS / 'include'}", f"-I{HERE / 'support'}",
                       f"-I{HERE / profile / 'kernel'}"]
    if int(stage["id"]) >= 52:
        command(sys.executable, HERE / "test_model_import.py")
        command(sys.executable, HERE / "model_import.py",
                "--fixture-header", work / "u52_fixture_generated.h")
        kernel_includes.append(f"-I{work}")
    if int(stage["id"]) >= 53:
        command(sys.executable, HERE / "transformer_oracle.py",
                "--header", work / "transformer_oracle_generated.h")
        if f"-I{work}" not in kernel_includes:
            kernel_includes.append(f"-I{work}")
    for index, source in enumerate(kernel_sources):
        target = objects / f"{index:03d}-{source.stem}.o"
        args = [CROSS + "gcc", *kernel_flags,
                *kernel_includes,
                "-c", source, "-o", target]
        command(*args)
        object_map.append({"source": str(source.relative_to(ROOT)),
                           "sha256": digest(source), "object": str(target),
                           "object_sha256": digest(target), "command": list(map(str, args))})
    gpu_objects, gpu_artifacts = build_gpu_blobs(stage, work)
    object_map.extend(gpu_objects)
    object_map.extend(build_user_blobs(stage, profile, work, gpu_artifacts))
    (work / "kernel-objects.json").write_text(
        json.dumps(object_map, ensure_ascii=False, indent=2) + "\n")
    elf = work / "os.elf"
    link_flags = [*kernel_flags, "-Wl,--gc-sections,--build-id=none"]
    if stage.get("user_tests", []):
        link_flags += ["-Wl,--no-relax",
                       "-Wl,--undefined=__alltraps",
                       "-Wl,--undefined=__restore",
                       "-Wl,--undefined=__switch"]
    command(CROSS + "gcc", *link_flags,
            "-T", OS / "arch/riscv/kernel/os.ld", f"-Wl,-Map={work / 'os.map'}",
            "-o", elf, *[item["object"] for item in object_map])
    audit_fixed_test_wiring(stage, object_map, elf, work)
    if stage.get("user_tests", []):
        audit_user_kernel(elf, object_map, work)
    os_bin = work / "os.bin"
    command(CROSS + "objcopy", "-O", "binary", elf, os_bin)
    return os_bin


def build_firmware(work, os_bin):
    parts = boot_components(work) + (os_bin,)
    offsets = (0, 0x80000, 0x200000, 0x400000, 0x800000)
    limits = (0x80000, 0x80000, 0x200000, 0x400000, 0x600000)
    details = []
    firmware = work / "fw.bin"
    with firmware.open("wb") as target:
        target.truncate(32 * 1024 * 1024)
        for path, offset, limit in zip(parts, offsets, limits):
            if not path.is_file() or path.stat().st_size > limit:
                raise SystemExit(f"firmware component absent or too large: {path}")
            content = path.read_bytes()
            target.seek(offset)
            target.write(content)
            details.append({"source": str(path), "offset": offset,
                            "size": len(content), "sha256": hashlib.sha256(content).hexdigest()})
    (work / "firmware-components.json").write_text(
        json.dumps(details, ensure_ascii=False, indent=2) + "\n")
    return firmware


def build(stage_id, profile):
    check_dependencies()
    table, stages = stage_table()
    if profile not in table["profiles"]:
        raise SystemExit("PROFILE must be development or reference")
    if stage_id not in stages or stages[stage_id]["status"] != "implemented":
        raise SystemExit(f"unit {stage_id} is pending, not implemented")
    stage = stages[stage_id]
    inputs = input_manifest(stage, profile, table)
    work, fingerprint = work_path(stage_id, profile, inputs)
    work.mkdir(parents=True, exist_ok=True)
    (work / "source-manifest.json").write_text(
        json.dumps({"scope": "repository source inputs, not host system headers",
                    "unit": stage_id, "device_level": stage["device_level"],
                    "features": stage["features"],
                    "fixed_tests": stage["fixed_tests"],
                    "user_tests": stage.get("user_tests", []),
                    "profile": profile, "trace_mode": trace_mode(stage_id),
                    "iommu": int(stage_id) >= 4,
                    "iommu_strict_mode": iommu_strict_mode(stage_id, profile),
                    "fingerprint": fingerprint, "inputs": inputs},
                   ensure_ascii=False, indent=2) + "\n")
    (work / "build-provenance.json").write_text(json.dumps({
        "unit": stage_id,
        "device_level": stage["device_level"],
        "features": stage["features"],
        "fixed_tests": stage["fixed_tests"],
        "user_tests": stage.get("user_tests", []),
        "capability_flags": capability_flags(stage),
        "profile": profile,
        "trace_mode": trace_mode(stage_id),
        "iommu": int(stage_id) >= 4,
        "iommu_strict_mode": iommu_strict_mode(stage_id, profile),
        "qemu_configure": qemu_configure(stage),
        "kernel_flags": FLAGS + [f"-DTU_STAGE={stage['device_level']}",
                                 f"-DTU_UNIT={int(stage_id)}",
                                 *capability_flags(stage),
                                 f"-DTU_IOMMU={int(stage_id) >= 4:d}",
                                 f"-DTU_IOMMU_STRICT_MODE={iommu_strict_mode(stage_id, profile)}"] +
                        ([f"-DTU_TRACE={trace_mode(stage_id)}"]
                        if stage_id in ("46", "47", "60") else []) +
                        (["-msmall-data-limit=0",
                          "-mno-relax"] if stage.get("user_tests", []) else []),
        "user_flags": (FLAGS + ["-msmall-data-limit=0", "-mno-relax"]
                       if stage.get("user_tests", []) else []),
        "rv32_gpu_flags_by_source": {
            item: ["-march=" + ("rv32if_zicsr" if item in
                     stage.get("gpu_fp_tests", []) else "rv32i_zicsr"),
                   "-mabi=ilp32", "-Wl,-Ttext=0", "-Wl,-e,_start"]
            for item in stage.get("gpu_tests", [])},
        "tools": {program: version_line(program) for program in
                  [CROSS + "gcc", CROSS + "objcopy", "ninja", "dtc", "make"]},
    }, ensure_ascii=False, indent=2) + "\n")
    os_bin = build_kernel(stage, profile, table, work)
    qemu = build_qemu(stage, profile, work, inputs, jobs())
    firmware = build_firmware(work, os_bin)
    print(f"TU BUILD PASS unit={stage_id} profile={profile} "
          f"source={fingerprint} firmware_sha256={digest(firmware)} "
          f"qemu_sha256={digest(qemu)}")
    return firmware, qemu, work, stage


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--unit")
    parser.add_argument("--stage")
    parser.add_argument("--profile", default="development")
    options = parser.parse_args()
    build(selected_unit(options.unit, options.stage), options.profile)
