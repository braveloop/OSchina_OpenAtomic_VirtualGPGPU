#!/usr/bin/env bash
set -euo pipefail
dest="$1"
mbed="$2/lib/mbedtls/external/mbedtls"
rom=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$dest"
# Embed only public development policy for the explicit all-blank OTP case.
head -c 112 "$dest/otp.bin" | xxd -i -n boot_policy |
    sed 's/^unsigned char/static const unsigned char __attribute__((aligned(8)))/' > "$dest/policy.h"
sources=(bignum bignum_core bignum_mod bignum_mod_raw constant_time ecdsa ecp
         ecp_curves ecp_curves_new memory_buffer_alloc platform platform_util sha512)
objects=()
for name in "${sources[@]}"; do objects+=("$mbed/library/$name.c"); done
"${CROSS_COMPILE}gcc" -march=rv64imafdc_zicsr_zifencei -mabi=lp64d -mcmodel=medany \
    -Os -U_FORTIFY_SOURCE -fno-builtin -ffreestanding -fno-pie -no-pie -nostdlib -mno-relax \
    -fdata-sections -ffunction-sections -fno-stack-protector \
    -I"$mbed/include" -I"$rom" -I"$dest" '-DMBEDTLS_CONFIG_FILE="config.h"' \
    "$rom/start.S" "$rom/auth.c" "${objects[@]}" -lgcc \
    -Wl,--gc-sections,--build-id=none -T "$rom/rom.ld" -o "$dest/brom.elf"
