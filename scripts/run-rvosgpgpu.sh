#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
QEMU="$ROOT/camp-rvosgpgpu/build/qemu-system-riscv64"
FW="$ROOT/quard-star/output/fw/fw.bin"
SERIAL="$ROOT/logs/qwen-nihao.serial.log"
TRACE="$ROOT/logs/qwen-nihao.trace.log"
TOKENS="$ROOT/logs/qwen-nihao.tokens.txt"
CHALLENGE_TOKENS="$ROOT/logs/qwen-challenge.tokens.txt"
MODEL="$ROOT/model-assets/qwen2-0.5b-fp32.bin"
SINCOS="$ROOT/model-assets/sincos.bin"
TOKENIZER="$ROOT/model-assets/tokenizer"
EXPECTED='108386 6313 104139 111728 103929 101037 11319 151645'
PASS_MARKER='QWEN CHAT PASS tokens=108386,6313,104139,111728,103929,101037,11319,151645'
MIN_MEM_KIB=${RVOSGPGPU_MIN_MEM_KIB:-$((4 * 1024 * 1024))}
FAST_THREADS=8
WARP_WORKERS=8
RESIDENT_WARPS_PER_SM=8
GLOBAL_MEM_LATENCY_CYCLES=32
TRACE_INTERRUPTS=${RVOSGPGPU_TRACE_INTERRUPTS:-0}
GPU_TRACE=${RVOSGPGPU_TRACE:-0}
DEVICE_COUNT=${RVOSGPGPU_DEVICE_COUNT:-6}

if ! [[ "$DEVICE_COUNT" =~ ^[1-6]$ ]]; then
    echo 'ERROR: RVOSGPGPU_DEVICE_COUNT must be in 1..6' >&2
    exit 1
fi

for required in "$QEMU" "$FW" "$MODEL" "$SINCOS"; do
    test -e "$required" || { echo "ERROR: missing $required; run ./rvosgpgpu.sh build" >&2; exit 1; }
done
awk -v minimum="$MIN_MEM_KIB" \
    '/MemAvailable/ { if ($2 < minimum) exit 1 }' /proc/meminfo || {
    printf 'ERROR: Qwen preload requires at least %s KiB MemAvailable.\n' \
        "$MIN_MEM_KIB" >&2
    exit 1
}
mkdir -p "$ROOT/logs"
: > "$SERIAL"
: > "$TRACE"
GPU_TRACE_DIR=
if [ "$GPU_TRACE" = 1 ]; then
    GPU_TRACE_DIR=$(mktemp -d "$ROOT/logs/gpgpu-trace.XXXXXX")
    export RVOSGPGPU_TRACE_DIR="$GPU_TRACE_DIR"
fi
trace_args=()
if [ "$TRACE_INTERRUPTS" = 1 ]; then
    trace_args=(-d int -D "$TRACE")
fi
device_args=()
for ((ordinal = 0; ordinal < DEVICE_COUNT; ordinal++)); do
    slot=$((ordinal + 1))
    device_args+=(
        -device
        "gpgpu,vram_size=4294967296,addr=${slot}.0,preload-file=$MODEL,preload-offset=268435456,sincos-file=$SINCOS,sincos-offset=251658240,fast_threads=$FAST_THREADS,warp_workers=$WARP_WORKERS,resident_warps_per_sm=$RESIDENT_WARPS_PER_SM,global_mem_latency_cycles=$GLOBAL_MEM_LATENCY_CYCLES"
    )
done
serial_text() {
    local status=0

    tr -d '\000\r' < "$SERIAL" || status=$?
    # grep -q deliberately closes a large serial stream after its first
    # match.  Treat only that expected SIGPIPE as a successful producer exit.
    [ "$status" -eq 0 ] || [ "$status" -eq 141 ]
}
"$QEMU" -M quard-star -m 1G -smp 8 -bios none \
    -drive if=pflash,bus=0,unit=0,format=raw,file="$FW" \
    "${device_args[@]}" -display none \
    -serial "file:$SERIAL" -serial null -serial null \
    -monitor none -parallel none "${trace_args[@]}" &
qemu_pid=$!
cleanup() {
    kill "$qemu_pid" 2>/dev/null || true
    wait "$qemu_pid" 2>/dev/null || true
}
trap cleanup EXIT
deadline=$((SECONDS + ${QWEN_TIMEOUT_SECONDS:-420}))
marker=
while kill -0 "$qemu_pid" 2>/dev/null; do
    marker=$(serial_text |
        grep -E 'QWEN CHAT PASS|panic:|QWEN CHAT MISMATCH' | tail -n 1 || true)
    if [ -n "$marker" ]; then
        break
    fi
    if [ "$SECONDS" -ge "$deadline" ]; then
        echo 'ERROR: timed out waiting for Qwen chat result' >&2
        exit 1
    fi
    sleep 1
done
printf 'QWEN_MARKER=%s\n' "$marker"
test "$marker" = "$PASS_MARKER"
! grep -aq 'panic:' "$SERIAL"
! grep -aq 'Stack overflow' "$SERIAL"
serial_text | grep -Eq '^GPU DMA RECYCLE PASS order=5 zeroed=1$'
if [ "$TRACE_INTERRUPTS" = 1 ]; then
    ! grep -Eq 'desc=[a-z_]*(page|access)_fault' "$TRACE"
fi
grep -aq '^QWEN CHAT START execution=user ' "$SERIAL"
serial_text | grep '^QWEN CHAT TOKEN ' |
    sed -E 's/.* id=([0-9]+) PASS/\1/' |
    tr '\n' ' ' | sed 's/ $/\n/' > "$TOKENS"
test "$(cat "$TOKENS")" = "$EXPECTED"

challenge_deadline=$((SECONDS + ${QWEN_CHALLENGE_TIMEOUT_SECONDS:-360}))
challenge_marker=
until [ -n "$challenge_marker" ]; do
    challenge_marker=$(serial_text |
        grep -E '^QWEN CHALLENGE GENERATED oracle=none count=[1-9][0-9]* eos=1 tokens=' |
        tail -n 1 || true)
    if ! kill -0 "$qemu_pid" 2>/dev/null; then
        echo 'ERROR: QEMU exited before the no-oracle Qwen challenge' >&2
        exit 1
    fi
    if [ "$SECONDS" -ge "$challenge_deadline" ]; then
        echo 'ERROR: timed out waiting for no-oracle Qwen challenge' >&2
        exit 1
    fi
    sleep 1
done
printf 'QWEN_CHALLENGE_MARKER=%s\n' "$challenge_marker"
serial_text | grep '^QWEN CHALLENGE TOKEN ' |
    sed -E 's/.* id=([0-9]+) GENERATED/\1/' |
    tr '\n' ' ' | sed 's/ $/\n/' > "$CHALLENGE_TOKENS"
test -s "$CHALLENGE_TOKENS"
serial_text |
    grep -Eq '^QWEN PERF mode=regression .*decode_tps_milli=[1-9][0-9]* '
serial_text |
    grep -Eq '^QWEN PERF mode=challenge .*decode_tps_milli=[1-9][0-9]* '
serial_text |
    grep -Eq '^QWEN USER PASS execution=user graph_count=1 layers_per_graph=24 nodes_per_graph=219 control_graphs=0 queue_depth=64$'
serial_text |
    grep -Eq '^QWEN GRAPH mode=regression execution=user .*saved=[1-9][0-9]* .*waits=[1-9][0-9]*$'

if [ -r "/proc/$qemu_pid/status" ]; then
    memory_metrics=$(awk '
        /^(VmHWM|VmRSS|RssAnon|RssFile|VmSwap):/ {
            values[$1] = $2
        }
        END {
            printf "peak_kib=%s rss_kib=%s anon_kib=%s file_kib=%s swap_kib=%s", \
                values["VmHWM:"], values["VmRSS:"], values["RssAnon:"], \
                values["RssFile:"], values["VmSwap:"]
        }
    ' "/proc/$qemu_pid/status")
    printf 'RVOSGPGPU_MEMORY guest=1G fast_threads=%s warp_workers=%s resident_warps_per_sm=%s global_mem_latency_cycles=%s %s\n' \
        "$FAST_THREADS" "$WARP_WORKERS" "$RESIDENT_WARPS_PER_SM" \
        "$GLOBAL_MEM_LATENCY_CYCLES" "$memory_metrics"
fi
sched_deadline=$((SECONDS + 15))
until serial_text |
    grep -Eq '^GPUWAIT USER PASS status=0$'; do
    if [ "$SECONDS" -ge "$sched_deadline" ]; then
        echo 'ERROR: timed out waiting for scheduler GPU wakeup gate' >&2
        exit 1
    fi
    sleep 1
done
umd_deadline=$((SECONDS + 15))
until serial_text |
    grep -Eq '^GPU UMD PASS abi=14 vram=0*100000000 stream=[0-9a-f]+ event_query=(0|1) elements=32 value=32$'; do
    if grep -aq '^GPU UMD FAIL' "$SERIAL"; then
        echo 'ERROR: RVOS UMD end-to-end test failed' >&2
        exit 1
    fi
    if [ "$SECONDS" -ge "$umd_deadline" ]; then
        echo 'ERROR: timed out waiting for RVOS UMD gate' >&2
        exit 1
    fi
    sleep 1
done
if [ "$DEVICE_COUNT" -gt 1 ]; then
    serial_text |
        grep -Eq "^TGPU HOST STAGED PASS pairs=$((DEVICE_COUNT * (DEVICE_COUNT - 1))) transport=pinned-d2h-h2d bytes=4 boundary=65537-allpairs invalid=allpairs readonly=allpairs unmap=allpairs free=allpairs cancel=verified pool=busy reset=both-stale-allpairs fault=aborted$"
fi
cuda_facade_deadline=$((SECONDS + 60))
until serial_text |
    grep -Eq '^TGPU CONTEXT PASS cold=0 regular=stack-set-push-pop runtime=adopts-driver-current-revives-primary primary=same-handle-no-push-release-no-pop-reset epoch=[1-9][0-9]*$'; do
    if grep -aq '^TGPU CUDA FACADE FAIL' "$SERIAL"; then
        echo 'ERROR: tgpu context lifecycle test failed' >&2
        exit 1
    fi
    if [ "$SECONDS" -ge "$cuda_facade_deadline" ]; then
        echo 'ERROR: timed out waiting for tgpu context lifecycle gate' >&2
        exit 1
    fi
    sleep 1
done
until serial_text |
    grep -Eq '^TGPU DUAL ENGINE WORKLOAD PASS rv32_grid=32768 copy_bytes=8388608 values=verified$'; do
    if grep -aq '^TGPU CUDA FACADE FAIL' "$SERIAL"; then
        echo 'ERROR: tgpu dual-engine workload failed' >&2
        exit 1
    fi
    if [ "$SECONDS" -ge "$cuda_facade_deadline" ]; then
        echo 'ERROR: timed out waiting for tgpu dual-engine workload gate' >&2
        exit 1
    fi
    sleep 1
done
until serial_text |
    grep -Eq '^TGPU HOST FAST WORKLOAD PASS rows=32 inner=1024 columns=2048 copy_bytes=8388608 values=verified$'; do
    if grep -aq '^TGPU CUDA FACADE FAIL' "$SERIAL"; then
        echo 'ERROR: tgpu Host Fast/Copy workload failed' >&2
        exit 1
    fi
    if [ "$SECONDS" -ge "$cuda_facade_deadline" ]; then
        echo 'ERROR: timed out waiting for tgpu Host Fast/Copy workload gate' >&2
        exit 1
    fi
    sleep 1
done
until serial_text |
    grep -Eq '^TGPU CUDA FACADE PASS uapi=17 streams=1 vm_fence=[0-9a-f]+ generation=[1-9][0-9]* async_bytes=280 async_query=(0|1) 2d=13x4 grid=1x1x1 block=32x1x1 event_ms_bits=[1-9a-f][0-9a-f]* graph=6x2 value=32 managed_faults=2/3 migrations=2/2$'; do
    if grep -aq '^TGPU CUDA FACADE FAIL' "$SERIAL"; then
        echo 'ERROR: tgpu CUDA-style facade test failed' >&2
        exit 1
    fi
    if [ "$SECONDS" -ge "$cuda_facade_deadline" ]; then
        echo 'ERROR: timed out waiting for tgpu CUDA-style facade gate' >&2
        exit 1
    fi
    sleep 1
done
serial_text |
    grep -Eq '^TGPU MEMPOOL PASS default=[0-9a-f]+ custom=[0-9a-f]+ same_stream=1 event_reuse=1 policy_split=1 reserved_high=[1-9][0-9]* used_high=[1-9][0-9]* capture_reject=1 graph_busy=1 zero_noop=1 attr_validation=1 unsupported_free=1$'
if [ "$DEVICE_COUNT" -gt 1 ]; then
    serial_text |
        grep -Eq "^TGPU MULTIGPU PASS count=$DEVICE_COUNT switch=all-reverse-0 gpuva=[0-9a-f]+ values=verified inflight=$DEVICE_COUNT isolation=memory-fence-irq-managed-pool-graph$"
fi
if [ "$DEVICE_COUNT" = 6 ]; then
    serial_text |
        grep -Eq '^GPU MULTI RESET PASS target=1 devices=6 survivors=5$'
    serial_text |
        grep -Eq '^GPU SHARED IRQ PASS pairs=0/4,1/5 lines=15,16 ack=all$'
fi
serial_text |
    grep -Eq '^TGPU GRAPH PERF rounds=8 nodes=12 ordinary_submit_us=[1-9][0-9]* graph_submit_us=[1-9][0-9]* submit_speedup_milli=[1-9][0-9]*$'
serial_text | grep '^TGPU GRAPH PERF '
serial_text |
    grep -Eq '^GPUVA RANDOM PASS operations=100000 .*nodes=1 reuse=0*40000000$'
serial_text |
    grep -Eq '^GPU VM_BIND PASS batches=0*5 publishes=0*5 range_inv=0*5 pt_pages=2 reuse=0*40000000$'
serial_text |
    grep -Eq '^GPUVM DESTROY PASS context=1 pt_pages=0 bos=0 vmas=0$'
serial_text |
    grep -Eq '^GPU SCHED WAIT PASS seq=[0-9a-f]+ blocks=0*[1-9a-f][0-9a-f]* wakes=0*[1-9a-f][0-9a-f]* switches=0*[1-9a-f][0-9a-f]*$'
serial_text |
    grep -Eq '^PLIC GPU IRQ PASS ordinal=0 irq=15 context=1 '
serial_text |
    grep -Eq '^GPU PLIC IRQ PASS .*error=0+ .*spurious=0+$'
serial_text |
    grep -Eq '^GPU RAS PASS .*old_generation=1 new_generation=2 old_fence=-4 '
printf 'RVOS_OUTPUT_IDS=%s\n' "$(cat "$TOKENS")"
if [ ! -x "$ROOT/.venv-tokenizer/bin/python" ] || [ ! -d "$TOKENIZER" ]; then
    echo 'ERROR: local tokenizer unavailable; refusing to print hard-coded text' >&2
    exit 1
fi
"$ROOT/.venv-tokenizer/bin/python" - "$TOKENS" "$CHALLENGE_TOKENS" "$TOKENIZER" <<'PY'
import sys
from pathlib import Path
from transformers import AutoTokenizer
ids = [int(value) for value in Path(sys.argv[1]).read_text().split()]
challenge_ids = [int(value) for value in Path(sys.argv[2]).read_text().split()]
tokenizer = AutoTokenizer.from_pretrained(sys.argv[3], local_files_only=True)
print("RVOS_OUTPUT_TEXT=" + tokenizer.decode(ids, skip_special_tokens=True))
print("RVOS_CHALLENGE_TEXT=" +
      tokenizer.decode(challenge_ids, skip_special_tokens=True))
PY
printf 'RVOSGPGPU_KMD_PASS plic=claim-ack-complete ras=hang-reset-generation perf=gated-mlp-counters scheduler=multiwaiter-irq-wake gpuva=interval-tree vm_bind=atomic-range-invalidate umd=context-memory-stream-event spurious=0\n'
printf 'RVOSGPGPU_RUN_PASS devices=%s qtest=17/17 kmd=11/11 gpuva_random=100000 vm_bind=5/5 qwen_tokens=8 challenge=generated faults=0\n' \
    "$DEVICE_COUNT"
if [ "$GPU_TRACE" = 1 ]; then
    kill -TERM "$qemu_pid"
    wait "$qemu_pid"
    trap - EXIT
    "$ROOT/scripts/export-gpgpu-trace.py" \
        "$GPU_TRACE_DIR"/gpgpu-trace-device-*.ndjson \
        -o "$GPU_TRACE_DIR/gpgpu-trace.json" \
        --expect-devices "$DEVICE_COUNT" --require-lossless \
        --require-complete --require-rv32-copy-overlap \
        --require-host-fast-copy-overlap
    printf 'GPU_TRACE_PATH=%s\n' "$GPU_TRACE_DIR/gpgpu-trace.json"
fi
