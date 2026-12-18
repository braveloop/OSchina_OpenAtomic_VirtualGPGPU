#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SOURCE="$ROOT/model-assets/qwen2-0.5b-fp32.bin"
EXPECTED_SHA=b48c0aa5edfca38c413ace70357fb91f826d56b359dfec58c20f52c804e7a327
EXPECTED_SIZE=2520669696
OFFSETS=(0 783136768 1021734912 1260333056 1498931200 1737529344)
SIZES=(783136768 238598144 238598144 238598144 238598144 783140352)

test -f "$SOURCE"
test "$(stat -c %s "$SOURCE")" = "$EXPECTED_SIZE"
test "$(sha256sum "$SOURCE" | cut -d ' ' -f 1)" = "$EXPECTED_SHA"

for card in {0..5}; do
    target="$ROOT/model-assets/qwen2-0.5b-fp32.card${card}.bin"
    offset=${OFFSETS[$card]}
    size=${SIZES[$card]}
    if test -e "$target"; then
        test -f "$target"
        test "$(stat -c %s "$target")" = "$size"
        cmp -s -n "$size" -i "$offset:0" "$SOURCE" "$target"
        continue
    fi
    temporary=$(mktemp "$target.tmp.XXXXXX")
    trap 'rm -f "$temporary"' EXIT
    dd if="$SOURCE" of="$temporary" bs=4M iflag=skip_bytes,count_bytes \
        skip="$offset" count="$size" status=none
    test "$(stat -c %s "$temporary")" = "$size"
    cmp -s -n "$size" -i "$offset:0" "$SOURCE" "$temporary"
    mv "$temporary" "$target"
    trap - EXIT
done

printf 'QWEN_SHARDS_READY count=6 bytes=%s source_sha256=%s\n' \
    "$EXPECTED_SIZE" "$EXPECTED_SHA"
