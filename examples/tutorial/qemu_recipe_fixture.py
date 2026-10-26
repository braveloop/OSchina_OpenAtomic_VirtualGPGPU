#!/usr/bin/env python3
"""Exercise the reviewed QEMU capability projection without building QEMU."""

import copy
import json
import os
from pathlib import Path
import tempfile
from unittest import mock

import build
import qemu_build
from curriculum_contract import capability_flags


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def reject(name, action, expected):
    try:
        action()
    except SystemExit as error:
        if expected not in str(error):
            raise AssertionError(f"{name} rejected for unrelated reason: {error}") from error
        print(f"TU QEMU RECIPE NEGATIVE PASS {name}")
        return
    raise AssertionError(f"QEMU recipe accepted {name}")


def fixture():
    table, stages = build.stage_table()
    source = build.input_manifest(stages["17"], "reference", table)

    def inputs_for(stage, profile="reference"):
        # The QEMU tree and root shared headers are real, hashed inputs from
        # input_manifest; add the selected profile sources for this stage.
        inputs = dict(source)
        for item in (stage["device_modules"] + stage["device_headers"] +
                     stage.get("shared_headers", [])):
            name = (f"examples/tutorial/{item}" if item in
                    stage.get("shared_headers", []) else
                    f"examples/tutorial/{profile}/{item}")
            inputs[name] = build.digest(build.ROOT / name)
        return inputs

    def identity(stage, profile="reference", inputs=None):
        with mock.patch.object(qemu_build, "tool_information",
                               return_value={"fixture_host": "stable"}):
            return qemu_build.recipe(stage, profile,
                                     inputs if inputs is not None else
                                     inputs_for(stage, profile))

    check(build.qemu_configure is qemu_build.qemu_configure,
          "build provenance is not using the QEMU configure helper")
    full = capability_flags(stages["37"])
    projected = qemu_build.qemu_capability_flags(stages["37"])
    check(projected == [f"-DTU_HAS_UNIT_{unit}=1" for unit in ("19", "22", "36")],
          "reviewed QEMU capability order changed")
    check(all(flag in full for flag in projected) and
          "-DTU_HAS_U17_INTEGRATION=1" in full and
          "-DTU_HAS_U18_INTEGRATION=1" in full and len(full) > len(projected),
          "full kernel capabilities were truncated")
    check(qemu_build.qemu_configure(stages["37"])[-1].endswith(
          " ".join(qemu_build.qemu_compiler_flags(stages["37"]))),
          "QEMU configure and compiler flags diverged")
    print("TU QEMU RECIPE PASS kernel-full device-projected flags")

    for group in (("17", "18"), ("19", "20", "21"),
                  ("22", "23"), ("36", "37")):
        first = stages[group[0]]
        first_inputs = inputs_for(first)
        first_value, first_key = identity(first, inputs=first_inputs)
        for unit in group[1:]:
            later = stages[unit]
            # Hold all QEMU inputs fixed while varying only the full feature
            # prefix and UNIT identity; neither belongs in the device recipe.
            same_inputs = copy.deepcopy(first)
            same_inputs["id"] = unit
            same_inputs["features"] = later["features"]
            value, key = identity(same_inputs, inputs=first_inputs)
            check((value, key) == (first_value, first_key),
                  f"full feature prefix changed QEMU recipe {group[0]}/{unit}")
            actual, actual_key = identity(later)
            if (actual["sources"] == first_value["sources"] and
                    actual["modules"] == first_value["modules"] and
                    actual["headers"] == first_value["headers"] and
                    actual["shared_headers"] == first_value["shared_headers"] and
                    actual["device_level"] == first_value["device_level"] and
                    actual["configure"] == first_value["configure"]):
                check(actual_key == first_key,
                      f"compatible real QEMU sources diverged {group[0]}/{unit}")
        print(f"TU QEMU RECIPE PASS compatible-{'-'.join(group)}")

    early = stages["23"]
    tlb = copy.deepcopy(early)
    tlb["id"] = "24"
    tlb["features"] = stages["24"]["features"]
    tlb["device_level"] = stages["24"]["device_level"]
    check(early["device_level"] == 14 and tlb["device_level"] == 15,
          "U24 is not the first TLB device level")
    early_inputs = inputs_for(early)
    check(identity(early, inputs=early_inputs)[1] !=
          identity(tlb, inputs=early_inputs)[1],
          "U22/U23 and U24 shared a QEMU recipe across the TLB boundary")
    print("TU QEMU RECIPE PASS early-MMU14-to-TLB24 boundary")

    stage = stages["37"]
    baseline_inputs = inputs_for(stage)
    _, baseline_key = identity(stage, inputs=baseline_inputs)
    for unit in ("19", "22", "36"):
        changed = copy.deepcopy(stage)
        changed["features"].remove(unit)
        check(identity(changed, inputs=baseline_inputs)[1] != baseline_key,
              f"device capability U{unit} did not change QEMU identity")
    changed = copy.deepcopy(stage)
    changed["device_level"] += 1
    check(identity(changed, inputs=baseline_inputs)[1] != baseline_key,
          "TU_STAGE did not change QEMU identity")
    changed = copy.deepcopy(stage)
    changed["id"] = "03"
    check(identity(changed, inputs=baseline_inputs)[1] != baseline_key,
          "TU_IOMMU did not change QEMU identity")
    changed_inputs = dict(baseline_inputs)
    selected = "examples/tutorial/reference/device/tu_device.c"
    changed_inputs[selected] = "0" * 64
    check(identity(stage, inputs=changed_inputs)[1] != baseline_key,
          "selected source hash did not change QEMU identity")
    check(identity(stage, "development")[1] != baseline_key,
          "profile-selected device source did not change QEMU identity")
    with mock.patch.object(qemu_build, "tool_information",
                           return_value={"fixture_host": "changed"}):
        check(qemu_build.recipe(stage, "reference", baseline_inputs)[1] !=
              baseline_key, "host input did not change QEMU identity")
    with mock.patch.dict(os.environ, {"TU_TRACE": "0"}):
        trace_off = identity(stages["47"])[1]
    with mock.patch.dict(os.environ, {"TU_TRACE": "1"}):
        trace_on = identity(stages["47"])[1]
    check(trace_off != trace_on, "U47 trace mode did not change QEMU identity")
    print("TU QEMU RECIPE PASS capability-stage-iommu-trace-source-profile-host keys")

    with tempfile.TemporaryDirectory(prefix="qemu-recipe-fixture-") as temporary:
        root = Path(temporary)
        injected = (
            ("QEMU-source", "tgpgpuos/hw/gpgpu/gpgpu.c", "TU_HAS_UNIT_20"),
            ("root-shared", "shared/gpgpu_abi.h", "TU_HAS_U17_INTEGRATION"),
            ("device-source", "examples/tutorial/reference/device/tu_device.c",
             "TU_HAS_UNIT_20"),
            ("selected-support", "examples/tutorial/support/tu_device_abi.h",
             "TU_HAS_U17_INTEGRATION"),
        )
        for name, relative, token in injected:
            path = root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f"#if {token}\n#endif\n")
            reject(name, lambda rel=relative: qemu_build.validate_qemu_capability_sources(
                {rel: "fixture"}, root=root), "unreviewed QEMU capability")
        locked = root / "tgpgpuos/hw/gpgpu/gpgpu.c"
        locked.write_text("#if TU_HAS_LOCKED_VRAM\n#endif\n")
        reject("nonlocal-locked-vram", lambda: qemu_build.validate_qemu_capability_sources(
            {"tgpgpuos/hw/gpgpu/gpgpu.c": "fixture"}, root=root),
            "nonlocal QEMU locked-VRAM guard")

        artifact = root / "artifact"
        copied = artifact / "qemu-source/hw/gpgpu/tu_device.c"
        copied.parent.mkdir(parents=True)
        copied.write_text("/* fixed QEMU compile fixture */\n")
        built = artifact / "qemu-build"
        built.mkdir()
        compile_record = {"directory": str(built), "file": str(copied),
                          "arguments": ["cc", *qemu_build.qemu_compiler_flags(stage),
                                        "-c", str(copied)]}
        database = built / "compile_commands.json"
        mini_stage = {**stage, "device_modules": ["device/tu_device.c"]}

        def compiled_with(arguments):
            database.write_text(json.dumps([{**compile_record,
                                             "arguments": arguments}]))
            return qemu_build.compiled_sources(artifact, mini_stage)

        check(len(compiled_with(compile_record["arguments"])) == 1,
              "reviewed QEMU compile record was not accepted")
        for name, extra in (("unknown-compile-cap", "-DTU_HAS_UNIT_20=1"),
                            ("external-locked-vram", "-DTU_HAS_LOCKED_VRAM=1"),
                            ("wrong-stage", "-DTU_STAGE=99")):
            reject(name, lambda flag=extra: compiled_with(
                [*compile_record["arguments"], flag]),
                "QEMU device compile record lacks capabilities")
        reject("missing-compile-cap", lambda: compiled_with(
            [argument for argument in compile_record["arguments"]
             if argument != "-DTU_HAS_UNIT_22=1"]),
            "QEMU device compile record lacks capabilities")
        print("TU QEMU RECIPE PASS exact compiled-source flags")

    print("TU QEMU RECIPE FIXTURE PASS all")


if __name__ == "__main__":
    fixture()
