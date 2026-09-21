#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
JOBS=${JOBS:-$(nproc)}
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
mkdir -p "$ROOT/logs"

ensure_qemu_subproject() {
    local name=$1
    local source=$2
    local patch_dir=${3:-}
    local target="$ROOT/camp-rvosgpgpu/subprojects/$name"

    if [ ! -f "$target/meson.build" ]; then
        test -f "$source/meson.build" || {
            echo "ERROR: missing offline QEMU subproject: $name" >&2
            exit 1
        }
        mkdir -p "$target"
        cp -a "$source/." "$target/"
        if [ -n "$patch_dir" ]; then
            cp -a "$patch_dir/." "$target/"
        fi
        printf 'QEMU_SUBPROJECT_RESTORED name=%s source=%s\n' \
            "$name" "$source"
    fi
}

(
    cd "$ROOT/model-assets"
    sha256sum -c SHA256SUMS
)

# Keep the QEMU build offline by restoring compatible subprojects already
# shipped in the quard-star source tree when a source bundle omits them.
ensure_qemu_subproject dtc "$ROOT/quard-star/qemu-8.0.2/dtc"
ensure_qemu_subproject keycodemapdb \
    "$ROOT/quard-star/qemu-8.0.2/ui/keycodemapdb"
ensure_qemu_subproject berkeley-softfloat-3 \
    "$ROOT/quard-star/qemu-8.0.2/tests/fp/berkeley-softfloat-3" \
    "$ROOT/camp-rvosgpgpu/subprojects/packagefiles/berkeley-softfloat-3"
ensure_qemu_subproject berkeley-testfloat-3 \
    "$ROOT/quard-star/qemu-8.0.2/tests/fp/berkeley-testfloat-3" \
    "$ROOT/camp-rvosgpgpu/subprojects/packagefiles/berkeley-testfloat-3"

# Some archive/copy tools turn these subproject header symlinks into empty
# directories.  Materialize the two small shared headers so the source tree
# remains buildable even after such a transport.
for subproject in libvhost-user libvduse; do
    for header in atomic.h compiler.h; do
        target="$ROOT/camp-rvosgpgpu/subprojects/$subproject/include/$header"
        if [ ! -f "$target" ]; then
            cp "$ROOT/camp-rvosgpgpu/include/qemu/$header" "$target"
            printf 'QEMU_SUBPROJECT_HEADER_RESTORED name=%s header=%s\n' \
                "$subproject" "$header"
        fi
    done
done

make -C "$ROOT/camp-rvosgpgpu" -f Makefile.rvosgpgpu build JOBS="$JOBS"
rm -f "$ROOT/logs/gpgpu-qtest.log"
for attempt in 1 2; do
    make -C "$ROOT/camp-rvosgpgpu" -f Makefile.rvosgpgpu test-gpgpu JOBS="$JOBS" |
        tee -a "$ROOT/logs/gpgpu-qtest.log"
    if tail -n 5 "$ROOT/logs/gpgpu-qtest.log" |
        grep -q '17/17 tests passed, score 100/100'; then
        break
    fi
    printf 'GPGPU_QTEST_RETRY attempt=%s\n' "$attempt"
done
grep -q '17/17 tests passed, score 100/100' "$ROOT/logs/gpgpu-qtest.log"

make -C "$ROOT/camp-rvosgpgpu" -f Makefile.rvosgpgpu test-gpgpu-kmd JOBS="$JOBS" |
    tee "$ROOT/logs/gpgpu-kmd-qtest.log"
grep -q 'GPGPU KMD/ABI: 11/11 tests passed' \
    "$ROOT/logs/gpgpu-kmd-qtest.log"

make -C "$ROOT/camp-rvosgpgpu" -f Makefile.rvosgpgpu \
    test-gpgpu-managed JOBS="$JOBS" |
    tee "$ROOT/logs/gpgpu-managed-qtest.log"
grep -q 'GPGPU managed replay: 11/11 tests passed' \
    "$ROOT/logs/gpgpu-managed-qtest.log"

make -C "$ROOT/camp-rvosgpgpu" -f Makefile.rvosgpgpu test-gpgpu-simt JOBS="$JOBS" |
    tee "$ROOT/logs/gpgpu-simt-qtest.log"
grep -q 'GPGPU SIMT scheduler: 21/21 tests passed' \
    "$ROOT/logs/gpgpu-simt-qtest.log"
printf 'GPGPU_SIMT_SCHEDULER_PASS 21/21\n'

(
    cd "$ROOT/quard-star"
    chmod +x build.sh
    SKIP_QEMU_BUILD=1 JOBS="$JOBS" ./build.sh
)

test -x "$ROOT/camp-rvosgpgpu/build/qemu-system-riscv64"
test -f "$ROOT/quard-star/output/fw/fw.bin"
test "$(stat -c %s "$ROOT/quard-star/output/fw/fw.bin")" -eq 33554432
"$ROOT/camp-rvosgpgpu/build/qemu-system-riscv64" -M help |
    grep -E '^quard-star[[:space:]]+RISC-V Quard Star board$'
printf 'RVOSGPGPU_BUILD_PASS qemu=10.2.50 fw=%s\n' \
    "$(stat -c %s "$ROOT/quard-star/output/fw/fw.bin")"
