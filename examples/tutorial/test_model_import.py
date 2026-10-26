#!/usr/bin/env python3
"""Offline negative matrix for the U52 Safetensors importer."""

import json
from pathlib import Path
import struct
import tempfile
import unittest

import model_import as importer


class ModelImportTests(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix="u52-model-test-")
        self.addCleanup(self.work.cleanup)
        self.path = Path(self.work.name) / "model.safetensors"
        self.path.write_bytes(importer.fixture_bytes())

    def rewrite(self, transform, payload=None):
        table, base = importer.inspect(self.path)
        data = self.path.read_bytes()[base:] if payload is None else payload
        transform(table)
        header = json.dumps(table, separators=(",", ":")).encode()
        self.path.write_bytes(struct.pack("<Q", len(header)) + header + data)

    def test_import_and_exclusive_publish(self):
        self.assertEqual(importer.tensor_words(
            self.path, "linear.weight", transpose=True),
            [0x3f800000, 0x40800000, 0x40000000,
             0x40a00000, 0x40400000, 0x40c00000])
        self.assertEqual(importer.tensor_words(self.path, "linear.bias"),
                         [0, 0])
        target = Path(self.work.name) / "weights.fp32"
        importer.publish_words(target, importer.tensor_words(
            self.path, "linear.weight", transpose=True))
        self.assertEqual(target.stat().st_size, 24)
        with self.assertRaises(FileExistsError):
            importer.publish_words(target, [0])

    def test_duplicate_key_and_name(self):
        raw = self.path.read_bytes()
        header_size = struct.unpack("<Q", raw[:8])[0]
        header = raw[8:8 + header_size].decode()
        duplicate = header.replace('"dtype":"BF16"',
                                   '"dtype":"BF16","dtype":"F32"', 1)
        self.path.write_bytes(struct.pack("<Q", len(duplicate)) +
                              duplicate.encode() + raw[8 + header_size:])
        with self.assertRaisesRegex(ValueError, "duplicate JSON key"):
            importer.inspect(self.path)
        name = '"linear.weight":'
        header = header.replace(name, name +
            '{"dtype":"BF16","shape":[2,3],"data_offsets":[0,12]},' +
            name, 1)
        self.path.write_bytes(struct.pack("<Q", len(header)) +
                              header.encode() + raw[8 + header_size:])
        with self.assertRaisesRegex(ValueError, "duplicate JSON key"):
            importer.inspect(self.path)

    def test_bad_dtype_shape_offsets_and_truncation(self):
        edits = [
            lambda t: t["linear.weight"].update(dtype="F16"),
            lambda t: t["linear.weight"].update(shape=[2, 0]),
            lambda t: t["linear.weight"].update(shape=[True, 3]),
            lambda t: t["linear.bias"].update(data_offsets=[8, 16]),
            lambda t: t["linear.bias"].update(data_offsets=[13, 21]),
            lambda t: t["linear.bias"].update(data_offsets=[12, 24]),
        ]
        pristine = self.path.read_bytes()
        for edit in edits:
            self.path.write_bytes(pristine)
            self.rewrite(edit)
            with self.subTest(edit=edit), self.assertRaises(ValueError):
                importer.inspect(self.path)
        self.path.write_bytes(pristine[:-1])
        with self.assertRaises(ValueError):
            importer.inspect(self.path)
        self.path.write_bytes(pristine[:13])
        with self.assertRaises(ValueError):
            importer.inspect(self.path)

    def test_missing_tensor_and_wrong_transpose(self):
        with self.assertRaisesRegex(ValueError, "missing tensor"):
            importer.tensor_words(self.path, "linear.missing")
        with self.assertRaisesRegex(ValueError, "requires a matrix"):
            importer.tensor_words(self.path, "linear.bias", transpose=True)

    def test_metadata_and_trailing_bytes(self):
        self.rewrite(lambda t: t.update(__metadata__={"source": 12}))
        with self.assertRaisesRegex(ValueError, "metadata"):
            importer.inspect(self.path)
        self.path.write_bytes(importer.fixture_bytes() + b"\0")
        with self.assertRaisesRegex(ValueError, "trailing"):
            importer.inspect(self.path)


if __name__ == "__main__":
    unittest.main(verbosity=2)
