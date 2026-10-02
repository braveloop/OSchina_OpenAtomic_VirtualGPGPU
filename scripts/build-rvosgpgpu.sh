#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
JOBS=${JOBS:-$(nproc)}
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
mkdir -p "$ROOT/logs"
source "$ROOT/scripts/lib/rvosgpgpu-qemu.sh"

(
    cd "$ROOT/model-assets"
    sha256sum -c SHA256SUMS
)
prepare_qemu_subprojects
build_and_test_qemu

(
    cd "$ROOT/rscvos"
    chmod +x build.sh
    SKIP_QEMU_BUILD=1 JOBS="$JOBS" ./build.sh
)
test -f "$ROOT/rscvos/output/fw/fw.bin"
test "$(stat -c %s "$ROOT/rscvos/output/fw/fw.bin")" -eq 33554432
printf 'RVOSGPGPU_BUILD_PASS qemu=10.2.50 fw=%s\n' \
    "$(stat -c %s "$ROOT/rscvos/output/fw/fw.bin")"
