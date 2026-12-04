#!/usr/bin/env python3
"""Audit every manuscript fence against its reviewed source classification.

The checked-in inventory is deliberately fixed.  --record is an editorial
operation: it must be followed by review of new block classifications.
"""

import argparse
from collections import Counter, defaultdict
from hashlib import sha256
import json
from pathlib import Path
import re
import sys
import textwrap

ROOT = Path(__file__).resolve().parents[1]
MANUSCRIPTS = ROOT / "manuscripts"
INVENTORY = Path(__file__).with_name("source_blocks.json")
sys.path.insert(0, str(ROOT / "examples/tutorial"))
from build import stage_table
from chapter_sources import load_chapter_sources
SOURCE_ROOTS = ("examples/tutorial/reference", "examples/tutorial/tests",
                "examples/tutorial/support", "examples/tutorial",
                "scripts", "tgpgpuos/hw/gpgpu", "tgpgpuos/hw/riscv",
                "rscvos/os/arch/riscv/boot", "rscvos/os/arch/riscv/kernel",
                "rscvos/os/init", "rscvos/os/kernel", "rscvos/os/mm",
                "rscvos/os/lib", "rscvos/os/drivers/base",
                "rscvos/os/drivers/device-tree", "rscvos/os/drivers/pci",
                "rscvos/os/drivers/irqchip", "rscvos/os/drivers/iommu",
                "rscvos/os/drivers/firmware", "rscvos/os/drivers/clocksource",
                "rscvos/os/drivers/gpu/rvos", "rscvos/os/include",
                "rscvos/os/scripts", "rscvos/userspace", "shared")
SOURCE_SUFFIXES = {".c", ".h", ".S", ".s", ".py", ".sh", ".ld",
                   ".lds", ".dts", ".json", ".txt"}
HISTORICAL = re.compile(
    r"<!-- tu-source unit=(\d{2}) path=([A-Za-z0-9_./-]+) "
    r"mode=replace part=(\d+)/(\d+) -->"
)
LABEL = re.compile(r"> \*\*示意片段\*\*：(.+)")


def fail(message):
    raise SystemExit("SOURCE AUDIT FAIL " + message)


def digest(value):
    return sha256(value.encode("utf-8")).hexdigest()


def normalize(lines):
    return textwrap.dedent("\n".join(lines).strip("\n")).rstrip()


def blocks(document):
    lines = document.read_text().splitlines()
    opened = None
    ordinal = 0
    for index, line in enumerate(lines):
        if not line.startswith("```"):
            continue
        if opened is None:
            opened = index
            language = line[3:]
            continue
        if line != "```":
            fail(f"invalid closing fence: {document}:{index + 1}")
        ordinal += 1
        marker = next((HISTORICAL.fullmatch(lines[j]) for j in
                       range(max(0, opened - 3), opened)
                       if HISTORICAL.fullmatch(lines[j])), None)
        label = next((LABEL.fullmatch(lines[j]) for j in
                      range(max(0, opened - 3), opened)
                      if LABEL.fullmatch(lines[j])), None)
        yield {"ordinal": ordinal, "line": opened + 1,
               "language": language, "body": lines[opened + 1:index],
               "marker": marker, "label": label,
               "before": lines[max(0, opened - 5):opened],
               "after": lines[index + 1:index + 6]}
        opened = None
    if opened is not None:
        fail(f"unclosed fence: {document}:{opened + 1}")


def source_files():
    paths = {}
    for root in SOURCE_ROOTS:
        for path in (ROOT / root).rglob("*"):
            if (path.is_file() and path.suffix in SOURCE_SUFFIXES and
                    "build" not in path.relative_to(ROOT).parts and
                    "development" not in path.relative_to(ROOT).parts):
                paths[str(path.relative_to(ROOT))] = path
    return {name: path.read_text(errors="replace").splitlines()
            for name, path in sorted(paths.items())}


def exact_locations(body, sources):
    if not body or not any(line.strip() for line in body):
        return []
    first = body[0].strip()
    wanted = normalize(body)
    hits = []
    for name, lines in sources.items():
        for line_number, line in enumerate(lines):
            if (line.strip() == first and line_number + len(body) <= len(lines)
                    and normalize(lines[line_number:line_number + len(body)]) == wanted):
                hits.append((name, line_number + 1))
    return hits


def checked_path(name):
    path = Path(name)
    if (path.is_absolute() or not path.parts or ".." in path.parts or
            str(path) != name or not (ROOT / path).is_file()):
        fail(f"invalid source path: {name}")
    return path


def historical_groups(manifest):
    return {item["id"]: set(item.get("development_modules", []) +
                            item.get("device_modules", []) + item.get("device_headers", []) +
                            item.get("user_modules", []))
            for item in manifest["units"]}


def document_units(manifest):
    return {item["document"]: item["unit_id"] for item in manifest["chapters"]}


def check(inventory, sources, manifest):
    expected = {(item["document"], item["ordinal"]): item
                for item in inventory}
    if len(expected) != len(inventory):
        fail("duplicate block metadata")
    seen = set()
    counts = Counter()
    parts = defaultdict(dict)
    allowed = historical_groups(manifest)
    owners = document_units(manifest)
    for document in sorted(MANUSCRIPTS.rglob("*.md")):
        relative = str(document.relative_to(MANUSCRIPTS))
        for block in blocks(document):
            key = (relative, block["ordinal"])
            item = expected.get(key)
            if item is None:
                fail(f"unclassified block: {relative}:{block['line']}")
            seen.add(key)
            if digest("\n".join(block["body"])) != item.get("sha256"):
                fail(f"changed block: {relative}:{block['line']}")
            kind = item.get("kind")
            counts[kind] += 1
            if kind == "current":
                name = item.get("path", "")
                checked_path(name)
                if name not in sources:
                    fail(f"unindexed current source: {name}")
                line = item.get("source_line")
                if not isinstance(line, int) or line < 1:
                    fail(f"invalid source anchor: {relative}:{block['line']}")
                matches = exact_locations(block["body"], {name: sources[name]})
                if matches != [(name, line)]:
                    fail(f"current mismatch or ambiguous anchor: {relative}:{block['line']} -> {name}:{line}")
                if block["marker"] or block["label"]:
                    fail(f"current block has historical/schematic label: {relative}:{block['line']}")
            elif kind == "historical":
                marker = block["marker"]
                if marker is None:
                    fail(f"historical block lacks local tu-source marker: {relative}:{block['line']}")
                unit, name, part, total = marker.groups()
                if item.get("reason") != (
                        f"U{unit} 章时完整文件的 part {part}/{total}；当前参考树包含后继阶段变更。"):
                    fail(f"historical exclusion reason mismatch: {relative}:{block['line']}")
                if (owners.get(relative) != unit or
                        name not in allowed[unit]):
                    fail(f"historical owner/path mismatch: {relative}:{block['line']}")
                if item.get("path") != name or item.get("part") != int(part) or item.get("total") != int(total):
                    fail(f"historical metadata mismatch: {relative}:{block['line']}")
                if block["language"] not in ("c", "asm", "text") or "..." in "\n".join(block["body"]):
                    fail(f"historical chapter is not a complete source part: {relative}:{block['line']}")
                group = (relative, name)
                if int(part) in parts[group]:
                    fail(f"duplicate historical part: {relative}:{name}:{part}")
                parts[group][int(part)] = int(total)
            elif kind == "schematic":
                reason = item.get("reason", "")
                if len(reason) < 12:
                    fail(f"schematic lacks a specific reason: {relative}:{block['line']}")
                if block["label"] is not None and block["label"].group(1) != reason:
                    fail(f"schematic label differs from reviewed reason: {relative}:{block['line']}")
                if (block["language"] not in ("c", "asm", "python") and
                        not any(x.strip() and not x.startswith("```")
                                for x in block["before"] + block["after"])):
                    fail(f"schematic lacks nearby boundary explanation: {relative}:{block['line']}")
                if block["marker"]:
                    fail(f"schematic uses historical replay marker: {relative}:{block['line']}")
            else:
                fail(f"invalid block classification: {relative}:{block['line']}")
    if seen != set(expected):
        fail("orphan block metadata: " + str(sorted(set(expected) - seen)[:3]))
    for (document, name), values in parts.items():
        totals = set(values.values())
        if len(totals) != 1 or set(values) != set(range(1, next(iter(totals)) + 1)):
            fail(f"incomplete historical chapter source: {document}:{name}")
    print("SOURCE AUDIT PASS current={current} historical={historical} schematic={schematic} blocks={total}".format(
        current=counts["current"], historical=counts["historical"],
        schematic=counts["schematic"], total=sum(counts.values())))


def record(sources):
    data = []
    previous = json.loads(INVENTORY.read_text())
    if previous.get("version") != 1:
        fail("unexpected source inventory version")
    reviewed = {(item["document"], item["ordinal"]): item
                for item in previous["blocks"]}
    if len(reviewed) != len(previous["blocks"]):
        fail("duplicate block metadata")
    for document in sorted(MANUSCRIPTS.rglob("*.md")):
        relative = str(document.relative_to(MANUSCRIPTS))
        lines = document.read_text().splitlines()
        for block in blocks(document):
            key = (relative, block["ordinal"])
            item = {"document": relative, "ordinal": block["ordinal"],
                    "sha256": digest("\n".join(block["body"]))}
            marker = block["marker"]
            if marker:
                unit, name, part, total = marker.groups()
                item.update(kind="historical", path=name,
                            part=int(part), total=int(total),
                            reason=f"U{unit} 章时完整文件的 part {part}/{total}；当前参考树包含后继阶段变更。")
            elif (block["label"] is None and key in reviewed and
                  reviewed[key].get("sha256") == item["sha256"] and
                  reviewed[key].get("kind") == "schematic"):
                item.update(kind="schematic", reason=reviewed[key]["reason"])
            elif block["label"] is not None:
                item.update(kind="schematic", reason=block["label"].group(1))
            elif block["language"] in ("c", "asm", "python"):
                matches = exact_locations(block["body"], sources)
                unique = [(name, line) for name, line in matches
                          if len([hit for hit in matches if hit[0] == name]) == 1]
                if unique:
                    name, line = sorted(unique, key=lambda hit:
                        (not hit[0].startswith("examples/tutorial/reference/"), hit))[0]
                    item.update(kind="current", path=name, source_line=line)
                else:
                    heading = next((x.lstrip("# ") for x in
                                    reversed(lines[:block["line"] - 1])
                                    if x.startswith("## ") or x.startswith("### ")), "机制说明")
                    reason = f"{heading} 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。"
                    item.update(kind="schematic", reason=reason)
            else:
                item.update(kind="schematic", reason=f"{block['language'] or '文本'} 命令、输出或状态示意；不对应可覆盖的源码文件。")
            data.append(item)
    # Recording creates only inventory metadata; manuscript text is never rewritten.
    INVENTORY.write_text(json.dumps({"version": 1, "blocks": data,
                                     "chapter_sources": previous.get(
                                         "chapter_sources", [])},
                                    ensure_ascii=False, indent=2) + "\n")
    print(f"SOURCE INVENTORY RECORDED blocks={len(data)}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--record", action="store_true",
                        help="regenerate inventory metadata only; never edit manuscripts")
    args = parser.parse_args()
    sources = source_files()
    if args.record:
        record(sources)
    inventory = json.loads(INVENTORY.read_text())
    if inventory.get("version") != 1:
        fail("unexpected source inventory version")
    table, _ = stage_table()
    check(inventory["blocks"], sources, table)
    try:
        by_unit, _, _ = load_chapter_sources(ROOT, table)
    except ValueError as error:
        fail(str(error))
    files = sum(item["mode"] != "unchanged" for values in by_unit.values()
                for item in values)
    unchanged = sum(item["mode"] == "unchanged" for values in by_unit.values()
                    for item in values)
    print(f"CHAPTER SOURCE AUDIT PASS files={files} unchanged={unchanged}")


if __name__ == "__main__":
    main()
