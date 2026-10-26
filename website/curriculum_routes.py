"""Review the fixed chapter migration and its direct legacy URL redirects."""

from pathlib import PurePosixPath


REVIEWED_MOVES = (
    (32, 18, 7, "part-07-memory-coherence", "part-04-memory-coherence"),
    (18, 25, 5, "part-04-vm-context-management", "part-05-vm-context-management"),
    (23, 30, 5, "part-05-asynchronous-runtime", "part-06-asynchronous-runtime"),
    (28, 35, 4, "part-06-copy-engines", "part-07-copy-engines"),
)


def expected_unit_ids(chapters):
    """Chapter 06 is read-only; every other chapter has its sequential UNIT."""
    return [None if index == 6 else f"{index if index < 6 else index - 1:02d}"
            for index in range(len(chapters))]


def reviewed_redirects(chapters, migration, redirect_catalog):
    moves = migration.get("moves", [])
    signature = tuple((item.get("old_first"), item.get("new_first"),
                       item.get("count"), item.get("old_part"),
                       item.get("new_part")) for item in moves)
    if migration.get("version") != 2 or signature != REVIEWED_MOVES:
        raise SystemExit("curriculum migration differs from reviewed moves")
    if (len(chapters) != 62 or
            [item["id"] for item in chapters] !=
            [f"{index:02d}" for index in range(62)] or
            [item["unit_id"] for item in chapters] !=
            expected_unit_ids(chapters)):
        raise SystemExit("chapter/UNIT identity differs from reviewed order")

    current = {item["document"] for item in chapters}
    if len(current) != len(chapters):
        raise SystemExit("duplicate current chapter document")
    moved = {}
    for old_first, new_first, count, old_part, new_part in REVIEWED_MOVES:
        for offset in range(count):
            old_no, new_no = old_first + offset, new_first + offset
            new = PurePosixPath(chapters[new_no]["document"])
            if (new.parent.as_posix() != new_part or
                    not new.name.startswith(f"{new_no:02d}-")):
                raise SystemExit("migrated chapter differs from reviewed path")
            old = (PurePosixPath(old_part) /
                   (f"{old_no:02d}-" + new.name.split("-", 1)[1])).as_posix()
            moved[old] = new.as_posix()
    inverse = {new: old for old, new in moved.items()}
    expected = {}
    for chapter in chapters[7:]:
        new = chapter["document"]
        previous = PurePosixPath(inverse.get(new, new))
        number, name = previous.name.split("-", 1)
        old = previous.with_name(f"{int(number) - 1:02d}-{name}").as_posix()
        if old in expected:
            raise SystemExit(f"duplicate historical chapter URL: {old}")
        expected[old] = new
    if set(expected).intersection(moved):
        raise SystemExit("historical and newly moved URLs overlap")
    expected.update(moved)

    actual = {}
    if redirect_catalog.get("version") != 1:
        raise SystemExit("unsupported chapter redirect catalog")
    for item in redirect_catalog.get("redirects", []):
        if not isinstance(item, dict) or set(item) != {"old", "new"}:
            raise SystemExit("invalid chapter redirect entry")
        old, new = item["old"], item["new"]
        for value in (old, new):
            if not isinstance(value, str):
                raise SystemExit("non-string chapter redirect")
            path = PurePosixPath(value)
            if (len(path.parts) != 2 or not path.parts[0].startswith("part-") or
                    path.suffix != ".md" or path.as_posix() != value):
                raise SystemExit(f"invalid chapter redirect path: {value}")
        if old in actual or old in current or new not in current:
            raise SystemExit(f"duplicate, chained, or noncanonical redirect: {old}")
        actual[old] = new
    if actual != expected:
        raise SystemExit("chapter redirects differ from reviewed final targets")
    return actual
