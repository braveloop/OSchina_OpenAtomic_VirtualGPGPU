#!/usr/bin/env bash
set -euo pipefail

elf=$1
binary=$2
readelf_cmd=$3
nm_cmd=$4
objdump_cmd=$5
name=${elf##*/}
name=${name%.elf}

entry=$($readelf_cmd -h "$elf" | awk '/Entry point address:/ { print $4 }')
[ "$entry" = 0x0 ] || {
    echo "ERROR: $name entry is $entry, expected 0x0" >&2
    exit 1
}

if $nm_cmd -u "$elf" | grep -q .; then
    echo "ERROR: $name has undefined symbols" >&2
    $nm_cmd -u "$elf" >&2
    exit 1
fi

if ! $readelf_cmd -r "$elf" | grep -q 'There are no relocations'; then
    echo "ERROR: $name retains relocations" >&2
    $readelf_cmd -r "$elf" >&2
    exit 1
fi

if $readelf_cmd -SW "$elf" |
        grep -Eq '[[:space:]]\.(init_array|ctors|tdata|tbss)[[:space:]]'; then
    echo "ERROR: $name contains static initialization or TLS sections" >&2
    exit 1
fi

dump=$($objdump_cmd -d "$elf")
if grep -Eq '(^|[[:space:],])(sp|gp|tp)([[:space:],)]|$)' <<<"$dump"; then
    echo "ERROR: $name uses sp/gp/tp" >&2
    grep -En '(^|[[:space:],])(sp|gp|tp)([[:space:],)]|$)' <<<"$dump" >&2
    exit 1
fi

if grep -Eq '[[:space:]](auipc|divu|remu|lr\.|sc\.|amo|ecall|fence)' <<<"$dump"; then
    echo "ERROR: $name contains an unsupported RV32 instruction" >&2
    grep -En '[[:space:]](auipc|divu|remu|lr\.|sc\.|amo|ecall|fence)' <<<"$dump" >&2
    exit 1
fi

while read -r mnemonic; do
    case "$mnemonic" in
        .insn|add|addi|and|andi|beq|beqz|bge|bgeu|blt|bltu|bne|bnez|\
        csrr|div|ebreak|fadd.s|fdiv.s|feq.s|flt.s|flw|fmadd.s|fmax.s|\
        fmul.s|fmv.s|fmv.w.x|fmv.x.w|fneg.s|fsqrt.s|fsub.s|fsw|j|jal|\
        jalr|li|lui|lw|mul|mv|neg|or|ori|rem|sb|sll|slli|slt|slti|sltiu|\
        sltu|sra|srai|srl|srli|sub|sw|xor|xori) ;;
        *)
            printf 'ERROR: %s contains unsupported mnemonic %s\n' \
                "$name" "$mnemonic" >&2
            exit 1
            ;;
    esac
done < <(awk '/^[[:space:]]*[0-9a-f]+:/ { print $3 }' <<<"$dump" | sort -u)

instruction_words=$(awk '
    /^[[:space:]]*[0-9a-f]+:/ && length($2) == 8 {
        address=$1; sub(":", "", address); print address, $2
    }' <<<"$dump")
shuffle_pcs=()
while read -r address word; do
    [ -n "${word:-}" ] || continue
    opcode=$((0x$word & 0x7f))
    case "$opcode" in
        3|7|11|19|35|39|51|55|67|83|99|103|111|115) ;;
        *)
            printf 'ERROR: %s contains unsupported opcode 0x%x in %s\n' \
                "$name" "$opcode" "$word" >&2
            exit 1
            ;;
    esac
    if [ "$opcode" -eq 11 ]; then
        shuffle_pcs+=("$((0x$address))")
    fi
done <<<"$instruction_words"

# The SIMT engine executes the lowest-PC active lanes. A branch or jump that
# leaps across a collective can therefore let only a subset of lanes execute
# the shuffle. Reject such layouts from the linked image; endpoints are
# intentionally excluded so a loop exit whose target is the shuffle is valid.
if [ "${#shuffle_pcs[@]}" -gt 0 ]; then
    while read -r address word; do
        [ -n "${word:-}" ] || continue
        pc=$((0x$address))
        insn=$((0x$word))
        opcode=$((insn & 0x7f))
        if [ "$opcode" -eq 103 ]; then
            printf 'ERROR: %s contains indirect jump at 0x%x with shuffle\n' \
                "$name" "$pc" >&2
            exit 1
        fi
        target=
        if [ "$opcode" -eq 99 ]; then
            offset=$(( ((insn >> 31) & 1) << 12 |
                       ((insn >> 7) & 1) << 11 |
                       ((insn >> 25) & 0x3f) << 5 |
                       ((insn >> 8) & 0xf) << 1 ))
            [ $((offset & 0x1000)) -eq 0 ] || offset=$((offset - 0x2000))
            target=$((pc + offset))
        elif [ "$opcode" -eq 111 ]; then
            offset=$(( ((insn >> 31) & 1) << 20 |
                       ((insn >> 12) & 0xff) << 12 |
                       ((insn >> 20) & 1) << 11 |
                       ((insn >> 21) & 0x3ff) << 1 ))
            [ $((offset & 0x100000)) -eq 0 ] || offset=$((offset - 0x200000))
            target=$((pc + offset))
        fi
        [ -n "$target" ] || continue
        for shuffle_pc in "${shuffle_pcs[@]}"; do
            if { [ "$pc" -lt "$shuffle_pc" ] && [ "$shuffle_pc" -lt "$target" ]; } ||
               { [ "$target" -lt "$shuffle_pc" ] && [ "$shuffle_pc" -lt "$pc" ]; }; then
                printf 'ERROR: %s control flow 0x%x->0x%x crosses shuffle 0x%x\n' \
                    "$name" "$pc" "$target" "$shuffle_pc" >&2
                exit 1
            fi
        done
    done <<<"$instruction_words"
fi

size=$(wc -c <"$binary")
[ "$size" -gt 0 ] && [ "$size" -le 4096 ] || {
    echo "ERROR: $name blob size $size is outside 1..4096" >&2
    exit 1
}
[ $((size % 4)) -eq 0 ] || {
    echo "ERROR: $name blob size $size is not instruction aligned" >&2
    exit 1
}

printf 'GPGPU_KERNEL_AUDIT_PASS name=%s bytes=%s entry=0x0 relocations=0 stack=0\n' \
    "$name" "$size"
