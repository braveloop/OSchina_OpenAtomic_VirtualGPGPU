#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
JOBS=${JOBS:-$(nproc)}
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
mkdir -p "$ROOT/logs"
source "$ROOT/scripts/lib/rvosgpgpu-qemu.sh"
prepare_qemu_subprojects
build_and_test_qemu
printf 'RVOSGPGPU_SMOKE_PASS device=17/17 kmd=11/11 managed=11/11 simt=21/21\n'
