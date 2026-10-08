#!/usr/bin/env python3
"""Strict, bounded Safetensors FP32/BF16 import for the private U50 fixture."""

import argparse
import json
import os
from pathlib import Path
import re
import struct
import tempfile

HEADER_LIMIT = 8 * 1024 * 1024
TENSOR_LIMIT = 256 * 1024 * 1024
NAME = re.compile(r"[A-Za-z0-9_.-]+\Z")


def unique_pairs(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON key: {key}")
        result[key] = value
    return result


def reject_constant(value):
    raise ValueError(f"non-JSON numeric constant: {value}")


def inspect(path):
    size = path.stat().st_size
    if size < 10:
        raise ValueError("truncated Safetensors prefix")
    with path.open("rb") as source:
        header_bytes = struct.unpack("<Q", source.read(8))[0]
        if header_bytes < 2 or header_bytes > HEADER_LIMIT or \
                header_bytes > size - 8:
            raise ValueError("invalid or truncated header length")
        raw = source.read(header_bytes)
    if not raw.startswith(b"{"):
        raise ValueError("header must begin with a JSON object")
    try:
        table = json.loads(raw.decode("utf-8"),
                           object_pairs_hook=unique_pairs,
                           parse_constant=reject_constant)
    except (UnicodeError, json.JSONDecodeError) as error:
        raise ValueError("invalid UTF-8 JSON header") from error
    if not isinstance(table, dict):
        raise ValueError("header must be an object")
    data_bytes = size - 8 - header_bytes
    spans = []
    for name, item in table.items():
        if name == "__metadata__":
            if not isinstance(item, dict) or any(
                    not isinstance(key, str) or not isinstance(value, str)
                    for key, value in item.items()):
                raise ValueError("invalid metadata")
            continue
        if not NAME.fullmatch(name) or not isinstance(item, dict) or \
                set(item) != {"dtype", "shape", "data_offsets"}:
            raise ValueError(f"invalid tensor entry: {name}")
        dtype, shape, offsets = (item[key] for key in
                                 ("dtype", "shape", "data_offsets"))
        if dtype not in ("F32", "BF16") or \
                not isinstance(shape, list) or len(shape) not in (1, 2) or \
                any(type(dim) is not int or dim <= 0 for dim in shape) or \
                not isinstance(offsets, list) or len(offsets) != 2 or \
                any(type(offset) is not int or offset < 0
                    for offset in offsets):
            raise ValueError(f"invalid dtype, shape or offsets: {name}")
        elements = 1
        for dim in shape:
            elements *= dim
            if elements > TENSOR_LIMIT // 2:
                raise ValueError(f"tensor too large: {name}")
        required = elements * (4 if dtype == "F32" else 2)
        if required > TENSOR_LIMIT:
            raise ValueError(f"tensor too large: {name}")
        begin, end = offsets
        if end < begin or end - begin != required or end > data_bytes:
            raise ValueError(f"truncated or mis-sized tensor: {name}")
        spans.append((begin, end, name))
    if not spans:
        raise ValueError("no tensors")
    cursor = 0
    for begin, end, name in sorted(spans):
        if begin != cursor:
            raise ValueError(f"overlap or gap before tensor: {name}")
        cursor = end
    if cursor != data_bytes:
        raise ValueError("unindexed trailing data")
    return table, 8 + header_bytes


def tensor_words(path, name, transpose=False):
    table, base = inspect(path)
    if name not in table or name == "__metadata__":
        raise ValueError(f"missing tensor: {name}")
    item = table[name]
    shape = item["shape"]
    if transpose and len(shape) != 2:
        raise ValueError("transpose requires a matrix")
    begin, end = item["data_offsets"]
    with path.open("rb") as source:
        source.seek(base + begin)
        raw = source.read(end - begin)
    if len(raw) != end - begin:
        raise ValueError("tensor truncated after validation")
    if item["dtype"] == "BF16":
        words = [value << 16 for (value,) in
                 struct.iter_unpack("<H", raw)]
    else:
        words = [value for (value,) in struct.iter_unpack("<I", raw)]
    if transpose:
        rows, cols = shape
        words = [words[row * cols + col]
                 for col in range(cols) for row in range(rows)]
    return words


def publish_words(path, words):
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = struct.pack("<" + "I" * len(words), *words)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(prefix=path.name + ".tmp.",
                                         dir=path.parent, delete=False) as out:
            temporary = Path(out.name)
            out.write(payload)
            out.flush()
            os.fsync(out.fileno())
        os.link(temporary, path)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def fixture_bytes():
    tensors = {
        "linear.weight": {"dtype": "BF16", "shape": [2, 3],
                          "data_offsets": [0, 12]},
        "linear.bias": {"dtype": "F32", "shape": [2],
                        "data_offsets": [12, 20]},
    }
    raw = struct.pack("<6H2f", 0x3f80, 0x4000, 0x4040,
                      0x4080, 0x40a0, 0x40c0, 0.0, 0.0)
    header = json.dumps(tensors, separators=(",", ":")).encode("utf-8")
    return struct.pack("<Q", len(header)) + header + raw


def fixture_header(path):
    with tempfile.TemporaryDirectory(prefix="u50-fixture-") as work:
        fixture = Path(work) / "tiny.safetensors"
        fixture.write_bytes(fixture_bytes())
        weight = tensor_words(fixture, "linear.weight", transpose=True)
        bias = tensor_words(fixture, "linear.bias")
    if weight != [0x3f800000, 0x40800000,
                  0x40000000, 0x40a00000,
                  0x40400000, 0x40c00000] or bias != [0, 0]:
        raise ValueError("fixture conversion changed")
    lines = ["/* Generated by model_import.py from the offline U50 fixture. */",
             "static const u32 tu_u50_weight[6] = {"]
    lines += [f"    0x{value:08x}U," for value in weight]
    lines += ["};", "static const u32 tu_u50_bias[2] = {0U, 0U};", ""]
    path.write_text("\n".join(lines), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--name")
    parser.add_argument("--transpose", action="store_true")
    parser.add_argument("--fixture-header", type=Path)
    args = parser.parse_args()
    if args.fixture_header:
        if args.input or args.output or args.name or args.transpose:
            parser.error("fixture header mode takes no import options")
        fixture_header(args.fixture_header)
        print("TU MODEL FIXTURE PASS bf16=1 f32=1 transpose=1")
        return
    if not args.input or not args.output or not args.name:
        parser.error("--input, --output and --name are required")
    words = tensor_words(args.input, args.name, args.transpose)
    publish_words(args.output, words)
    print(f"TU MODEL IMPORT PASS tensor={args.name} words={len(words)}")


if __name__ == "__main__":
    main()
