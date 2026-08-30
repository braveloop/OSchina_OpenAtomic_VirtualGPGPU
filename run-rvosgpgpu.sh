#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")" && pwd)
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
FAST_THREADS=${RVOSGPGPU_FAST_THREADS:-4}
WARP_WORKERS=${RVOSGPGPU_WARP_WORKERS:-4}

case "$FAST_THREADS" in
    1|4|8|16) ;;
    *)
        printf 'ERROR: RVOSGPGPU_FAST_THREADS must be 1, 4, 8, or 16 (got %s).\n' \
            "$FAST_THREADS" >&2
        exit 1
        ;;
esac

case "$WARP_WORKERS" in
    1|2|4) ;;
    *)
        printf 'ERROR: RVOSGPGPU_WARP_WORKERS must be 1, 2, or 4 (got %s).\n' \
            "$WARP_WORKERS" >&2
        exit 1
        ;;
esac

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
DEVICE="gpgpu,vram_size=4294967296,addr=1.0,preload-file=$MODEL,preload-offset=268435456,sincos-file=$SINCOS,sincos-offset=251658240,fast_threads=$FAST_THREADS,warp_workers=$WARP_WORKERS"
"$QEMU" -M quard-star -m 1G -smp 8 -bios none \
    -drive if=pflash,bus=0,unit=0,format=raw,file="$FW" \
    -device "$DEVICE" -display none \
    -serial "file:$SERIAL" -serial null -serial null \
    -monitor none -parallel none -d int -D "$TRACE" &
qemu_pid=$!
cleanup() {
    kill "$qemu_pid" 2>/dev/null || true
    wait "$qemu_pid" 2>/dev/null || true
}
trap cleanup EXIT
deadline=$((SECONDS + ${QWEN_TIMEOUT_SECONDS:-420}))
marker=
while kill -0 "$qemu_pid" 2>/dev/null; do
    marker=$(tr -d '\r' < "$SERIAL" |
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
! grep -q 'panic:' "$SERIAL"
! grep -Eq 'desc=[a-z_]*(page|access)_fault' "$TRACE"
tr -d '\r' < "$SERIAL" | grep '^QWEN CHAT TOKEN ' |
    sed -E 's/.* id=([0-9]+) PASS/\1/' |
    tr '\n' ' ' | sed 's/ $/\n/' > "$TOKENS"
test "$(cat "$TOKENS")" = "$EXPECTED"

post_deadline=$((SECONDS + 5))
until tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU STATS .*generation=2 resets=1 .*spurious=0+$'; do
    if [ "$SECONDS" -ge "$post_deadline" ]; then
        echo 'ERROR: timed out waiting for final GPU RAS/IRQ statistics' >&2
        exit 1
    fi
    sleep 1
done
challenge_deadline=$((SECONDS + ${QWEN_CHALLENGE_TIMEOUT_SECONDS:-240}))
challenge_marker=
until [ -n "$challenge_marker" ]; do
    challenge_marker=$(tr -d '\r' < "$SERIAL" |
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
tr -d '\r' < "$SERIAL" | grep '^QWEN CHALLENGE TOKEN ' |
    sed -E 's/.* id=([0-9]+) GENERATED/\1/' |
    tr '\n' ' ' | sed 's/ $/\n/' > "$CHALLENGE_TOKENS"
test -s "$CHALLENGE_TOKENS"
grep -Eq '^QWEN PERF mode=regression .*decode_tps_milli=[1-9][0-9]* ' "$SERIAL"
grep -Eq '^QWEN PERF mode=challenge .*decode_tps_milli=[1-9][0-9]* ' "$SERIAL"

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
    printf 'RVOSGPGPU_MEMORY guest=1G fast_threads=%s warp_workers=%s %s\n' \
        "$FAST_THREADS" "$WARP_WORKERS" "$memory_metrics"
fi
sched_deadline=$((SECONDS + 15))
until tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPUWAIT USER PASS status=0$'; do
    if [ "$SECONDS" -ge "$sched_deadline" ]; then
        echo 'ERROR: timed out waiting for scheduler GPU wakeup gate' >&2
        exit 1
    fi
    sleep 1
done
umd_deadline=$((SECONDS + 15))
until tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU UMD PASS abi=7 vram=0*100000000 stream=[0-9a-f]+ event_query=(0|1) elements=32 value=32$'; do
    if grep -q '^GPU UMD FAIL' "$SERIAL"; then
        echo 'ERROR: RVOS UMD end-to-end test failed' >&2
        exit 1
    fi
    if [ "$SECONDS" -ge "$umd_deadline" ]; then
        echo 'ERROR: timed out waiting for RVOS UMD gate' >&2
        exit 1
    fi
    sleep 1
done
cuda_facade_deadline=$((SECONDS + 15))
until tr -d '\r' < "$SERIAL" |
    grep -Eq '^TGPU CUDA FACADE PASS uapi=7 streams=1 vm_fence=[0-9a-f]+ generation=[1-9][0-9]* async_bytes=280 async_query=(0|1) 2d=13x4 grid=1x1x1 block=32x1x1 event_ms_bits=[1-9a-f][0-9a-f]* value=32$'; do
    if grep -q '^TGPU CUDA FACADE FAIL' "$SERIAL"; then
        echo 'ERROR: tgpu CUDA-style facade test failed' >&2
        exit 1
    fi
    if [ "$SECONDS" -ge "$cuda_facade_deadline" ]; then
        echo 'ERROR: timed out waiting for tgpu CUDA-style facade gate' >&2
        exit 1
    fi
    sleep 1
done
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPUVA RANDOM PASS operations=100000 .*nodes=1 reuse=0*40000000$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU VM_BIND PASS batches=0*5 publishes=0*5 range_inv=0*5 pt_pages=2 reuse=0*40000000$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPUVM DESTROY PASS context=1 pt_pages=0 bos=0 vmas=0$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU SCHED WAIT PASS seq=[0-9a-f]+ blocks=0*[1-9a-f][0-9a-f]* wakes=0*[1-9a-f][0-9a-f]* switches=0*[1-9a-f][0-9a-f]*$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^PLIC GPU IRQ PASS irq=15 context=1 '
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU PLIC IRQ PASS .*error=0+ .*spurious=0+$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU RAS PASS .*old_generation=1 new_generation=2 old_fence=-4 '
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU STATS .*failed=0*1 abandoned=0*1 .*generation=2 resets=1 .*irq_error=0+ .*spurious=0+$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU STATS .*submitted=0*1a0b completed=0*1a0a '
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU PERF .*commands=0*1a0a fast=0*19bc rv32=0*4e .*errors=0+ .*mlp_fused=0*288 vram_saved=0*3018000 tlb_hit=0*[1-9a-f][0-9a-f]* tlb_miss=0*[1-9a-f][0-9a-f]* walk=0*[1-9a-f][0-9a-f]* vm_fault=0+$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU FAST MAP hit=0*8b39 miss=0*194 invalidated=0+ entries=404$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU FAST OP name=rmsnorm calls=0*52b .*weight_bytes=0*485a00 write_bytes=0*485a00$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU FAST OP name=qkv calls=0*288 .*weight_bytes=0*9fa59000 write_bytes=0*2d9000$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU FAST OP name=rope calls=0*510 .*weight_bytes=0+ write_bytes=0*288000$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU FAST OP name=attention calls=0*288 .*weight_bytes=0+ write_bytes=0*3ab180$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU FAST OP name=o_proj calls=0*288 .*weight_bytes=0*7c080000 write_bytes=0*237000$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU FAST OP name=gated_mlp calls=0*288 .*weight_bytes=0*542a00000 write_bytes=0*c06000$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU FAST OP name=down_proj calls=0*288 .*weight_bytes=0*2a1500000 write_bytes=0*237000$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU FAST OP name=lm_head calls=0*1b .*weight_bytes=0*36c570000 write_bytes=0*fa6200$'
tr -d '\r' < "$SERIAL" |
    grep -Eq '^GPU FAST OP name=argmax calls=0*1b .*weight_bytes=0+ write_bytes=0*6c$'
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
printf 'RVOSGPGPU_RUN_PASS qtest=17/17 kmd=11/11 gpuva_random=100000 vm_bind=5/5 qwen_tokens=8 challenge=generated faults=0\n'
