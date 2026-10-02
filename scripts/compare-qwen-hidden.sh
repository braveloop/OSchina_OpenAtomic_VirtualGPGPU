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

validate() {
    tr -d '\000\r' < "$1" | awk -v kind="$kind" -v expected="$values_per_layer" '
        $1 == "QWEN" && $2 == kind {
            if ($0 !~ ("^QWEN " kind " pos=") ||
                $3 !~ /^pos=[0-9]+$/ ||
                $4 !~ /^layer=[0-9]+$/ ||
                $5 !~ /^bits=/ || NF != 5) exit 1
            count++
            split($0, header_and_bits, " bits=")
            split(header_and_bits[1], fields, " ")
            position = substr(fields[3], 5) + 0
            layer = substr(fields[4], 7) + 0
            if (position < 0 || position > 26 || layer < 0 || layer > 23 ||
                ++seen[position ":" layer] != 1) exit 1
            if (split(header_and_bits[2], values, ",") != expected) exit 1
            for (value_index = 1; value_index <= expected; value_index++) {
                if (length(values[value_index]) != 8 ||
                    values[value_index] !~ /^[0-9a-f]+$/) exit 1
                if ((substr(values[value_index], 1, 2) == "7f" ||
                     substr(values[value_index], 1, 2) == "ff") &&
                    index("89abcdef", substr(values[value_index], 3, 1)))
                    exit 1
            }
        }
        END {
            if (count != 648) exit 1
            for (position = 0; position < 27; position++) {
                for (layer = 0; layer < 24; layer++) {
                    if (seen[position ":" layer] != 1) exit 1
                }
            }
        }
    '
}

validate "$1"
validate "$2"
cmp <(tr -d '\000\r' < "$1" | grep "^QWEN $kind pos=") \
    <(tr -d '\000\r' < "$2" | grep "^QWEN $kind pos=")
printf 'QWEN_%s_EXACT_PASS positions=27 layers=24 values_per_layer=%s comparisons=%s\n' \
    "$kind" "$values_per_layer" "$((27 * 24 * values_per_layer))"
