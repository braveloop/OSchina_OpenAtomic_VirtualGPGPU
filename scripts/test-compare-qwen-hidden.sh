#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -f "$work"/good "$work"/bad "$work"/output "$work"/good-prefixed "$work"/bad-prefixed; rmdir "$work"' EXIT

make_fixture() {
    local kind=$1 count=$2
    awk -v kind="$kind" -v count="$count" 'BEGIN {
        for (position = 0; position < 27; position++) {
            for (layer = 0; layer < 24; layer++) {
                printf "QWEN %s pos=%d layer=%d bits=", kind, position, layer
                for (element = 0; element < count; element++)
                    printf "%s%s", element == 0 ? "" : ",",
                        element == 0 ? "7f7fffff" :
                        element == 1 ? "ff7fffff" : "3f800000"
                printf "\n"
            }
        }
    }' > "$work/good"
}

reject() {
    if "$ROOT/scripts/compare-qwen-hidden.sh" "$@" > "$work/output" 2>&1; then
        printf 'COMPARATOR_FIXTURE_FAIL kind=%s case=%s\n' "$kind" "$case_name" >&2
        exit 1
    fi
}

for kind in HIDDEN KV; do
    count=896
    option=()
    if [ "$kind" = KV ]; then count=256; option=(--kv); fi
    make_fixture "$kind" "$count"
    "$ROOT/scripts/compare-qwen-hidden.sh" "${option[@]}" \
        "$work/good" "$work/good" > "$work/output"
    grep -q "^QWEN_${kind}_EXACT_PASS " "$work/output"

    for invalid in 7f800000 ff800000 7fc00001 ffc00001; do
        case_name="nonfinite-$invalid"
        sed "1s/7f7fffff/$invalid/" "$work/good" > "$work/bad"
        reject "${option[@]}" "$work/bad" "$work/bad"
    done
    case_name=missing
    sed '1d' "$work/good" > "$work/bad"
    reject "${option[@]}" "$work/bad" "$work/bad"
    case_name=duplicate
    sed '1p' "$work/good" > "$work/bad"
    reject "${option[@]}" "$work/bad" "$work/bad"
    case_name=truncated
    sed '1s/,3f800000$//' "$work/good" > "$work/bad"
    reject "${option[@]}" "$work/bad" "$work/bad"
    case_name=malformed-extra
    cp "$work/good" "$work/bad"
    printf 'QWEN %s pos=0 layer=0 bits=broken\n' "$kind" >> "$work/bad"
    reject "${option[@]}" "$work/bad" "$work/bad"
    case_name=value-difference
    sed '1s/7f7fffff/7f7ffffe/' "$work/good" > "$work/bad"
    reject "${option[@]}" "$work/good" "$work/bad"
    case_name=noncanonical-prefix
    sed 's/^/ /' "$work/good" > "$work/good-prefixed"
    sed '1s/7f7fffff/7f7ffffe/' "$work/good-prefixed" > "$work/bad-prefixed"
    reject "${option[@]}" "$work/good-prefixed" "$work/bad-prefixed"
    if grep -q '^QWEN_.*_EXACT_PASS ' "$work/output"; then
        printf 'COMPARATOR_FIXTURE_FAIL kind=%s case=%s printed-pass\n' \
            "$kind" "$case_name" >&2
        exit 1
    fi
done
printf 'COMPARATOR_FIXTURE_PASS kinds=hidden,kv finite=2 invalid=20\n'
