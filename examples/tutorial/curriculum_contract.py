#!/usr/bin/env python3
"""Validate the installed, consecutively numbered tutorial curriculum.

The migration ranges are the sole source of the historical chapter/UNIT map.
Wire ABI values are independent of tutorial program numbers.
"""

import copy
import hashlib
import json
from pathlib import Path
import re
import tempfile
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MANUSCRIPTS = ROOT / "manuscripts"
MIGRATION = HERE / "curriculum_migration.json"
CUMULATIVE_LISTS = ("development_modules", "fixed_headers", "user_modules",
                    "device_modules", "device_headers", "shared_headers",
                    "fixed_tests", "user_tests", "gpu_tests", "gpu_fp_tests",
                    "assertions")
SOURCE_OWNERS = {
    "kernel/iommu.h": "04", "kernel/iommu.c": "04",
    "kernel/fence.h": "26", "kernel/fence.c": "26",
    "kernel/primary.h": "28", "kernel/primary.c": "28",
    "kernel/module.h": "29", "kernel/module.c": "29",
    "kernel/stream.h": "18", "kernel/stream.c": "18",
    "kernel/event.h": "31", "kernel/event.c": "31",
    "kernel/pin.h": "33", "kernel/pin.c": "33",
    "kernel/copy.h": "33", "kernel/copy.c": "33",
    "device/tu_memory.h": "19", "device/tu_memory.c": "19",
    "kernel/pool.h": "17", "kernel/pool.c": "17",
    "kernel/managed.h": "19", "kernel/managed.c": "19",
    "kernel/graph.h": "38", "kernel/graph.c": "38",
    "user/runtime.h": "28", "user/runtime.c": "28",
}
EARLY_REQUIREMENTS = {
    "04": {"development_modules": ("kernel/iommu.c", "kernel/iommu.h")},
    "17": {"development_modules": ("kernel/pool.h", "kernel/pool.c",
                                   "kernel/bo.h", "kernel/bo.c",
                                   "kernel/gpuva.h", "kernel/gpuva.c",
                                   "kernel/gpu_vm.h", "kernel/gpu_vm.c",
                                   "kernel/context.h", "kernel/context.c"),
           "device_modules": ("device/tu_vm.c",),
           "device_headers": ("device/tu_vm.h",)},
    "18": {"development_modules": ("kernel/stream.h", "kernel/stream.c",
                                   "kernel/pool.h", "kernel/pool.c",
                                   "kernel/task.h", "kernel/task.c",
                                   "kernel/ring.c")},
    "19": {"development_modules": ("kernel/managed.h", "kernel/managed.c",
                                   "kernel/gpu_vm.h", "kernel/gpu_vm.c",
                                   "kernel/bo.h", "kernel/bo.c",
                                   "kernel/task.h", "kernel/task.c"),
           "device_modules": ("device/tu_vm.c", "device/tu_memory.c"),
           "device_headers": ("device/tu_vm.h", "device/tu_memory.h")},
}


def capability_flags(stage):
    """The selected chapter prefix, never numeric UNIT comparison, enables C code."""
    features = stage["features"]
    if len(features) != len(set(features)) or any(
            not re.fullmatch(r"\d{2}", unit) for unit in features):
        raise ValueError("invalid enabled feature identities")
    flags = [f"-DTU_HAS_UNIT_{unit}=1" for unit in features]
    for unit in ("17", "18"):
        if f"tests/units/u{unit}.c" in stage["fixed_tests"]:
            flags.append(f"-DTU_HAS_U{unit}_INTEGRATION=1")
    return flags


def migration_map(migration):
    if migration.get("version") != 2 or len(migration.get("moves", [])) != 4:
        raise ValueError("migration requires four reviewed chapter ranges")
    old_to_new = {number: number for number in range(1, 62)}
    moved_old = set()
    moved_new = set()
    for move in migration["moves"]:
        if (set(move) != {"old_first", "new_first", "count", "old_part",
                          "new_part", "title"} or
                any(type(move[key]) is not int for key in
                    ("old_first", "new_first", "count")) or
                not re.fullmatch(r"part-\d{2}-[a-z0-9-]+",
                                 move["old_part"]) or
                not re.fullmatch(r"part-\d{2}-[a-z0-9-]+",
                                 move["new_part"]) or
                not move["title"]):
            raise ValueError("invalid migration range")
        for offset in range(move["count"]):
            old = move["old_first"] + offset
            new = move["new_first"] + offset
            if (old not in range(18, 39) or new not in range(18, 39) or
                    old in moved_old or new in moved_new):
                raise ValueError("duplicate or out-of-range chapter mapping")
            old_to_new[old] = new
            moved_old.add(old)
            moved_new.add(new)
    if moved_old != set(range(18, 39)) or moved_new != moved_old:
        raise ValueError("migration must cover chapters 18..38 exactly once")
    if len(set(old_to_new.values())) != 61:
        raise ValueError("chapter mapping is not bijective")
    return old_to_new


def program_map(migration):
    """Derive the old→new UNIT bijection from the single chapter move map."""
    chapters = migration_map(migration)
    units = {number: number for number in range(61)}
    for old_chapter, new_chapter in chapters.items():
        if old_chapter >= 7:
            units[old_chapter - 1] = new_chapter - 1
    if (set(units) != set(range(61)) or
            set(units.values()) != set(range(61)) or
            any(units[number] != number for number in
                (*range(17), *range(38, 61)))):
        raise ValueError("program identity map is not a 61-UNIT bijection")
    return units


def fixed_root_markers(paths):
    """Serial order must match the fixed roots' actual tu_main dispatch order."""
    markers = []
    for path in paths:
        if path == "tests/units/tu_test_support.c":
            continue
        if re.fullmatch(r"tests/device/stage\d{2}\.c", path):
            continue  # A compiled helper called by a kernel stage test.
        stage = re.fullmatch(r"tests/kernel/stage(\d{2})\.c", path)
        unit = re.fullmatch(r"tests/units/u(\d{2})\.c", path)
        base = re.fullmatch(r"tests/units/u(17_pool|18_free)_base\.c", path)
        if stage:
            markers.append(f"TU STAGE PASS stage={stage[1]}")
        elif unit:
            markers.append(f"TU UNIT PASS unit={unit[1]}")
        elif base:
            markers.append(f"TU BASE PASS unit={base[1][:2]}")
        else:
            raise ValueError(f"unreviewed fixed-test path {path}")
    return markers


def activation_specs(migration, order):
    fields = {"unit", "base_fixed", "base_marker", "integration_fixed",
              "integration_fixed_entry", "integration_fixed_sha256",
              "integration_user", "integration_user_entry",
              "integration_user_sha256", "integration_gpu_blobs",
              "integration_marker",
              "integration_due_unit"}
    specs = migration.get("test_activations", [])
    if (len(specs) != 2 or {item.get("unit") for item in specs} !=
            {"17", "18"}):
        raise ValueError("Pool/Free require two explicit base/integration gates")
    for item in specs:
        unit = item["unit"]
        if (set(item) != fields or
                item["base_fixed"] != f"tests/units/u{unit}_{'pool' if unit == '17' else 'free'}_base.c" or
                item["integration_fixed"] != f"tests/units/u{unit}.c" or
                item["integration_fixed_entry"] != f"tu_test_unit{unit}" or
                item["integration_user"] != f"tests/user/u{unit}.c" or
                item["integration_gpu_blobs"] != ["tests/gpu/stream_add.S"] or
                item["integration_user_entry"] != "main" or
                any(not re.fullmatch(r"[0-9a-f]{64}", item[key])
                    for key in ("integration_fixed_sha256",
                                "integration_user_sha256")) or
                item["base_marker"] != f"TU BASE PASS unit={unit}" or
                item["integration_marker"] != f"TU UNIT PASS unit={unit}" or
                item["integration_due_unit"] != "37" or
                not order.index(unit) < order.index("37")):
            raise ValueError(f"invalid Pool/Free test activation {unit}")
    return {item["unit"]: item for item in specs}


def validate_catalog(candidate, migration, *, check_sources=True):
    """Check the one installed catalog, not an old/new runtime projection."""
    program_map(migration)
    if migration.get("source_activations") != [
            {"from_unit": "30", "to_unit": "18",
             "development_modules": ["kernel/stream.h", "kernel/stream.c"]}]:
        raise ValueError("Stream core source activation is not reviewed")
    if migration.get("early_device_level") != {
            f"{number:02d}": 14 for number in range(17, 24)}:
        raise ValueError("early memory units must use the page-walker device level")
    units = candidate.get("units", [])
    chapters = candidate.get("chapters", [])
    if (len(units) != 61 or len(chapters) != 62 or
            set(unit.get("id") for unit in units) !=
            {f"{number:02d}" for number in range(61)} or
            [chapter.get("id") for chapter in chapters] !=
            [f"{number:02d}" for number in range(62)]):
        raise ValueError("duplicate or missing UNIT/chapter identity")
    by_id = {unit["id"]: unit for unit in units}
    if by_id["24"].get("device_level") != 15:
        raise ValueError("UNIT 24 must first enable TLB device level")
    order = [chapter["unit_id"] for chapter in chapters
             if chapter["unit_id"] is not None]
    if (chapters[0] != {"id": "00", "document": "preparation.md",
                        "unit_id": "00"} or
            len(order) != 61 or len(set(order)) != 61 or
            set(order) != set(by_id) or chapters[6]["unit_id"] is not None or
            any(chapters[chapter]["unit_id"] != f"{chapter:02d}"
                for chapter in range(1, 6)) or
            any(chapters[chapter]["unit_id"] != f"{chapter - 1:02d}"
                for chapter in range(7, 62))):
        raise ValueError("chapter must cover each UNIT once; chapter 06 has no UNIT")
    specs = activation_specs(migration, order)
    if check_sources:
        for path in candidate.get("provided_kernel", []):
            if not (ROOT / path).is_file():
                raise ValueError(f"missing provided kernel source: {path}")
        for spec in specs.values():
            for kind in ("fixed", "user"):
                path = HERE / spec[f"integration_{kind}"]
                if (not path.is_file() or
                        hashlib.sha256(path.read_bytes()).hexdigest() !=
                        spec[f"integration_{kind}_sha256"]):
                    raise ValueError(f"original integration checks changed: {path}")
    part_coverage = []
    for part in candidate.get("parts", []):
        part_coverage.extend(range(int(part["first"]), int(part["last"]) + 1))
    if sorted(part_coverage) != list(range(1, 62)):
        raise ValueError("part ranges must cover chapters 01..61 once")
    documents = set()
    for index, chapter in enumerate(chapters):
        document = chapter["document"]
        if document in documents:
            raise ValueError("duplicate chapter document")
        documents.add(document)
        if index and index != 6:
            part = next(part for part in candidate["parts"]
                        if int(part["first"]) <= index <= int(part["last"]))
            if not document.startswith(f"{part['slug']}/{index:02d}-"):
                raise ValueError(f"chapter {index:02d} has wrong part or number")
        if check_sources and not (MANUSCRIPTS / document).is_file():
            raise ValueError(f"missing manuscript: {document}")
    previous_tests = set()
    previous_users = set()
    previous_markers = set()
    previous_sources = {field: set() for field in CUMULATIVE_LISTS
                        if field not in {"fixed_tests", "user_tests", "gpu_tests",
                                         "gpu_fp_tests", "assertions"}}
    for index, unit_id in enumerate(order):
        unit = by_id[unit_id]
        if unit.get("features") != order[:index + 1]:
            raise ValueError(f"UNIT {unit_id} has wrong enabled feature prefix")
        if unit_id in migration["early_device_level"] and unit.get(
                "device_level") != migration["early_device_level"][unit_id]:
            raise ValueError(f"UNIT {unit_id} enables later device stages")
        for field, previous in previous_sources.items():
            current = unit.get(field, [])
            if len(current) != len(set(current)) or not previous <= set(current):
                raise ValueError(f"UNIT {unit_id} loses or duplicates {field}")
            previous_sources[field] = set(current)
            for path in current:
                owner = SOURCE_OWNERS.get(path)
                if owner is not None and owner not in unit["features"]:
                    raise ValueError(f"UNIT {unit_id} enables future source {path}")
        for field, required in EARLY_REQUIREMENTS.get(unit_id, {}).items():
            if not set(required) <= set(unit.get(field, [])):
                raise ValueError(f"UNIT {unit_id} lacks {field} closure")
        if (unit.get("depends") != ([] if index == 0 else [order[index - 1]]) or
                unit.get("document") not in documents or
                sum(chapter["unit_id"] == unit_id and
                    chapter["document"] == unit["document"]
                    for chapter in chapters) != 1):
            raise ValueError(f"UNIT {unit_id} has wrong dependency/document")
        own_test = (specs[unit_id]["base_fixed"] if unit_id in specs else
                    f"tests/units/u{unit_id}.c" if int(unit_id) >= 7 else
                    f"tests/kernel/stage{unit_id}.c")
        fixed = unit.get("fixed_tests", [])
        users = unit.get("user_tests", [])
        markers = unit.get("assertions", [])
        if own_test not in fixed:
            raise ValueError(f"UNIT {unit_id} omits its own fixed test")
        if fixed_root_markers(fixed) != markers:
            raise ValueError(f"UNIT {unit_id} fixed-test/assertion order differs")
        if (len(fixed) != len(set(fixed)) or
                len(users) != len(set(users)) or
                len(markers) != len(set(markers)) or
                not previous_tests <= set(fixed) or
                not previous_users <= set(users) or
                not previous_markers <= set(markers)):
            raise ValueError(f"UNIT {unit_id} loses or duplicates cumulative tests")
        previous_tests, previous_users, previous_markers = (
            set(fixed), set(users), set(markers))
        for spec in specs.values():
            base_seen = index >= order.index(spec["unit"])
            integration_seen = index >= order.index(spec["integration_due_unit"])
            if ((spec["base_fixed"] in fixed) != base_seen or
                    (spec["base_marker"] in markers) != base_seen or
                    (spec["integration_fixed"] in fixed) != integration_seen or
                    (spec["integration_user"] in users) != integration_seen or
                    (unit.get("user_gpu_blobs", {}).get(
                        spec["integration_user"]) ==
                        spec["integration_gpu_blobs"]) != integration_seen or
                    (spec["integration_marker"] in markers) != integration_seen):
                raise ValueError(f"UNIT {unit_id} has early or missing Pool/Free gate")
        if (not set(unit.get("user_gpu_blobs", {})) <= set(users) or
                any(not set(blobs) <= set(unit.get("gpu_tests", []))
                    for blobs in unit.get("user_gpu_blobs", {}).values())):
            raise ValueError(f"UNIT {unit_id} lacks selected user GPU images")
        if check_sources:
            for path in (fixed + users + unit.get("gpu_tests", []) +
                         unit.get("gpu_fp_tests", []) +
                         unit.get("fixed_headers", []) +
                         unit.get("shared_headers", [])):
                if not (HERE / path).is_file():
                    raise ValueError(f"missing selected test: {path}")
            for path in unit.get("provided_extra", []):
                if not (ROOT / path).is_file():
                    raise ValueError(f"missing provided source: {path}")
            for profile in ("development", "reference"):
                for path in unit.get("development_modules", []) + unit.get(
                        "user_modules", []) + unit.get(
                        "device_modules", []) + unit.get("device_headers", []):
                    if not (HERE / profile / path).is_file():
                        raise ValueError(f"missing {profile} source: {path}")
    return order


def fixture(*, metadata_only=False):
    import build as builder

    source, _ = builder.stage_table()
    migration = json.loads(MIGRATION.read_text())
    order = validate_catalog(source, migration,
                             check_sources=not metadata_only)
    if order != [f"{number:02d}" for number in range(61)]:
        raise AssertionError("unexpected curriculum order")
    print("CURRICULUM FIXTURE PASS installed-catalog")

    for unit_id, roots, helpers in (
            ("01", ["tu_test_stage00", "tu_test_stage01"],
             ["tu_test_device_stage01"]),
            ("02", ["tu_test_stage00", "tu_test_stage01", "tu_test_stage02"],
             ["tu_test_device_stage01", "tu_test_device_stage02"])):
        found = builder.fixed_test_symbols(source["units"][int(unit_id)][
            "fixed_tests"])
        if found != (roots, helpers):
            raise AssertionError(f"wrong main/helper wiring for unit {unit_id}")
        print(f"CURRICULUM FIXTURE PASS wiring-unit{unit_id}")
    for unit in source["units"]:
        roots, _ = builder.fixed_test_symbols(unit["fixed_tests"])
        if len(roots) != len(unit["assertions"]):
            raise AssertionError(f"fixed-test roots/markers differ at {unit['id']}")
    try:
        builder.fixed_test_symbols(["tests/units/not_reviewed.c"])
    except SystemExit:
        pass
    else:
        raise AssertionError("unknown fixed test was accepted")
    print("CURRICULUM FIXTURE PASS wiring-all-units-and-unknown-rejection")

    def negative(name, change, expected_error, *, changed_migration=False):
        raw = json.loads((HERE / "stages.json").read_text())
        altered_migration = copy.deepcopy(migration)
        change(altered_migration if changed_migration else raw)
        with tempfile.TemporaryDirectory(prefix="curriculum-entry-") as temporary:
            trial = Path(temporary)
            (trial / "stages.json").write_text(json.dumps(raw))
            migration_path = trial / "curriculum_migration.json"
            migration_path.write_text(json.dumps(altered_migration))
            with (mock.patch.object(builder, "HERE", trial),
                  mock.patch.object(builder, "MIGRATION", migration_path)):
                try:
                    builder.stage_table()
                except (ValueError, SystemExit) as error:
                    if expected_error not in str(error):
                        raise AssertionError(
                            f"{name} rejected for unrelated reason: {error}") from error
                    print(f"CURRICULUM FIXTURE PASS reject-{name}-at-build-entry")
                    return
        raise AssertionError(f"invalid {name} was accepted by build.stage_table")

    def swap_stage_markers(data):
        markers = data["units"][16]["assertions"]
        fourth = markers.index("TU STAGE PASS stage=04")
        fifth = markers.index("TU STAGE PASS stage=05")
        markers[fourth], markers[fifth] = markers[fifth], markers[fourth]

    def add_early_pool_integration(data):
        unit = data["units"][17]
        unit["fixed_tests"].append("tests/units/u17.c")
        unit["assertions"].append("TU UNIT PASS unit=17")

    def omit_late_pool_integration(data):
        unit = data["units"][37]
        unit["fixed_tests"].remove("tests/units/u17.c")
        unit["assertions"].remove("TU UNIT PASS unit=17")

    negative("duplicate-unit", lambda data: data["units"][31].update(id="30"),
             "unit IDs must be unique")
    negative("missing-dependency", lambda data: data["units"][31].update(depends=[]),
             "wrong dependency/document")
    negative("stage-marker-order", swap_stage_markers,
             "fixed-test/assertion order differs")
    negative("missing-marker", lambda data: data["units"][16][
        "assertions"].remove("TU STAGE PASS stage=05"),
        "fixed-test/assertion order differs")
    negative("duplicate-marker", lambda data: data["units"][16][
        "assertions"].append("TU STAGE PASS stage=05"),
        "fixed-test/assertion order differs")
    negative("early-tlb-level", lambda data: data["units"][22].update(
        device_level=15), "enables later device stages")
    negative("missing-tlb-boundary", lambda data: data["units"][24].update(
        device_level=14), "UNIT 24 must first enable TLB device level")
    negative("missing-test", lambda data: data["units"][17]["fixed_tests"].remove(
        "tests/units/u17_pool_base.c"), "omits its own fixed test")
    negative("missing-free-test", lambda data: data["units"][18]["fixed_tests"].remove(
        "tests/units/u18_free_base.c"), "omits its own fixed test")
    negative("early-integration", add_early_pool_integration,
             "early or missing Pool/Free gate")
    negative("missing-integration", omit_late_pool_integration,
             "early or missing Pool/Free gate")
    negative("missing-user-blob", lambda data: data["units"][37][
        "user_gpu_blobs"].pop("tests/user/u17.c"),
        "early or missing Pool/Free gate")
    negative("missing-free-user-blob", lambda data: data["units"][37][
        "user_gpu_blobs"].pop("tests/user/u18.c"),
        "early or missing Pool/Free gate")
    negative("future-source", lambda data: data["units"][17][
        "development_modules"].append("kernel/module.c"),
        "enables future source")
    negative("missing-source", lambda data: data["units"][17][
        "development_modules"].remove("kernel/pool.c"),
        "lacks development_modules closure")
    negative("missing-iommu-header", lambda data: data["units"][4][
        "development_modules"].remove("kernel/iommu.h"),
        "lacks development_modules closure")
    negative("supplied-feature", lambda data: data["units"][17].update(
        features=["17"]), "features are derived from chapter order")
    negative("bad-mapping", lambda data: data["moves"][0].update(new_first=25),
             "duplicate or out-of-range chapter mapping",
             changed_migration=True)
    print("CURRICULUM FIXTURE PASS all")


if __name__ == "__main__":
    import argparse

    parser = argparse.ArgumentParser()
    parser.add_argument("--metadata-only", action="store_true")
    options = parser.parse_args()
    fixture(metadata_only=options.metadata_only)
