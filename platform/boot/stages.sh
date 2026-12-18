#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
build() {
    "${CROSS_COMPILE}gcc" -I"$here/include" -Os -march=rv64imafdc_zicsr_zifencei -mabi=lp64d \
        -mcmodel=medany -msmall-data-limit=0 -mno-relax -ffreestanding -fno-builtin \
        -fno-stack-protector -fno-pie -no-pie -nostdlib -Wl,--build-id=none \
        -Wl,--defsym=LOAD_ADDRESS="$2" -Wl,-e,"$1_main" -T "$here/firmware.ld" \
        "$3" -o "$1.elf"
    "${CROSS_COMPILE}objcopy" -O binary "$1.elf" "$1.bin"
}
build se 0x86200000 "$here/early/se.c"
build pm 0x86300000 "$here/early/pm.c"
build s2 0x88800000 "$here/s2/loader.c"
