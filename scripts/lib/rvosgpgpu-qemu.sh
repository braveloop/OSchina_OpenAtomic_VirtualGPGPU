#!/usr/bin/env bash

prepare_qemu_subprojects() {
    local name subproject header target
    # Offline dependencies are tracked in the canonical QEMU source tree.
    for name in dtc keycodemapdb berkeley-softfloat-3 berkeley-testfloat-3; do
        test -f "$ROOT/tgpgpuos/subprojects/$name/meson.build" || {
            echo "ERROR: missing tracked QEMU subproject: $name" >&2
            return 1
        }
    done
    # Some transports lose the shared-header links in these two subprojects.
    for subproject in libvhost-user libvduse; do
        for header in atomic.h compiler.h; do
            target="$ROOT/tgpgpuos/subprojects/$subproject/include/$header"
            if [ -d "$target" ]; then rmdir "$target"; fi
            if [ ! -f "$target" ]; then
                mkdir -p "$(dirname "$target")"
                cp "$ROOT/tgpgpuos/include/qemu/$header" "$target"
                printf 'QEMU_SUBPROJECT_HEADER_RESTORED name=%s header=%s\n' \
                    "$subproject" "$header"
            fi
        done
    done
}

build_and_test_qemu() {
    make -C "$ROOT/tgpgpuos" -f Makefile.rvosgpgpu build JOBS="$JOBS"
    rm -f "$ROOT/logs/gpgpu-qtest.log"
    for attempt in 1 2; do
        make -C "$ROOT/tgpgpuos" -f Makefile.rvosgpgpu \
            test-gpgpu JOBS="$JOBS" | tee -a "$ROOT/logs/gpgpu-qtest.log"
        if tail -n 5 "$ROOT/logs/gpgpu-qtest.log" |
            grep -q '17/17 tests passed, score 100/100'; then break; fi
        printf 'GPGPU_QTEST_RETRY attempt=%s\n' "$attempt"
    done
    grep -q '17/17 tests passed, score 100/100' "$ROOT/logs/gpgpu-qtest.log"
    make -C "$ROOT/tgpgpuos" -f Makefile.rvosgpgpu \
        test-gpgpu-kmd JOBS="$JOBS" | tee "$ROOT/logs/gpgpu-kmd-qtest.log"
    grep -q 'GPGPU KMD/ABI: 11/11 tests passed' "$ROOT/logs/gpgpu-kmd-qtest.log"
    make -C "$ROOT/tgpgpuos" -f Makefile.rvosgpgpu \
        test-gpgpu-managed JOBS="$JOBS" | tee "$ROOT/logs/gpgpu-managed-qtest.log"
    grep -q 'GPGPU managed replay: 11/11 tests passed' \
        "$ROOT/logs/gpgpu-managed-qtest.log"
    make -C "$ROOT/tgpgpuos" -f Makefile.rvosgpgpu \
        test-gpgpu-simt JOBS="$JOBS" | tee "$ROOT/logs/gpgpu-simt-qtest.log"
    grep -q 'GPGPU SIMT scheduler: 21/21 tests passed' \
        "$ROOT/logs/gpgpu-simt-qtest.log"
    printf 'GPGPU_SIMT_SCHEDULER_PASS 21/21\n'
    test -x "$ROOT/tgpgpuos/build/qemu-system-riscv64"
    "$ROOT/tgpgpuos/build/qemu-system-riscv64" -M help |
        grep -E '^rscvos[[:space:]]+RISC-V RSCVOS board$'
}
