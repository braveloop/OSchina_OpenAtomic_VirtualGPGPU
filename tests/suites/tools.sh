#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"
out=$(realpath -m "${OUT:-$root/build/linux-stack}")
work="$out/validation"
dist="$out/dist"
mkdir -p "$work" "$dist"
jobs=${JOBS:-8}

download() {
    local url=$1 file=$2 sha=$3
    if [[ ! -f "$dist/$file" ]]; then
        curl -fsSL --retry 3 --retry-all-errors --connect-timeout 20 --max-time 600 \
            "$url" -o "$dist/$file.part"
        echo "$sha  $dist/$file.part" | sha256sum -c -
        mv "$dist/$file.part" "$dist/$file"
    fi
    echo "$sha  $dist/$file" | sha256sum -c -
}

ltp() (
    source platform/env.sh
    local name=ltp-full-20250130
    download "https://github.com/linux-test-project/ltp/releases/download/20250130/$name.tar.xz" \
        "$name.tar.xz" 02e4ec326be54c3fd92968229a468c02c665d168a8a673edc38a891f7395ae10
    if [[ ! -e "$work/$name/configure" ]]; then
        tar -xf "$dist/$name.tar.xz" -C "$work"
    fi
    cd "$work/$name"
    # Do not report the parent VirtualGPGPU git tag as the LTP release.
    export GIT_CEILING_DIRECTORIES="$work"
    if [[ ! -f .tgpu-configured ]] || [[ $(<.tgpu-configured) != "$CROSS_COMPILE" ]]; then
        # Static glibc exposes an internal clone3 symbol without a public
        # clone_args declaration. Use LTP's own syscall wrapper in that case.
        ac_cv_func_clone3=no ./configure --host="${CROSS_COMPILE%-}" \
            --disable-metadata --without-python --without-numa LDFLAGS=-static
        echo "$CROSS_COMPILE" >.tgpu-configured
    fi
    # Generate the header before make compares its timestamp with tst_test.o.
    make -C lib gen_version
    make -C lib -j"$jobs"
    for name in getpid mmap eventfd; do
        make -C "testcases/kernel/syscalls/$name" -W "${name}01.c" "${name}01"
    done
)

uboot_tests() (
    source platform/env.sh
    export ARCH=sandbox CROSS_COMPILE= PYTHONDONTWRITEBYTECODE=1
    local sb="$work/uboot-sandbox" py="$work/venv" src="$root/u-boot-2025.10"
    local req="$src/test/py/requirements.txt"
    if [[ ! -x "$py/bin/python" ]]; then
        python3 -m venv "$py"
    fi
    if ! cmp -s "$req" "$py/installed.txt"; then
        "$py/bin/python" -m pip install --disable-pip-version-check -r "$req"
        cp "$req" "$py/installed.txt"
    fi
    if [[ ! -f "$sb/.config" ]]; then
        make -C "$src" O="$sb" sandbox_defconfig
        linux-6.18/scripts/config --file "$sb/.config" -d SANDBOX_SDL \
            -d TOOLS_MKEFICAPSULE -d TOOLS_MKFWUMDATA \
            -d EFI_CAPSULE_AUTHENTICATE -d EFI_CAPSULE_ON_DISK
        make -C "$src" O="$sb" olddefconfig
    fi
    make -C "$src" O="$sb" -j"$jobs" u-boot tools dtbs
    cd "$src/test/py"
    "$py/bin/python" -m pytest tests/test_dm.py::test_dm_compat \
        tests/test_fit_mkimage_validate.py tests/test_fit_hashes.py \
        -q -p no:cacheprovider --bd sandbox --build-dir "$sb" \
        --result-dir "$sb/results" --persistent-data-dir "$sb/data" \
        --junitxml="$sb/pytest.xml"
    python3 - "$sb/pytest.xml" <<'PY'
import sys
from xml.etree import ElementTree
cases = ElementTree.parse(sys.argv[1]).findall(".//testcase")
if len(cases) < 4 or any(c.find("skipped") is not None for c in cases):
    sys.exit("Incomplete U-Boot coverage. Check dtc, fdtget and fdtput.")
PY
)

igt() (
    local include lib
    if [[ -n ${IGT_INCLUDE:-} && -n ${IGT_LIB:-} ]]; then
        include=$IGT_INCLUDE
        lib=$IGT_LIB
    else
        if [[ $(uname -m) != x86_64 ]]; then
            echo "Set IGT_INCLUDE (igt_core.h) and IGT_LIB (libigt.so) on this host."
            exit 1
        fi
        local deb=https://deb.debian.org/debian/pool/main
        local src=intel-gpu-tools_2.0.orig.tar.xz
        local pkg=intel-gpu-tools_2.0-1_amd64.deb
        local drm=libdrm-nouveau2_2.4.124-2_amd64.deb
        download "$deb/i/intel-gpu-tools/$src" "$src" ab060a2652509e3bbaeb19d8b227c3b063074c9a905a37508830360435d2bb8f
        download "$deb/i/intel-gpu-tools/$pkg" "$pkg" 419f9c9fe7978d01700d71a0ef1b4544b979daf9ee1aa72838169a21e3aa2fe1
        download "$deb/libd/libdrm/$drm" "$drm" 634dcb46487fb2ca267850261291463845ada90b81d16a926ca40d333ce57180
        include="$work/igt-gpu-tools-2.0/lib"
        lib="$work/igt/usr/lib/x86_64-linux-gnu"
        tar -xf "$dist/$src" -C "$work" igt-gpu-tools-2.0/lib/igt_core.h
        dpkg-deb -x "$dist/$pkg" "$work/igt"
        dpkg-deb -x "$dist/$drm" "$work/igt"
    fi
    cc -Wall -Wextra -isystem "$include" tests/suites/tgpu_igt.c \
        -L"$lib" -Wl,-rpath-link,"$lib" -ligt -o "$work/tgpu-igt"
    export LD_LIBRARY_PATH="$lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    OUT="$work" "$work/tgpu-igt"
)

case "$1" in
    igt) igt ;;
    ltp) ltp ;;
    uboot) uboot_tests ;;
    *) exit 2 ;;
esac
