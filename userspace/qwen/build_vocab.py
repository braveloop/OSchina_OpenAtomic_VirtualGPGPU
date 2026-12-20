#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Compile the pinned Qwen byte BPE and Unicode tables into the guest CLI."""
import hashlib
import itertools
import json
from pathlib import Path
import sys
import unicodedata as ud


def table(name, values):
    print(f"static const uint32_t {name}[] = {{")
    for row in values:
        print(",".join(map(str, row)) + ",")
    print("};")


def tokenizer():
    assets = Path(__file__).resolve().parents[2] / "model-assets"
    sums = {file: digest for digest, file in (
        line.split() for line in (assets / "SHA256SUMS").read_text().splitlines())}

    def read(name):
        path = "tokenizer/" + name
        data = (assets / path).read_bytes()
        if hashlib.sha256(data).hexdigest() != sums[path]:
            raise ValueError(f"Tokenizer checksum mismatch: {name}")
        return data.decode()

    vocab = json.loads(read("vocab.json"))
    merges = read("merges.txt").splitlines()
    direct = [*range(33, 127), *range(161, 173), *range(174, 256)]
    alphabet = [*direct, *(256 + i for i in range(256 - len(direct)))]
    raw = direct + [i for i in range(256) if i not in direct]
    first = [vocab[chr(c)] for c in alphabet]
    if sorted(first) != list(range(256)) or len(merges) + 256 != len(vocab):
        raise ValueError("Unexpected byte vocabulary")
    # A pair's merge priority and its token ID have the same ordering here.
    pairs = []
    for token, line in enumerate(merges, 256):
        a, b = line.split(" ")
        if vocab[a + b] != token or max(vocab[a], vocab[b]) >= token:
            raise ValueError(f"Unexpected BPE rank at {token}")
        pairs.append((vocab[a], vocab[b]))
    table("byte_id", [[first[raw.index(i)] for i in range(256)]])
    table("id_byte", [[raw[first.index(i)] for i in range(256)]])
    table("pairs", pairs)


def unicode_tables():
    # The static RV64 binary cannot depend on the guest's locale database.
    # Values match the letter, number and whitespace classes in tokenizer.json.
    def properties(n):
        c = chr(n)
        kind = {"L": 1, "N": 2}.get(ud.category(c)[0], 0)
        if c.isspace() and not 0x1c <= n <= 0x1f:
            kind = 3
        return kind | ud.combining(c) << 8

    codes = range(sys.maxunicode + 1)
    table("properties", ((next(g), props) for props, g in itertools.groupby(codes, properties)))
    decomp, comp = [], []
    for n in codes:
        d = ud.decomposition(chr(n))
        if not d or d.startswith("<"):
            continue
        ab = [int(x, 16) for x in d.split()]
        decomp.append((n, ab[0], ab[1] if len(ab) > 1 else 0))
        if len(ab) == 2 and ud.normalize("NFC", "".join(map(chr, ab))) == chr(n):
            comp.append((*ab, n))
    table("decomp", decomp)
    table("comp", sorted(comp))


if __name__ == "__main__":
    tokenizer()
    unicode_tables()
