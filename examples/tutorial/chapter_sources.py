"""Validate the complete-file teaching sources shared by replay and audit."""

from hashlib import sha256
import json
import os
from pathlib import Path
import re
import stat


MARKER = re.compile(
    r"<!-- tu-source-file unit=(\d{2}) path=([A-Za-z0-9_./-]+) "
    r"source=(examples/tutorial/chapter_sources/u\d{2}/[A-Za-z0-9_./-]+) "
    r"mode=(create|replace) -->"
)
UNCHANGED_MARKER = re.compile(r"<!-- tu-source-unchanged unit=(\d{2}) -->")
HISTORICAL_BLOCK = re.compile(
    r"<!-- tu-source unit=(\d{2}) path=([A-Za-z0-9_./-]+) "
    r"mode=(replace) part=(\d+)/(\d+) -->\n"
    r"```(c|asm|text)\n(.*?)\n```\n<!-- /tu-source -->", re.DOTALL,
)
HASH = re.compile(r"[0-9a-f]{64}")
FIELDS = {"document", "unit", "path", "source", "mode",
          "before_sha256", "sha256"}
SOURCE_PREFIX = "examples/tutorial/chapter_sources"


def hash_bytes(data):
    return sha256(data).hexdigest()


def state_digest(mapping):
    """Hash the canonical path-to-full-file-SHA map of the managed profile."""
    return hash_bytes(json.dumps(mapping, ensure_ascii=False, sort_keys=True,
                                 separators=(",", ":")).encode("utf-8"))


def historical_blocks(content, document, unit, allowed):
    """Preserve the legacy multipart full-source fence format."""
    text = content.decode("utf-8")
    matches = list(HISTORICAL_BLOCK.finditer(text))
    if len(matches) != text.count("<!-- tu-source "):
        raise ValueError(f"malformed or unclosed historical block: {document}")
    grouped = {}
    for match in matches:
        number, name, _, part, total, _, body = match.groups()
        if number != unit or name not in allowed:
            raise ValueError(f"unowned historical block: {document}:{number}:{name}")
        relative_path(name)
        pieces = grouped.setdefault(name, {})
        part, total = int(part), int(total)
        if part < 1 or total < 1 or part > total or part in pieces:
            raise ValueError(f"duplicate or invalid historical part: {name}")
        pieces[part] = (total, body)
    result = []
    for name, pieces in grouped.items():
        totals = {piece[0] for piece in pieces.values()}
        if len(totals) != 1 or set(pieces) != set(range(1, totals.pop() + 1)):
            raise ValueError(f"missing or inconsistent historical part: {name}")
        body = "\n".join(pieces[index][1].rstrip("\n")
                         for index in sorted(pieces)) + "\n"
        if not body.strip() or "..." in body:
            raise ValueError(f"empty or elliptical historical block: {name}")
        result.append((name, body.encode("utf-8")))
    return result


def relative_path(name):
    if not isinstance(name, str) or not re.fullmatch(r"[A-Za-z0-9_./-]+", name):
        raise ValueError(f"invalid chapter-source path: {name}")
    path = Path(name)
    if (path.is_absolute() or not path.parts or str(path) != name or
            any(part in ("", ".", "..") for part in path.parts)):
        raise ValueError(f"invalid chapter-source path: {name}")
    return path


def checked_file(root, name):
    """Read a regular repository file without following a linked path segment."""
    path = relative_path(name)
    current = root
    for part in path.parts:
        current = current / part
        try:
            mode = current.lstat().st_mode
        except FileNotFoundError as error:
            raise ValueError(f"missing chapter-source input: {name}") from error
        if stat.S_ISLNK(mode) or (current != root / path and
                                 not stat.S_ISDIR(mode)):
            raise ValueError(f"linked or non-directory source ancestor: {current}")
    if not stat.S_ISREG(mode):
        raise ValueError(f"chapter-source input is not a regular file: {name}")
    return current.read_bytes()


def load_chapter_sources(root, table):
    """Return frozen bytes and per-UNIT entries after a three-way bijection audit.

    The three parties are the manuscript marker, reviewed inventory entry, and
    actual sidecar file. A later replay rechecks every frozen file before use.
    """
    inventory_name = "website/source_blocks.json"
    inventory_bytes = checked_file(root, inventory_name)
    try:
        inventory = json.loads(inventory_bytes)
    except (ValueError, UnicodeDecodeError) as error:
        raise ValueError("invalid chapter-source inventory JSON") from error
    if not isinstance(inventory, dict) or inventory.get("version") != 1 or not isinstance(
            inventory.get("chapter_sources"), list):
        raise ValueError("chapter-source inventory list is missing")
    owners = {chapter["document"]: chapter["unit_id"]
              for chapter in table["chapters"]}
    units = {unit["id"]: unit for unit in table["units"]}
    if len(owners) != len(table["chapters"]):
        raise ValueError("duplicate chapter document in catalog")
    frozen = {inventory_name: inventory_bytes}
    markers = {}
    unchanged_markers = set()
    historical = {}
    for document, owner in owners.items():
        name = "manuscripts/" + document
        content = checked_file(root, name)
        frozen[name] = content
        try:
            lines = content.decode("utf-8").splitlines()
        except UnicodeDecodeError as error:
            raise ValueError(f"non-UTF-8 chapter document: {document}") from error
        allowed = (set(units[owner]["development_modules"] +
                       units[owner]["device_modules"] +
                       units[owner]["device_headers"] +
                       units[owner].get("user_modules", []))
                   if owner is not None else set())
        historical[owner] = historical_blocks(content, document, owner, allowed)
        for line in lines:
            if "<!-- tu-source-file " in line:
                match = MARKER.fullmatch(line)
                if match is None:
                    raise ValueError(f"malformed chapter-source marker: {document}")
                unit, path, source, mode = match.groups()
                if owner != unit:
                    raise ValueError(f"wrong chapter-source UNIT: {document}:{unit}")
                key = (document, unit, path)
                if key in markers:
                    raise ValueError(f"duplicate chapter-source marker: {key}")
                markers[key] = (source, mode)
            if "<!-- tu-source-unchanged " in line:
                match = UNCHANGED_MARKER.fullmatch(line)
                if match is None or match.group(1) != owner or owner in unchanged_markers:
                    raise ValueError(f"invalid unchanged chapter marker: {document}")
                unchanged_markers.add(owner)
    entries = {}
    unchanged = {}
    by_unit = {unit: [] for unit in units}
    referenced_files = set()
    for item in inventory["chapter_sources"]:
        if not isinstance(item, dict):
            raise ValueError("invalid chapter-source inventory entry")
        if item.get("mode") == "unchanged":
            if set(item) != {"document", "unit", "mode", "state_sha256"}:
                raise ValueError("invalid unchanged chapter-source record")
            document, unit = item["document"], item["unit"]
            state_sha = item["state_sha256"]
            if (not isinstance(document, str) or not isinstance(unit, str) or
                    document not in owners or owners[document] != unit or
                    unit in unchanged or not isinstance(state_sha, str) or
                    HASH.fullmatch(state_sha) is None):
                raise ValueError(f"invalid unchanged chapter owner/hash: {document}")
            unchanged[unit] = dict(item)
            by_unit[unit].append(dict(item))
            continue
        if set(item) != FIELDS:
            raise ValueError("invalid chapter-source inventory entry")
        document, unit, path = item["document"], item["unit"], item["path"]
        source, mode = item["source"], item["mode"]
        if (not isinstance(document, str) or not isinstance(unit, str) or
                document not in owners or owners[document] != unit or
                unit not in units or
                not re.fullmatch(r"\d{2}", unit)):
            raise ValueError(f"wrong chapter-source owner: {document}:{unit}")
        relative_path(path)
        relative_path(source)
        if (source != f"{SOURCE_PREFIX}/u{unit}/{path}" or
                path not in set(units[unit]["development_modules"] +
                                units[unit]["device_modules"] +
                                units[unit]["device_headers"] +
                                units[unit].get("user_modules", []))):
            raise ValueError(f"unapproved chapter-source target: {unit}:{path}")
        key = (document, unit, path)
        if key in entries or path in {name for name, _ in historical[unit]}:
            raise ValueError(f"duplicate or double-written chapter source: {key}")
        if mode not in ("create", "replace") or markers.get(key) != (source, mode):
            raise ValueError(f"chapter-source marker/inventory mismatch: {key}")
        before = item["before_sha256"]
        after = item["sha256"]
        if (not isinstance(after, str) or HASH.fullmatch(after) is None or
                (mode == "create" and before is not None) or
                (mode == "replace" and
                 (not isinstance(before, str) or HASH.fullmatch(before) is None))):
            raise ValueError(f"invalid chapter-source before/after hash: {key}")
        content = checked_file(root, source)
        if not content.strip() or b"..." in content or hash_bytes(content) != after:
            raise ValueError(f"empty, elliptical or changed chapter source: {source}")
        frozen[source] = content
        referenced_files.add(source)
        entries[key] = dict(item)
        by_unit[unit].append(dict(item))
    if set(entries) != set(markers):
        raise ValueError(f"orphan chapter-source marker/inventory entry: "
                         f"{sorted(set(entries) ^ set(markers))[:3]}")
    if set(unchanged) != unchanged_markers:
        raise ValueError(f"orphan unchanged chapter marker/inventory entry: "
                         f"{sorted(set(unchanged) ^ unchanged_markers)}")
    source_root = root / SOURCE_PREFIX
    if source_root.is_symlink():
        raise ValueError(f"linked chapter-source root: {source_root}")
    if source_root.exists():
        for directory, dirs, files in os.walk(source_root, followlinks=False):
            for name in dirs + files:
                path = Path(directory) / name
                if path.is_symlink():
                    raise ValueError(f"linked chapter-source path: {path}")
            for name in files:
                path = Path(directory) / name
                relative = str(path.relative_to(root))
                if relative not in referenced_files:
                    raise ValueError(f"orphan chapter-source file: {relative}")
    state = {}
    expected_states = {}
    gap = None
    for chapter in table["chapters"]:
        unit = chapter["unit_id"]
        if unit is None:
            continue
        changed = historical[unit]
        files = [item for item in by_unit[unit] if item["mode"] != "unchanged"]
        no_change = unchanged.get(unit)
        if not changed and not files and no_change is None:
            gap = gap or unit
            continue
        if gap is not None:
            raise ValueError(f"whole-source chapter {unit} follows source gap {gap}")
        previous = state_digest(state)
        if no_change is not None:
            if changed or files:
                raise ValueError(f"unchanged chapter also writes source: {unit}")
            if no_change["state_sha256"] != previous:
                raise ValueError(f"unchanged chapter state mismatch: {unit}")
        for name, content in changed:
            state[name] = hash_bytes(content)
        for item in files:
            before = state.get(item["path"])
            if before != item["before_sha256"]:
                raise ValueError(f"chapter-source before hash mismatch: "
                                 f"{unit}:{item['path']}")
            state[item["path"]] = item["sha256"]
        required = (units[unit]["development_modules"] +
                    units[unit]["device_modules"] +
                    units[unit]["device_headers"] +
                    units[unit].get("user_modules", []))
        missing = sorted(set(required) - set(state))
        if missing:
            raise ValueError(f"chapter omits required sources: {unit}:{missing[:3]}")
        expected_states[unit] = state_digest(state)
    return by_unit, frozen, expected_states


def verify_frozen(root, frozen):
    for name, content in frozen.items():
        if checked_file(root, name) != content:
            raise ValueError(f"chapter-source snapshot changed: {name}")


def profile_state(target_root):
    """Hash every regular implementation file in an isolated replay profile."""
    if not target_root.exists():
        return {}
    if target_root.is_symlink() or not target_root.is_dir():
        raise ValueError(f"invalid replay implementation root: {target_root}")
    result = {}
    for directory, dirs, files in os.walk(target_root, followlinks=False):
        for name in dirs + files:
            path = Path(directory) / name
            if path.is_symlink():
                raise ValueError(f"linked replay implementation path: {path}")
        for name in files:
            path = Path(directory) / name
            if not path.is_file():
                raise ValueError(f"nonregular replay implementation: {path}")
            result[str(path.relative_to(target_root))] = hash_bytes(path.read_bytes())
    return result


def apply_chapter_file(target_root, item, content):
    """Apply one frozen full file with its exact predecessor precondition."""
    relative = relative_path(item["path"])
    if target_root.is_symlink() or (target_root.exists() and
                                   not target_root.is_dir()):
        raise ValueError(f"invalid replay implementation root: {target_root}")
    target_root.mkdir(parents=True, exist_ok=True)
    parent = target_root
    for part in relative.parts[:-1]:
        parent /= part
        if parent.is_symlink() or (parent.exists() and not parent.is_dir()):
            raise ValueError(f"linked or non-directory replay parent: {parent}")
        parent.mkdir(exist_ok=True)
    target = parent / relative.name
    if target.is_symlink() or (target.exists() and not target.is_file()):
        raise ValueError(f"invalid replay implementation target: {target}")
    before = hash_bytes(target.read_bytes()) if target.exists() else None
    if before != item["before_sha256"]:
        raise ValueError(f"chapter-source before hash mismatch: {item['unit']}:{item['path']}")
    target.write_bytes(content)
    after = hash_bytes(target.read_bytes())
    if after != item["sha256"]:
        raise ValueError(f"chapter-source after hash mismatch: {item['unit']}:{item['path']}")
    return before, after
