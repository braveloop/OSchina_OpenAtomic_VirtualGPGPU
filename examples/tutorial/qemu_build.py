#!/usr/bin/env python3
"""Build and attest the isolated QEMU endpoint shared by compatible units."""

import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import shlex
import shutil
import stat
import subprocess
import sys
from curriculum_contract import capability_flags

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
QEMU_SOURCE = ROOT / "tgpgpuos"
CACHE = Path(os.environ.get("RVOSGPGPU_QEMU_CACHE_ROOT",
                            str(ROOT / "build/tutorial-system/qemu-cache")))
QEMU_CONFIGURE = ["--target-list=riscv64-softmmu", "--disable-gtk",
                  "--disable-sdl", "--enable-virtfs", "--disable-gio",
                  "--disable-download"]
QEMU_CAPABILITY_UNITS = ("19", "22", "36")
QEMU_SOURCE_CAPABILITIES = {
    *(f"TU_HAS_UNIT_{unit}" for unit in QEMU_CAPABILITY_UNITS),
    "TU_HAS_LOCKED_VRAM",
}
CAPABILITY_TOKEN = re.compile(rb"\bTU_HAS_[A-Za-z0-9_]+\b")
ENV_FLAGS = ("CC", "CXX", "AR", "LD", "CFLAGS", "CXXFLAGS", "CPPFLAGS",
             "LDFLAGS", "PKG_CONFIG", "PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR",
             "MESON", "NINJA", "PATH", "LD_LIBRARY_PATH", "CPATH",
             "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
             "LIBRARY_PATH", "COMPILER_PATH", "GCC_EXEC_PREFIX",
             "LD_RUN_PATH", "PYTHONPATH", "CONFIG_SITE")
OWNER = "rvos-gpgpu-qemu-cache-v1"
MAX_CANDIDATES = 16
VERSION_TARGET = (
    "qemu_version = custom_target('qemu-version.h',\n"
    "                             output: 'qemu-version.h',\n"
    "                             command: qemu_version_cmd,\n"
    "                             capture: true,\n"
    "                             build_by_default: true,\n"
    "                             build_always_stale: true)\n")


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def key_of(value):
    encoded = json.dumps(value, sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(encoded.encode()).hexdigest()


def qemu_capability_flags(stage):
    """Project the full kernel feature prefix onto reviewed device guards."""
    complete = set(capability_flags(stage))
    return [f"-DTU_HAS_UNIT_{unit}=1" for unit in QEMU_CAPABILITY_UNITS
            if f"-DTU_HAS_UNIT_{unit}=1" in complete]


def qemu_compiler_flags(stage):
    flags = [f"-DTU_STAGE={stage['device_level']}",
             f"-DTU_IOMMU={int(stage['id']) >= 4:d}",
             *qemu_capability_flags(stage)]
    if stage["id"] == "47":
        trace = os.environ.get("TU_TRACE", "0")
        if trace not in ("0", "1"):
            raise SystemExit("TU_TRACE must be 0 or 1")
        flags.append(f"-DTU_TRACE={trace}")
    return flags


def qemu_configure(stage):
    return QEMU_CONFIGURE + ["--extra-cflags=" +
                             " ".join(qemu_compiler_flags(stage))]


def validate_qemu_capability_sources(sources, *, root=None):
    """Fail closed if any copied input gains an unreviewed TU_HAS guard."""
    base = ROOT if root is None else root
    for name in sources:
        path = base / name
        required_regular(path)
        found = {token.decode("ascii") for token in
                 CAPABILITY_TOKEN.findall(path.read_bytes())}
        unknown = found - QEMU_SOURCE_CAPABILITIES
        if unknown:
            raise SystemExit(f"unreviewed QEMU capability in {name}: " +
                             ", ".join(sorted(unknown)))
        if "TU_HAS_LOCKED_VRAM" in found and not (
                name.startswith("examples/tutorial/") and
                ("/device/" in name or
                 name == "examples/tutorial/support/tu_device_abi.h")):
            raise SystemExit(f"nonlocal QEMU locked-VRAM guard: {name}")


def version_overlay():
    source = QEMU_SOURCE / "meson.build"
    original = source.read_text()
    if original.count(VERSION_TARGET) != 1:
        raise SystemExit("QEMU version target differs from the reviewed source")
    modified = original.replace(VERSION_TARGET,
                                VERSION_TARGET.replace(
                                    "build_always_stale: true)",
                                    "build_always_stale: false)"))
    return (modified, digest(source),
            hashlib.sha256(modified.encode()).hexdigest())


def command(*args, cwd=None, capture=False):
    print("+", *map(str, args), flush=True)
    return subprocess.run([str(arg) for arg in args], cwd=cwd, check=True,
                          capture_output=capture, text=capture)


def required_directory(path):
    if path.is_symlink() or (path.exists() and not path.is_dir()):
        raise SystemExit(f"foreign or symlinked QEMU cache directory: {path}")
    if not path.exists():
        path.mkdir(parents=True)


def existing_directory(path):
    if path.is_symlink() or not path.is_dir():
        raise SystemExit(f"missing or symlinked QEMU cache directory: {path}")


def required_regular(path):
    if path.is_symlink() or not path.is_file():
        raise SystemExit(f"missing, foreign, or symlinked QEMU cache file: {path}")


def load_json(path):
    required_regular(path)
    return json.loads(path.read_text())


def atomic_json(path, value):
    if path.is_symlink() or (path.exists() and not path.is_file()):
        raise SystemExit(f"foreign QEMU cache metadata: {path}")
    temporary = path.with_name(path.name + "." + secrets.token_hex(8) + ".tmp")
    with temporary.open("x", encoding="utf-8") as output:
        json.dump(value, output, ensure_ascii=False, sort_keys=True, indent=2)
        output.write("\n")
    temporary.replace(path)


def tool_information():
    # QEMU's configure creates pyvenv/bin/meson; there need not be a global
    # meson executable.  Its actual version and bytes join the post-build key.
    tools = ("cc", "c++", "ninja", "pkg-config", "python3")
    result = {}
    for tool in tools:
        path = shutil.which(tool)
        if not path:
            raise SystemExit(f"QEMU build tool missing: {tool}")
        output = subprocess.run([tool, "--version"], check=True,
                                capture_output=True, text=True)
        resolved = Path(path).resolve()
        result[tool] = {"path": str(resolved),
                        "sha256": digest(resolved),
                        "version": output.stdout.splitlines()[0]}
    for role, default in (("CC", "cc"), ("CXX", "c++")):
        chosen = shlex.split(os.environ.get(role, default))
        if not chosen:
            raise SystemExit(f"empty QEMU {role} compiler command")
        executable = shutil.which(chosen[0])
        if not executable:
            raise SystemExit(f"QEMU {role} compiler missing: {chosen[0]}")
        resolved = Path(executable).resolve()
        output = subprocess.run([str(resolved), *chosen[1:], "--version"],
                                check=True, capture_output=True, text=True)
        result["compiler_" + role] = {
            "command": chosen, "path": str(resolved),
            "sha256": digest(resolved),
            "version": output.stdout.splitlines()[0]}
    listing = subprocess.run(["pkg-config", "--list-all"], check=True,
                             capture_output=True, text=True)
    packages = sorted({line.split()[0] for line in listing.stdout.splitlines()
                       if line.split()})
    versions = {}
    for name in packages:
        found = subprocess.run(["pkg-config", "--modversion", name],
                               capture_output=True, text=True)
        if found.returncode == 0:
            versions[name] = found.stdout.strip()
    result["pkg_config_packages"] = versions
    result["python"] = sys.version
    result["meson_requirement_sha256"] = digest(QEMU_SOURCE / "pythondeps.toml")
    result["flags_environment"] = {name: os.environ.get(name, "")
                                   for name in ENV_FLAGS}
    return result


def recipe(stage, profile, inputs):
    modules = stage["device_modules"]
    headers = stage["device_headers"]
    shared_headers = stage.get("shared_headers", [])
    files = modules + headers + shared_headers
    names = [Path(item).name for item in files]
    if len(names) != len(set(names)):
        raise SystemExit("duplicate QEMU device basename")
    meson = ("system_ss.add(when: 'CONFIG_GPGPU', if_true: files(" +
             ", ".join(repr(Path(item).name) for item in modules) + "))\n"
             if modules else "# Unit 00 has no GPGPU PCI device.\n")
    sources = {name: value for name, value in inputs.items()
               if name.startswith("tgpgpuos/")}
    for name in ("shared/gpgpu_abi.h", "shared/gpgpu_trace.h",
                 "shared/riscv_iommu_abi.h"):
        sources[name] = inputs[name]
    for item in files:
        name = (f"examples/tutorial/{item}" if item in shared_headers else
                f"examples/tutorial/{profile}/{item}")
        sources[name] = inputs[name]
    validate_qemu_capability_sources(sources)
    config = qemu_configure(stage)
    _, version_before, version_after = version_overlay()
    if version_before != inputs["tgpgpuos/meson.build"]:
        raise SystemExit("QEMU version overlay input changed during build")
    value = {"owner": OWNER, "sources": sources, "modules": modules,
             "headers": headers, "shared_headers": shared_headers,
             "meson": meson, "device_level": stage["device_level"],
             "capability_flags": qemu_capability_flags(stage),
             "iommu": int(stage["id"]) >= 4,
             "version_original_sha256": version_before,
             "version_overlay_sha256": version_after,
             "configure": config, "recipe_sha256": digest(HERE / "qemu_build.py"),
             "host": tool_information()}
    return value, key_of(value)


def cache_lock():
    if (not CACHE.is_absolute() or ".." in CACHE.parts or
            CACHE == Path(CACHE.anchor)):
        raise SystemExit("RVOSGPGPU_QEMU_CACHE_ROOT must be an absolute cache directory")
    ancestor = Path(CACHE.anchor)
    for component in CACHE.parts[1:-1]:
        ancestor /= component
        existing_directory(ancestor)
    if CACHE.exists() or CACHE.is_symlink():
        required_directory(CACHE)
        if load_json(CACHE / "owner.json") != {"owner": OWNER}:
            raise SystemExit(f"foreign QEMU cache root: {CACHE}")
    else:
        required_directory(CACHE)
        atomic_json(CACHE / "owner.json", {"owner": OWNER})
    required_directory(CACHE / "artifacts")
    required_directory(CACHE / "index")
    if {path.name for path in CACHE.iterdir()} - {
            "owner.json", "artifacts", "index", "cache.lock"}:
        raise SystemExit(f"unknown QEMU cache root entry: {CACHE}")
    path = CACHE / "cache.lock"
    flags = os.O_CREAT | os.O_RDWR | getattr(os, "O_NOFOLLOW", 0)
    fd = os.open(path, flags, 0o600)
    if not stat.S_ISREG(os.fstat(fd).st_mode):
        os.close(fd)
        raise SystemExit(f"foreign QEMU cache lock: {path}")
    fcntl.flock(fd, fcntl.LOCK_EX)
    return fd


def expected_device_map(stage, profile, inputs):
    expected = {}
    shared_headers = stage.get("shared_headers", [])
    for item in stage["device_modules"] + stage["device_headers"] + shared_headers:
        source = (f"examples/tutorial/{item}" if item in shared_headers else
                  f"examples/tutorial/{profile}/{item}")
        expected[Path(item).name] = inputs[source]
    return expected


def safe_regular(path, root):
    """Reject a symlink in any copied-source component, not just the leaf."""
    if not path.is_relative_to(root):
        raise SystemExit(f"QEMU input escapes its copied source root: {path}")
    cursor = path.parent
    while cursor != root:
        existing_directory(cursor)
        cursor = cursor.parent
    existing_directory(root)
    required_regular(path)


def validate_source_copy(artifact, stage, profile, inputs, meson_text,
                         version_overlay_sha256):
    source = artifact / "qemu-source"
    shared = artifact / "shared"
    existing_directory(source)
    existing_directory(shared)
    for name, expected in inputs.items():
        if name.startswith("tgpgpuos/"):
            relative = name.removeprefix("tgpgpuos/")
            if relative in ("hw/gpgpu/meson.build", "meson.build"):
                continue
            target = source / relative
            safe_regular(target, source)
            if digest(target) != expected:
                raise SystemExit(f"modified QEMU source copy: {target}")
    for name in ("gpgpu_abi.h", "gpgpu_trace.h", "riscv_iommu_abi.h"):
        target = shared / name
        safe_regular(target, shared)
        if digest(target) != inputs[f"shared/{name}"]:
            raise SystemExit(f"modified QEMU shared header: {target}")
    target = source / "hw/gpgpu/meson.build"
    safe_regular(target, source)
    if target.read_text() != meson_text:
        raise SystemExit(f"modified QEMU Meson overlay: {target}")
    target = source / "meson.build"
    safe_regular(target, source)
    if digest(target) != version_overlay_sha256:
        raise SystemExit(f"modified QEMU version-target overlay: {target}")
    selected = expected_device_map(stage, profile, inputs)
    existing_directory(source / "hw")
    existing_directory(source / "hw/gpgpu")
    original = {Path(name).name for name in inputs
                if name.startswith("tgpgpuos/hw/gpgpu/")}
    found = {path.name for path in (source / "hw/gpgpu").iterdir()}
    if found != original | set(selected):
        raise SystemExit("unknown or missing QEMU device-source file")
    for name, expected in selected.items():
        target = source / "hw/gpgpu" / name
        safe_regular(target, source)
        if digest(target) != expected:
            raise SystemExit(f"modified selected QEMU device source: {target}")


def make_source_copy(artifact, stage, profile, inputs, meson_text,
                     version_overlay_sha256):
    source = artifact / "qemu-source"
    shutil.copytree(QEMU_SOURCE, source,
                    ignore=shutil.ignore_patterns("build", ".git", "__pycache__", ".venv"))
    selected = expected_device_map(stage, profile, inputs)
    for item in stage["device_modules"] + stage["device_headers"] + stage.get("shared_headers", []):
        name = Path(item).name
        target = source / "hw/gpgpu" / name
        if target.exists() or target.is_symlink():
            raise SystemExit(f"selected device source conflicts with QEMU input: {target}")
        origin = (HERE / item if item in stage.get("shared_headers", []) else
                  HERE / profile / item)
        shutil.copyfile(origin, target)
    (source / "hw/gpgpu/meson.build").write_text(meson_text)
    transformed, before, after = version_overlay()
    if (before != inputs["tgpgpuos/meson.build"] or
            after != version_overlay_sha256):
        raise SystemExit("QEMU version overlay changed during source copy")
    (source / "meson.build").write_text(transformed)
    shared = artifact / "shared"
    shared.mkdir()
    for name in ("gpgpu_abi.h", "gpgpu_trace.h", "riscv_iommu_abi.h"):
        shutil.copyfile(ROOT / "shared" / name, shared / name)
    validate_source_copy(artifact, stage, profile, inputs, meson_text,
                         version_overlay_sha256)


def compiled_sources(artifact, stage):
    source = artifact / "qemu-source"
    built = artifact / "qemu-build"
    database = built / "compile_commands.json"
    required_regular(database)
    expected = {"hw/gpgpu/" + Path(item).name
                for item in stage["device_modules"]}
    observed = set()
    records = []
    for record in json.loads(database.read_text()):
        arguments = record.get("arguments") or shlex.split(record["command"])
        named = Path(record["file"])
        if not named.is_absolute():
            named = Path(record["directory"]) / named
        lexical = Path(os.path.abspath(named))
        if lexical.is_symlink():
            raise SystemExit(f"missing or symlinked QEMU compile input: {lexical}")
        if not lexical.is_file():
            # Meson exports entries for other unbuilt targets.  Only their
            # generated files beneath this build tree may be absent.
            if lexical.is_relative_to(built) and "gpgpu" not in lexical.parts:
                continue
            raise SystemExit(f"missing QEMU compile input: {lexical}")
        path = lexical.resolve()
        relative = str(path.relative_to(source)) if path.is_relative_to(source) else str(path)
        named_relative = (str(lexical.relative_to(source))
                          if lexical.is_relative_to(source) else str(lexical))
        if ("gpgpu" in lexical.parts or "gpgpu" in path.parts) and (
                named_relative != relative or relative not in expected):
            raise SystemExit(f"foreign or redirected QEMU GPU compile input: {lexical}")
        if relative in expected:
            if relative in observed:
                raise SystemExit(f"duplicate QEMU device compile record: {relative}")
            safe_regular(path, source)
            observed.add(relative)
            observed_flags = [argument for argument in arguments
                              if argument.startswith("-DTU_")]
            if sorted(observed_flags) != sorted(qemu_compiler_flags(stage)):
                raise SystemExit("QEMU device compile record lacks capabilities")
        if relative.startswith("hw/gpgpu/") and relative not in expected:
            raise SystemExit(f"production GPU device compiled: {relative}")
        records.append({"source": relative, "sha256": digest(path),
                        "command": arguments})
    if observed != expected:
        raise SystemExit("QEMU device compile source-set mismatch")
    return records


def declared_generated_link(target, artifact, inputs, recipe_value):
    """Recognize only the two Ninja-observed links made by QEMU configure."""
    built = artifact / "qemu-build"
    source = artifact / "qemu-source"
    asm_link = built / "linux-headers/asm"
    if target.is_relative_to(asm_link) and asm_link.is_symlink():
        existing_directory(built)
        existing_directory(built / "linux-headers")
        expected_root = source / "linux-headers/asm-x86"
        link_text = os.readlink(asm_link)
        if link_text != str(expected_root) or not expected_root.is_dir():
            raise SystemExit(f"foreign QEMU generated asm link: {asm_link}")
        resolved = target.resolve(strict=True)
        if not resolved.is_relative_to(expected_root):
            raise SystemExit(f"QEMU generated asm link escapes copied source: {target}")
        safe_regular(resolved, source)
        source_name = f"tgpgpuos/{resolved.relative_to(source)}"
        expected = inputs.get(source_name)
        if not expected or digest(resolved) != expected:
            raise SystemExit(f"QEMU generated asm target differs from source input: {target}")
        return "internal", {"link": str(asm_link), "link_text": link_text,
                            "resolved": str(resolved), "sha256": expected}
    python_link = built / "pyvenv/bin/python3"
    if target == python_link and python_link.is_symlink():
        existing_directory(built)
        existing_directory(built / "pyvenv")
        existing_directory(built / "pyvenv/bin")
        link_text = os.readlink(python_link)
        resolved = python_link.resolve(strict=True)
        expected = recipe_value["host"]["python3"]
        if (str(resolved) != expected["path"] or
                digest(resolved) != expected["sha256"]):
            raise SystemExit(f"foreign QEMU virtualenv Python link: {python_link}")
        return "external", {"link": str(python_link), "link_text": link_text,
                            "resolved": str(resolved),
                            "sha256": expected["sha256"]}
    return None


def dependency_inputs(artifact, inputs, recipe_value):
    built = artifact / "qemu-build"
    source = artifact / "qemu-source"
    external = {}
    internal = {}
    for args in (("ninja", "-C", str(built), "-t", "deps"),
                 ("ninja", "-C", str(built), "-t", "inputs", "qemu-system-riscv64")):
        result = subprocess.run(args, check=True, capture_output=True, text=True)
        for line in result.stdout.splitlines():
            if args[-1] == "deps":
                if not line.startswith("    "):
                    continue
                name = line.strip()
            else:
                name = line.strip()
            if not name:
                continue
            target = Path(name)
            if not target.is_absolute():
                target = built / target
            target = Path(os.path.abspath(target))
            if target.is_relative_to(source):
                safe_regular(target, source)
                continue
            if target.is_relative_to(built):
                declared = declared_generated_link(target, artifact, inputs,
                                                   recipe_value)
                if declared is not None:
                    kind, detail = declared
                    output = internal if kind == "internal" else external
                    output[str(target.relative_to(built))] = detail
                    continue
                safe_regular(target, built)
                internal[str(target.relative_to(built))] = digest(target)
                continue
            if target.is_relative_to(artifact):
                if target.is_relative_to(artifact / "shared"):
                    safe_regular(target, artifact / "shared")
                    continue  # The copied shared headers are source-hashed.
                raise SystemExit(f"untracked QEMU artifact input: {target}")
            if not target.is_file():
                raise SystemExit(f"untracked or missing external QEMU input: {target}")
            external[str(target)] = {
                "resolved": str(target.resolve()), "sha256": digest(target)}
    external.update(actual_compilers(artifact))
    if not external or not internal:
        raise SystemExit("QEMU Ninja reported no external build dependencies")
    return dict(sorted(internal.items())), dict(sorted(external.items()))


def actual_compilers(artifact):
    built = artifact / "qemu-build"
    manifest = built / "meson-info/intro-compilers.json"
    safe_regular(manifest, built)
    declared = json.loads(manifest.read_text())
    result = {}
    for machine, languages in declared.items():
        for language, info in languages.items():
            for kind in ("exelist", "linker_exelist"):
                words = info.get(kind)
                if not isinstance(words, list) or not words or not isinstance(words[0], str):
                    raise SystemExit(f"invalid Meson compiler command: {machine}/{language}/{kind}")
                if Path(words[0]).name in {"ccache", "sccache", "distcc", "env"}:
                    raise SystemExit("compiler wrappers are outside the attested QEMU cache")
                found = shutil.which(words[0])
                if not found:
                    raise SystemExit(f"Meson compiler missing: {words[0]}")
                resolved = Path(found).resolve()
                result[f"@compiler:{machine}:{language}:{kind}"] = {
                    "command": words, "resolved": str(resolved),
                    "sha256": digest(resolved),
                    "meson_version": info.get("version", "")}
    if not result:
        raise SystemExit("Meson reported no actual QEMU compilers")
    return result


def generated_metadata(artifact):
    built = artifact / "qemu-build"
    meson = built / "pyvenv/bin/meson"
    paths = set(built.rglob("*.ninja"))
    paths |= {built / "meson-private/coredata.dat",
              built / "meson-private/cmd_line.txt",
              built / "meson-private/build.dat",
              built / "meson-info/intro-buildoptions.json",
              built / "meson-info/intro-compilers.json", meson}
    metadata = {}
    for path in sorted(paths):
        safe_regular(path, built)
        metadata[str(path.relative_to(built))] = digest(path)
    return metadata


def meson_version(artifact):
    built = artifact / "qemu-build"
    meson = built / "pyvenv/bin/meson"
    safe_regular(meson, built)
    output = subprocess.run([str(meson), "--version"], check=True,
                            capture_output=True, text=True)
    return output.stdout.strip()


def read_index(path, base_key):
    if not path.exists() and not path.is_symlink():
        return {"owner": OWNER, "base_key": base_key, "candidates": []}
    value = load_json(path)
    if (set(value) != {"owner", "base_key", "candidates"} or
            value["owner"] != OWNER or value["base_key"] != base_key or
            not isinstance(value["candidates"], list) or
            len(value["candidates"]) > MAX_CANDIDATES):
        raise SystemExit(f"foreign QEMU cache index: {path}")
    seen = set()
    for candidate in value["candidates"]:
        if (not isinstance(candidate, dict) or
                set(candidate) != {"artifact_id", "final_key"} or
                not isinstance(candidate["artifact_id"], str) or
                not isinstance(candidate["final_key"], str) or
                not re.fullmatch(r"[0-9a-f]{24}", candidate["artifact_id"]) or
                not re.fullmatch(r"[0-9a-f]{64}", candidate["final_key"]) or
                candidate["artifact_id"] in seen):
            raise SystemExit(f"invalid QEMU cache index candidate: {path}")
        seen.add(candidate["artifact_id"])
    return value


def verify_artifact(artifact, stage, profile, inputs, recipe_value,
                    base_key, candidate):
    if artifact.is_symlink() or not artifact.is_dir():
        raise SystemExit(f"missing or symlinked QEMU artifact: {artifact}")
    if {path.name for path in artifact.iterdir()} != {
            "owner.json", "complete.json", "qemu-source", "qemu-build",
            "shared"}:
        raise SystemExit(f"unknown or incomplete QEMU artifact: {artifact}")
    existing_directory(artifact / "qemu-build")
    owner = load_json(artifact / "owner.json")
    complete = load_json(artifact / "complete.json")
    if (set(complete) != {"owner", "artifact_id", "base_key", "final_key",
                          "recipe", "external_inputs", "binary_sha256",
                          "internal_inputs", "generated_metadata",
                          "meson_version", "compile_records_key"} or
            not isinstance(complete["external_inputs"], dict) or
            not isinstance(complete["internal_inputs"], dict) or
            not isinstance(complete["generated_metadata"], dict) or
            owner != {"owner": OWNER, "artifact_id": artifact.name,
                  "base_key": base_key} or
            complete.get("owner") != OWNER or
            complete.get("artifact_id") != artifact.name or
            complete.get("base_key") != base_key or
            complete.get("final_key") != candidate["final_key"] or
            complete.get("recipe") != recipe_value):
        raise SystemExit(f"foreign or incomplete QEMU artifact: {artifact}")
    expected_key = key_of({"base_key": base_key,
                           "external_inputs": complete.get("external_inputs")})
    if expected_key != complete["final_key"]:
        raise SystemExit(f"invalid QEMU artifact content key: {artifact}")
    validate_source_copy(artifact, stage, profile, inputs,
                         recipe_value["meson"],
                         recipe_value["version_overlay_sha256"])
    binary = artifact / "qemu-build/qemu-system-riscv64"
    required_regular(binary)
    if digest(binary) != complete.get("binary_sha256"):
        raise SystemExit(f"modified cached QEMU binary: {binary}")
    records = compiled_sources(artifact, stage)
    if key_of(records) != complete.get("compile_records_key"):
        raise SystemExit(f"modified cached QEMU compile database: {artifact}")
    if generated_metadata(artifact) != complete["generated_metadata"]:
        raise SystemExit(f"modified cached QEMU build metadata: {artifact}")
    internal, external = dependency_inputs(artifact, inputs, recipe_value)
    if internal != complete["internal_inputs"]:
        raise SystemExit(f"modified cached QEMU generated input: {artifact}")
    if external != complete["external_inputs"]:
        return None
    if meson_version(artifact) != complete["meson_version"]:
        raise SystemExit(f"modified cached QEMU Meson launcher: {artifact}")
    dry_env = dict(os.environ, LC_ALL="C")
    dry = subprocess.run(["ninja", "-n", "qemu-system-riscv64"],
                         cwd=artifact / "qemu-build", env=dry_env,
                         check=True, capture_output=True, text=True)
    if dry.stdout.strip() != "ninja: no work to do.":
        return None
    return records


def build_qemu(stage, profile, work, inputs, jobs):
    recipe_value, base_key = recipe(stage, profile, inputs)
    lock = cache_lock()
    try:
        index_path = CACHE / "index" / f"{base_key}.json"
        index = read_index(index_path, base_key)
        for candidate in index["candidates"]:
            artifact = CACHE / "artifacts" / candidate["artifact_id"]
            records = verify_artifact(artifact, stage, profile, inputs,
                                      recipe_value, base_key, candidate)
            if records is None:
                continue  # Host dependency drift; do not modify this artifact.
            built = artifact / "qemu-build"
            command("ninja", "-C", built, "-j", jobs, "qemu-system-riscv64")
            complete = load_json(artifact / "complete.json")
            binary = built / "qemu-system-riscv64"
            internal, external = dependency_inputs(artifact, inputs,
                                                   recipe_value)
            if (digest(binary) != complete["binary_sha256"] or
                    generated_metadata(artifact) != complete["generated_metadata"] or
                    internal != complete["internal_inputs"] or
                    external != complete["external_inputs"] or
                    key_of(compiled_sources(artifact, stage)) !=
                    complete["compile_records_key"]):
                raise SystemExit("cached QEMU changed during Ninja dependency check")
            (work / "qemu-compiled-sources.json").write_text(
                json.dumps(records, ensure_ascii=False, indent=2) + "\n")
            (work / "qemu-cache-provenance.json").write_text(json.dumps({
                "owner": OWNER, "reused": True, "artifact_id": artifact.name,
                "base_key": base_key, "final_key": complete["final_key"],
                "binary": str(binary), "binary_sha256": digest(binary),
                "version_overlay_original_sha256": recipe_value["version_original_sha256"],
                "version_overlay_modified_sha256": recipe_value["version_overlay_sha256"],
                "scope": "repository and Ninja-observed host inputs, not a complete host-tool closure"
            }, ensure_ascii=False, indent=2) + "\n")
            print(f"TU QEMU CACHE HIT key={complete['final_key']} artifact={artifact.name}")
            return binary

        if len(index["candidates"]) >= MAX_CANDIDATES:
            raise SystemExit("QEMU cache candidate limit reached; no automatic eviction")
        artifact_id = secrets.token_hex(12)
        artifact = CACHE / "artifacts" / artifact_id
        artifact.mkdir()
        atomic_json(artifact / "owner.json", {"owner": OWNER,
                    "artifact_id": artifact_id, "base_key": base_key})
        make_source_copy(artifact, stage, profile, inputs,
                         recipe_value["meson"],
                         recipe_value["version_overlay_sha256"])
        built = artifact / "qemu-build"
        built.mkdir()
        source = artifact / "qemu-source"
        command(source / "configure", *recipe_value["configure"], cwd=built)
        command("ninja", "-C", built, "-j", jobs, "qemu-system-riscv64")
        binary = built / "qemu-system-riscv64"
        required_regular(binary)
        records = compiled_sources(artifact, stage)
        internal, external = dependency_inputs(artifact, inputs, recipe_value)
        metadata = generated_metadata(artifact)
        meson = meson_version(artifact)
        final_key = key_of({"base_key": base_key, "external_inputs": external})
        complete = {"owner": OWNER, "artifact_id": artifact_id,
                    "base_key": base_key, "final_key": final_key,
                    "recipe": recipe_value, "external_inputs": external,
                    "internal_inputs": internal,
                    "generated_metadata": metadata,
                    "meson_version": meson,
                    "binary_sha256": digest(binary),
                    "compile_records_key": key_of(records)}
        atomic_json(artifact / "complete.json", complete)
        index["candidates"].append({"artifact_id": artifact_id,
                                    "final_key": final_key})
        atomic_json(index_path, index)
        (work / "qemu-compiled-sources.json").write_text(
            json.dumps(records, ensure_ascii=False, indent=2) + "\n")
        (work / "qemu-cache-provenance.json").write_text(json.dumps({
            "owner": OWNER, "reused": False, "artifact_id": artifact_id,
            "base_key": base_key, "final_key": final_key,
            "binary": str(binary), "binary_sha256": digest(binary),
            "version_overlay_original_sha256": recipe_value["version_original_sha256"],
            "version_overlay_modified_sha256": recipe_value["version_overlay_sha256"],
            "scope": "repository and Ninja-observed host inputs, not a complete host-tool closure"
        }, ensure_ascii=False, indent=2) + "\n")
        print(f"TU QEMU CACHE BUILD key={final_key} artifact={artifact_id}")
        return binary
    finally:
        fcntl.flock(lock, fcntl.LOCK_UN)
        os.close(lock)
