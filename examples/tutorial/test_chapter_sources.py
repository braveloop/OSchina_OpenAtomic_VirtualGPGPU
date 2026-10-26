"""Small isolated fixture for the chapter-source trust boundary."""

from copy import deepcopy
import json
from pathlib import Path
import tempfile
import unittest

from chapter_sources import (apply_chapter_file, hash_bytes, state_digest,
                             load_chapter_sources)


class ChapterSourceFixture(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.table = {
            "chapters": [
                {"document": "17.md", "unit_id": "17"},
                {"document": "18.md", "unit_id": "18"},
                {"document": "19.md", "unit_id": "19"},
                {"document": "20.md", "unit_id": "20"}],
            "units": [
                {"id": "17", "development_modules": ["kernel/pool.c"],
                 "device_modules": [], "device_headers": []},
                {"id": "18", "development_modules": ["kernel/pool.c"],
                 "device_modules": [], "device_headers": []},
                {"id": "19", "development_modules": ["kernel/pool.c"],
                 "device_modules": [], "device_headers": []},
                {"id": "20", "development_modules": ["kernel/pool.c"],
                 "device_modules": [], "device_headers": []}],
        }
        self.first = b"int pool = 1;\n"
        self.second = b"int pool = 2;\n"
        self.entries = [self.entry("17", "create", None, self.first),
                        self.entry("18", "replace", hash_bytes(self.first),
                                   self.second),
                        {"document": "19.md", "unit": "19",
                         "mode": "unchanged", "state_sha256": state_digest({
                             "kernel/pool.c": hash_bytes(self.second)})}]
        self.write_fixture()

    @staticmethod
    def entry(unit, mode, before, content):
        return {"document": f"{unit}.md", "unit": unit,
                "path": "kernel/pool.c",
                "source": f"examples/tutorial/chapter_sources/u{unit}/kernel/pool.c",
                "mode": mode, "before_sha256": before,
                "sha256": hash_bytes(content)}

    def put(self, name, content):
        target = self.root / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(content)

    def write_fixture(self):
        for item, content in zip(self.entries[:2], (self.first, self.second)):
            self.put(item["source"], content)
            self.put("manuscripts/" + item["document"],
                     (f"<!-- tu-source-file unit={item['unit']} "
                      f"path={item['path']} source={item['source']} "
                      f"mode={item['mode']} -->\n").encode())
        self.put("manuscripts/19.md",
                 b"<!-- tu-source-unchanged unit=19 -->\n")
        self.put("manuscripts/20.md", b"Focused chapter excerpt.\n")
        self.put("website/source_blocks.json", json.dumps({
            "version": 1, "blocks": [], "chapter_sources": self.entries
        }).encode())

    def test_exact_create_replace_and_frozen_bytes(self):
        by_unit, frozen, states = load_chapter_sources(self.root, self.table)
        target_root = self.root / "workspace/development"
        for unit in ("17", "18"):
            item = by_unit[unit][0]
            apply_chapter_file(target_root, item, frozen[item["source"]])
        self.assertEqual((target_root / "kernel/pool.c").read_bytes(), self.second)
        self.assertEqual(states["18"], states["19"])
        self.assertNotIn("20", states)

    def test_wrong_predecessor_is_rejected_without_write(self):
        by_unit, frozen, _ = load_chapter_sources(self.root, self.table)
        target_root = self.root / "workspace/development"
        item = by_unit["18"][0]
        with self.assertRaisesRegex(ValueError, "before hash mismatch"):
            apply_chapter_file(target_root, item, frozen[item["source"]])
        self.assertFalse((target_root / "kernel/pool.c").exists())

    def test_changed_source_hash_is_rejected(self):
        self.put(self.entries[0]["source"], b"changed\n")
        with self.assertRaisesRegex(ValueError, "changed chapter source"):
            load_chapter_sources(self.root, self.table)

    def test_wrong_path_or_owner_is_rejected(self):
        for field, value, reason in (("path", "../pool.c", "invalid chapter-source path"),
                                     ("unit", "18", "wrong chapter-source owner")):
            with self.subTest(field=field):
                changed = deepcopy(self.entries)
                changed[0][field] = value
                self.put("website/source_blocks.json", json.dumps({
                    "version": 1, "blocks": [], "chapter_sources": changed
                }).encode())
                with self.assertRaisesRegex(ValueError, reason):
                    load_chapter_sources(self.root, self.table)

    def test_duplicate_and_missing_inventory_are_rejected(self):
        for changed, reason in (
                (self.entries + [self.entries[0]], "duplicate or double-written"),
                (self.entries[1:], "orphan chapter-source marker/inventory")):
            self.put("website/source_blocks.json", json.dumps({
                "version": 1, "blocks": [], "chapter_sources": changed
            }).encode())
            with self.assertRaisesRegex(ValueError, reason):
                load_chapter_sources(self.root, self.table)

    def test_missing_sidecar_file_is_rejected(self):
        (self.root / self.entries[0]["source"]).unlink()
        with self.assertRaisesRegex(ValueError, "missing chapter-source input"):
            load_chapter_sources(self.root, self.table)

    def test_linked_source_is_rejected(self):
        source = self.root / self.entries[0]["source"]
        source.unlink()
        source.symlink_to(self.root / self.entries[1]["source"])
        with self.assertRaisesRegex(ValueError, "linked"):
            load_chapter_sources(self.root, self.table)

    def test_historical_and_sidecar_double_write_is_rejected(self):
        document = self.root / "manuscripts/17.md"
        document.write_text(document.read_text() +
                            "<!-- tu-source unit=17 path=kernel/pool.c "
                            "mode=replace part=1/1 -->\n"
                            "```c\nint pool = 1;\n```\n"
                            "<!-- /tu-source -->\n")
        with self.assertRaisesRegex(ValueError, "double-written"):
            load_chapter_sources(self.root, self.table)

    def test_unchanged_state_and_marker_are_required(self):
        changed = deepcopy(self.entries)
        changed[-1]["state_sha256"] = "0" * 64
        self.put("website/source_blocks.json", json.dumps({
            "version": 1, "blocks": [], "chapter_sources": changed
        }).encode())
        with self.assertRaisesRegex(ValueError, "state mismatch"):
            load_chapter_sources(self.root, self.table)
        self.write_fixture()
        self.put("manuscripts/19.md", b"No declaration\n")
        with self.assertRaisesRegex(ValueError, "orphan unchanged"):
            load_chapter_sources(self.root, self.table)

    def test_unchanged_cannot_mix_with_source_write(self):
        changed = deepcopy(self.entries)
        changed.append({"document": "18.md", "unit": "18",
                        "mode": "unchanged", "state_sha256": state_digest({
                            "kernel/pool.c": hash_bytes(self.first)})})
        self.put("website/source_blocks.json", json.dumps({
            "version": 1, "blocks": [], "chapter_sources": changed
        }).encode())
        document = self.root / "manuscripts/18.md"
        document.write_text(document.read_text() +
                            "<!-- tu-source-unchanged unit=18 -->\n")
        with self.assertRaisesRegex(ValueError, "also writes source"):
            load_chapter_sources(self.root, self.table)

    def test_whole_source_cannot_resume_after_focused_gap(self):
        changed = deepcopy(self.entries)
        changed.append({"document": "20.md", "unit": "20",
                        "mode": "unchanged", "state_sha256": state_digest({
                            "kernel/pool.c": hash_bytes(self.second)})})
        self.put("website/source_blocks.json", json.dumps({
            "version": 1, "blocks": [], "chapter_sources": changed
        }).encode())
        self.put("manuscripts/20.md",
                 b"<!-- tu-source-unchanged unit=20 -->\n")
        self.table["chapters"].insert(3,
            {"document": "gap.md", "unit_id": "21"})
        self.table["units"].append({"id": "21",
                                    "development_modules": ["kernel/pool.c"],
                                    "device_modules": [], "device_headers": []})
        self.put("manuscripts/gap.md", b"Focused chapter excerpt.\n")
        with self.assertRaisesRegex(ValueError, "follows source gap"):
            load_chapter_sources(self.root, self.table)


if __name__ == "__main__":
    unittest.main()
