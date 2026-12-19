# SPDX-License-Identifier: GPL-2.0
# Sourced by tgpu-linux.sh under the normal OUT lock. The validation kernel,
# firmware keys, signed partitions and mutable slot metadata stay separate.
base=$out
out=$base/validation
kernel=$out/kernel
mkdir -p "$out/guest-bin" "$out/test-logs"
for item in qemu/qemu-system-riscv64 uboot/tools/mkimage busy/busybox; do
    if [[ ! -x "$base/$item" ]]; then
        echo "Missing $base/$item. Run make all before guest tests." >&2
        exit 1
    fi
done
fetch_avb
for item in host avbtool.py qemu uboot busy; do
    ln -sfn "$base/$item" "$out/$item"
done
unset TGPU_TRACE TGPU_CYCLE_TRACE TGPU_QWEN_CARDS TGPU_TEST_EMPTY_PORT TGPU_IOMMU_STOP_DELAY_US
export TGPU_LIFECYCLE=dev
cat platform/linux/virt.config tests/suites/kunit.config > "$out/virt.config"
build_kernel "$out/virt.config"
grep -qx 'CONFIG_DRM_TGPU_KUNIT_TEST=y' "$kernel/.config"
grep -qx 'CONFIG_MODULE_SIG_FORCE=y' "$kernel/.config"
build_userspace
(
    source platform/env.sh
    st="$linux/tools/testing/selftests"
    bin="$out/guest-bin"
    make -C "$linux" O="$kernel" -j"$jobs" headers
    make -C "$st/riscv/hwprobe" OUTPUT="$bin" CFLAGS="-I$kernel/usr/include -Os" \
        LDFLAGS="-static -s" "$bin/hwprobe"
    make -C "$st/drivers/tgpu" OUTPUT="$bin" LDFLAGS="-static -s" all
    # A smaller selection after test-all must not inherit stale LTP binaries.
    for case_name in getpid01 mmap01 eventfd01; do
        rm -f -- "$bin/$case_name" "$out/system.dir/bin/$case_name"
        if [[ ${2:-} == ltp ]]; then
            "${CROSS_COMPILE}strip" -o "$bin/$case_name" \
                "$out/ltp-full-20250130/testcases/kernel/syscalls/${case_name%01}/$case_name"
            chmod 755 "$bin/$case_name"
        fi
    done
)
build_image validation
