#!/usr/bin/env bash
# Self-contained RV64 Linux build. Keep builds and development keys under OUT.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
out=$(realpath -m "${OUT:-$root/build/linux-stack}")
jobs=${JOBS:-8}
mkdir -p "$out/dist"
# A boot must never see mixed generations of the FIT, GBI, and GPT.
exec 9<"$out"
case ${1:-all} in
    run|test|test-chat|security|trace) flock -sn 9 ;;
    *) flock -xn 9 ;;
esac || { echo "OUT is busy: $out" >&2; exit 1; }
qemu="$root/qemu-10.2.50"
linux="$root/linux-6.18"
kernel="$out/kernel"
uboot="$root/u-boot-2025.10"
busy="$out/busybox-1.37.0"
config="$linux/scripts/config"

fetch() {
    local url=$1 file=$2 digest=$3
    if [[ ! -f "$out/dist/$file" ]]; then
        curl -fL --retry 3 "$url" -o "$out/dist/$file.part"
        echo "$digest  $out/dist/$file.part" | sha256sum -c -
        mv "$out/dist/$file.part" "$out/dist/$file"
    fi
    echo "$digest  $out/dist/$file" | sha256sum -c -
    if [[ ! -e "$out/${file%.tar.*}/Makefile" ]]; then
        tar -xf "$out/dist/$file" -C "$out"
    fi
}

fetch_avb() {
    local file="$out/avbtool.py"
    local digest=78a50c8620985709f2e131cf948dcd66ecc43f09ed735e09d75751a7e21e4eb8
    if [[ ! -f "$file" ]]; then
        curl -fsSL --retry 3 'https://android.googlesource.com/platform/external/avb/+/refs/tags/android-15.0.0_r1/avbtool.py?format=TEXT' |
            base64 -d > "$file.part"
        echo "$digest  $file.part" | sha256sum -c -
        mv "$file.part" "$file"
    fi
    echo "$digest  $file" | sha256sum -c -
}

sources() {
    fetch_avb
    fetch https://busybox.net/downloads/busybox-1.37.0.tar.bz2 busybox-1.37.0.tar.bz2 3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4
}

build_qemu() (
    mkdir -p "$out/qemu"
    cd "$out/qemu"
    if [[ ! -e build.ninja ]]; then
        "$qemu/configure" --target-list=riscv64-softmmu --disable-docs \
            --disable-werror --disable-download --disable-tools --enable-fdt=internal \
            --extra-cflags="-O2 -g0 -ffp-contract=off"
    fi
    ninja -j "$jobs" qemu-system-riscv64
)

run_qtest() (
    build_qemu
    cd "$out/qemu"
    ninja -j "$jobs" tests/qtest/iommu-riscv-test tests/qtest/qos-test
    export QTEST_QEMU_BINARY="$PWD/qemu-system-riscv64"
    local group=/riscv64/virt/generic-pcihost/pci-bus-generic/pci-bus/gpgpu/gpgpu-tests
    local trace
    trace=$(mktemp -d "$out/qtest-trace.XXXXXXXX")
    trap 'rm -f -- "$trace"/gpgpu-trace-device-*.ndjson; rmdir "$trace"' EXIT
    unset TGPU_TRACE TGPU_CYCLE_TRACE TGPU_TRACE_CAPACITY
    ./tests/qtest/iommu-riscv-test
    # The malformed mailbox fixture asserts that capture is active.
    ./tests/qtest/qos-test -p "$group" -x "$group/trace-malformed-mailbox"
    export TGPU_TRACE=1 TGPU_TRACE_DIR="$trace"
    ./tests/qtest/qos-test -p "$group/trace-malformed-mailbox"
    grep -Eq '"errors":[1-9][0-9]*' "$trace"/gpgpu-trace-device-*.ndjson
    rm -- "$trace"/gpgpu-trace-device-*.ndjson
    TGPU_TRACE_CAPACITY=1 ./tests/qtest/qos-test -p "$group/kmd-command-ring"
    grep -Eq '"dropped":[1-9][0-9]*' "$trace"/gpgpu-trace-device-*.ndjson
    echo 'PASS device tests, IOMMU faults, trace mailbox and overflow'
)

make_key() {
    local name=$1
    mkdir -p "$out/keys"
    chmod 700 "$out/keys"
    if [[ ! -f "$out/keys/$name.key" ]]; then
        openssl req -x509 -newkey rsa:3072 -nodes -sha384 -days 3650 \
            -subj "/CN=TGPU development $name/" \
            -keyout "$out/keys/$name.key" -out "$out/keys/$name.crt"
    fi
}

firmware() (
    source platform/env.sh
    make_key fw
    mkdir -p "$out/fw" "$kernel/certs"
    openssl x509 -in "$out/keys/fw.crt" -outform der -out "$kernel/certs/tgpu.der"
    local names=(argmax broadcast_add divergence embedding_lookup fmadd gemm
        pv pv_decode qkt_decode qkt_scale rmsnorm rope shuffle silu softmax
        softmax16 softmax_decode vec_add vexp vmul memcpy_dev)
    local name
    : > "$out/fw/rv32.bin"
    for name in "${names[@]}"; do
        "${CROSS_COMPILE}gcc" -march=rv32imf_zicsr_zifencei -mabi=ilp32f \
            -no-pie -nostdlib -Wl,--build-id=none -Wl,-Ttext=0x0 \
            -o "$out/fw/$name.elf" "firmware/rv32/$name.S"
        "${CROSS_COMPILE}objcopy" -O binary -j .text "$out/fw/$name.elf" "$out/fw/$name.bin"
        local bytes=$(stat -c%s "$out/fw/$name.bin")
        ((bytes > 0 && bytes <= 65536 && bytes % 4 == 0)) || exit 1
        truncate -s 65536 "$out/fw/$name.bin"
        cat "$out/fw/$name.bin" >> "$out/fw/rv32.bin"
    done
    openssl cms -sign -binary -md sha256 -nosmimecap -outform DER \
        -in "$out/fw/rv32.bin" -signer "$out/keys/fw.crt" \
        -inkey "$out/keys/fw.key" -out "$out/fw/rv32.p7s"
)

build_kernel() (
    firmware
    source platform/env.sh
    make -C "$linux" O="$kernel" KCONFIG_ALLCONFIG="${1:-$root/platform/linux/virt.config}" alldefconfig
    make -C "$linux" O="$kernel" -j"$jobs" Image modules
    "$kernel/scripts/sign-file" sha256 "$kernel/certs/signing_key.pem" \
        "$kernel/certs/signing_key.x509" "$kernel/drivers/gpu/tgpu/tgpu.ko" "$out/tgpu.ko"
)

build_uboot() (
    source platform/env.sh
    local dest="$out/uboot"
    make -C "$uboot" O="$dest" qemu-riscv64_spl_defconfig
    "$config" --file "$dest/.config" -d TOOLS_MKEFICAPSULE -d TOOLS_MKFWUMDATA \
        -d UNIT_TEST -e FIT_SIGNATURE -e RSA -e SPL_FIT_SIGNATURE -e SPL_RSA \
        -e SPL_RSA_VERIFY -e SPL_LOAD_FIT -d SPL_RAW_IMAGE_SUPPORT -d SPL_FIT_IMAGE_TINY \
        -e USE_BOOTCOMMAND --set-val SYS_MALLOC_LEN 0x8000000 -e ANDROID_BOOT_IMAGE -e LIBAVB -e CMD_BOOTI -e SUPPORT_RAW_INITRD -e CMD_NVME -e NVME_PCI -e PCI -d PCI_PNP -d PCI_INIT_R \
        -e PCI_REGION_MULTI_ENTRY -e SYS_PCI_64BIT -e PCIE_ECAM_GENERIC -d USE_PREBOOT -d AUTOBOOT_KEYED \
        --set-val SPL_OPENSBI_SCRATCH_OPTIONS 0x0 --set-val BOOTDELAY -2 \
        -e CMD_TGPU_BOOT --set-str BOOTCOMMAND 'tgpu_boot'
    make -C "$uboot" O="$dest" olddefconfig
    grep -qx 'CONFIG_CMD_TGPU_BOOT=y' "$dest/.config"
    make -C "$uboot" O="$dest" -j"$jobs" spl/u-boot-spl.bin u-boot.bin tools
    grep -qx 'CONFIG_SPL_FIT_SIGNATURE=y' "$dest/.config"
    grep -qx 'CONFIG_FIT_SIGNATURE=y' "$dest/.config"
)

build_busybox() (
    source platform/env.sh
    local dest="$out/busy"
    mkdir -p "$dest"
    make -C "$busy" O="$dest" defconfig
    "$config" --file "$dest/.config" -e STATIC -d SHA1_HWACCEL -d SHA256_HWACCEL -d TC -d FEATURE_TC_INGRESS
    make -C "$busy" O="$dest" -j"$jobs" busybox
)

build_image() (
    source platform/env.sh
    fetch_avb
    grep -qx 'CONFIG_BOOT_CONFIG=y' "$kernel/.config" &&
        grep -qx 'CONFIG_LIBAVB=y' "$out/uboot/.config" &&
        test -s "$out/uboot/board/emulation/qemu-riscv/tgpu_storage.o" ||
        { echo 'Rebuild with make kernel uboot first' >&2; exit 1; }
    make_key fit
    make_key spl
    export OUT="$out"
    local fs="$out/system.dir" vendor="$out/vendor.dir" product="$out/product.dir"
    mkdir -p "$fs"/{bin,dev,proc,sys,sbin,tmp,etc,vendor,product}
    mkdir -p "$vendor"/lib/{modules,firmware/tgpu} "$product"/etc
    ln -sfn vendor/lib "$fs/lib"
    printf '%s\n' "tgpu-virt" > "$product/etc/board"
    install -m755 "$out/busy/busybox" "$fs/bin/"
    for name in sh ls cat mount insmod dmesg grep ps poweroff reboot uname sleep mkdir echo head tail; do
        ln -sfn busybox "$fs/bin/$name"
    done
    "${CROSS_COMPILE}gcc" -static -Os -s -Iplatform/boot/include platform/linux/rootfs/boot-ok.c -o "$fs/sbin/boot-ok"
    install -m755 platform/linux/rootfs/init "$fs/sbin/init"
    install -m644 "$out/tgpu.ko" "$vendor/lib/modules/"
    install -m644 "$out/fw"/rv32.{bin,p7s} "$vendor/lib/firmware/tgpu/"
    install "$out/tgpu-vec-add" "$out/tgpu-memory-test" "$fs/bin/"
    install -m755 "$out/qwen" "$fs/bin/qwen"
    if [[ ${1:-} == validation ]]; then
        install -m755 "$out"/guest-bin/* "$fs/bin/"
        # LTP reads /proc/config.gz through zcat when checking prerequisites.
        ln -sfn busybox "$fs/bin/zcat"
    fi
    if [[ ${1:-} == bench ]]; then
        install "$out/tgpu-qwen" "$fs/bin/"
    fi
    "${CROSS_COMPILE}gcc" -static -Os -s platform/linux/initramfs/verity.c -o "$out/verity"
    cd "$out"
    bash "$root/platform/boot/stages.sh"
    python3 "$root/platform/images/image.py" system "${IMAGE_VERSION:-1}"
    bash "$root/platform/qemu/virt.sh" dtb
    fdtput -t s virt.dtb /chosen bootargs "console=ttyS0,115200 earlycon=sbi iommu.passthrough=0 iommu.strict=1 panic=-1"
    cp virt.dtb control.dtb
    cp virt.dtb spl.dtb
    # OpenSBI fixes up its own control DT. Hide M-mode interrupt controllers
    # in the separate DT signed for the supervisor kernel as well.
    fdtput -t s virt.dtb /soc/interrupt-controller@24000000 status disabled
    fdtput -t s virt.dtb /soc/interrupt-controller@c000000 status disabled
    cat > init.cpio.list <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
dir /bin 0755 0 0
dir /proc 0755 0 0
dir /sys 0755 0 0
dir /root 0755 0 0
file /bin/busybox $out/busy/busybox 0755 0 0
file /init $root/platform/linux/initramfs/init 0755 0 0
EOF
    cat > vendor.cpio.list <<EOF
file /verity $out/verity 0755 0 0
file /lp.sha256 $out/lp.sha256 0444 0 0
EOF
    kernel/usr/gen_init_cpio init.cpio.list | gzip -n > initrd.gz
    kernel/usr/gen_init_cpio vendor.cpio.list | gzip -n > vendor.gz
    cp "$root/platform/boot/s2/s2.its" .
    python3 "$root/platform/images/image.py" images "${IMAGE_VERSION:-1}"
    cp "$qemu/pc-bios/opensbi-riscv64-generic-fw_dynamic.bin" fw_dynamic.bin
    cp "$root/platform/boot/spl/firmware.its" .
    uboot/tools/mkimage -f firmware.its -k keys -K spl.dtb -r firmware.itb
    python3 "$root/platform/security/tgpu-sign.py" --version "${IMAGE_VERSION:-1}" \
        --lifecycle "${TGPU_LIFECYCLE:-dev}"
    bash "$root/platform/boot/bootrom/build.sh" "$out" "$uboot"
    sha256sum brom.elf otp.bin flash.bin spl.dtb firmware.itb s2-{0,1}.itb control.dtb tgpu.ko fw/rv32.bin boot.img init_boot.img vendor_boot.img dtbo.img vbmeta.img lp.sha256 > SHA256SUMS
)

build_userspace() (
    source platform/env.sh
    local flags=(-std=gnu11 -O2 -Wall -Wextra -pthread -Iuserspace/include)
    "${CROSS_COMPILE}gcc" "${flags[@]}" -c userspace/libtgpu/tgpu.c -o "$out/tgpu.o"
    "${CROSS_COMPILE}ar" rcs "$out/libtgpu.a" "$out/tgpu.o"
    "${CROSS_COMPILE}gcc" "${flags[@]}" -static -s tests/linux/vec_add.c "$out/libtgpu.a" -o "$out/tgpu-vec-add"
    "${CROSS_COMPILE}gcc" "${flags[@]}" -static -s tests/linux/memory.c "$out/libtgpu.a" -o "$out/tgpu-memory-test"
    python3 userspace/qwen/build_vocab.py > "$out/qwen_vocab.inc"
    "${CROSS_COMPILE}gcc" "${flags[@]}" -I"$out" -static -s userspace/qwen/{chat,inference,tokenizer}.c \
        "$out/libtgpu.a" -o "$out/qwen"
)

# Reuse compiled components but sign a separate rootfs and scratch NVMe.
# Never rewrite the normal boot disk or its A/B boot metadata for a benchmark.
benchmark() (
    fetch_avb
    local base=$out
    out="$base/bench"
    mkdir -p "$out"
    for component in avbtool.py host kernel busy uboot qemu fw tgpu.ko; do
        ln -sfn "$base/$component" "$out/$component"
    done
    source platform/env.sh
    build_userspace
    "${CROSS_COMPILE}gcc" -std=gnu11 -O2 -Wall -Wextra -pthread -Iuserspace/include \
        -Iuserspace/qwen -static -s tests/linux/qwen.c userspace/qwen/inference.c \
        "$out/libtgpu.a" -o "$out/tgpu-qwen"
    echo "Signing benchmark image (log: $out/image.log)"
    build_image bench > "$out/image.log" 2>&1
    unset TGPU_TRACE TGPU_CYCLE_TRACE TGPU_QWEN_CARDS
    OUT="$out" exec python3 tests/linux/check.py bench
)

case ${1:-all} in
    sources) sources ;;
    qemu) build_qemu ;;
    qtest) run_qtest ;;
    bench) benchmark ;;
    validation-image) source tests/suites/image.sh ;;
    kernel) build_kernel ;;
    firmware) firmware ;;
    uboot) build_uboot ;;
    busybox) build_busybox ;;
    userspace) build_userspace ;;
    image) firmware; build_userspace; build_image ;;
    test|security|trace) source platform/env.sh; OUT="$out" exec python3 tests/linux/check.py "$1" ;;
    test-chat) OUT="$out" exec python3 -B tests/linux/test_qwen_chat.py ;;
    run) OUT="$out" exec bash platform/qemu/virt.sh ;;
    all) sources; build_qemu; build_kernel; build_uboot; build_busybox; build_userspace; build_image ;;
    *) echo "Unknown target: $1" >&2; exit 2 ;;
esac
