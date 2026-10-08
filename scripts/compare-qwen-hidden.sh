#!/usr/bin/env bash
set -euo pipefail

kind=HIDDEN
values_per_layer=896
if [ "${1:-}" = --kv ]; then
    kind=KV
    values_per_layer=256
    shift
fi
if [ "$#" -ne 2 ]; then
    printf 'Usage: %s [--kv] single-card.serial.log six-card.serial.log\n' "${0##*/}" >&2
    exit 2
fi

python3 - "$kind" "$values_per_layer" "$1" "$2" <<'PY'
import re
import sys
from pathlib import Path

kind, count_text, first, second = sys.argv[1:]
expected = int(count_text)
pattern = re.compile(rf"^QWEN {kind} pos=([0-9]+) layer=([0-9]+) bits=([0-9a-f,]+)$")
hex_word = re.compile(r"^[0-9a-f]{8}$")


def read(path):
    observed = []
    seen = set()
    with Path(path).open("rb") as stream:
        for raw in stream:
            line = raw.replace(b"\0", b"").replace(b"\r", b"").decode(
                "ascii", errors="replace").rstrip("\n")
            if not line.startswith(f"QWEN {kind} "):
                continue
            match = pattern.fullmatch(line)
            if match is None:
                raise ValueError(f"malformed {kind} line in {path}")
            position, layer = map(int, match.group(1, 2))
            key = (position, layer)
            if not (0 <= position < 27 and 0 <= layer < 24) or key in seen:
                raise ValueError(f"duplicate or out-of-range {kind} key {key}")
            seen.add(key)
            words = match.group(3).split(",")
            if len(words) != expected or any(
                    hex_word.fullmatch(word) is None or
                    int(word, 16) & 0x7f800000 == 0x7f800000
                    for word in words):
                raise ValueError(f"invalid {kind} values at {key}")
            observed.append((key, match.group(3)))
    if len(observed) != 27 * 24 or len(seen) != 27 * 24:
        raise ValueError(f"incomplete {kind} lattice in {path}: {len(observed)}")
    return observed


try:
    if read(first) != read(second):
        raise ValueError(f"{kind} diagnostics differ")
except (OSError, ValueError) as error:
    print(f"QWEN_{kind}_EXACT_FAIL {error}", file=sys.stderr)
    raise SystemExit(1)
PY
printf 'QWEN_%s_EXACT_PASS positions=27 layers=24 values_per_layer=%s comparisons=%s\n' \
    "$kind" "$values_per_layer" "$((27 * 24 * values_per_layer))"
