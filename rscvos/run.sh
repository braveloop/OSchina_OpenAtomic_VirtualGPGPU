SHELL_FOLDER=$(cd "$(dirname "$0")";pwd)
DEFAULT_VC="960x960"
MODEL_CLOCK_HZ=${RVOSGPGPU_MODEL_CLOCK_HZ:-1000000000}
if ! [[ "$MODEL_CLOCK_HZ" =~ ^[1-9][0-9]{0,9}$ ]] ||
   (( MODEL_CLOCK_HZ > 4294967295 )); then
    echo 'ERROR: RVOSGPGPU_MODEL_CLOCK_HZ must be in 1..4294967295' >&2
    exit 1
fi
printf 'RVOSGPGPU_MODEL_CLOCK cpu_model_hz=%s gpu_model_hz=%s timer_timebase_hz=10000000\n' \
    "$MODEL_CLOCK_HZ" "$MODEL_CLOCK_HZ"

$SHELL_FOLDER/output/qemu/bin/qemu-system-riscv64 \
-M "rscvos,iommu=on,model-clock-hz=$MODEL_CLOCK_HZ" \
-m 1G \
-smp 8 \
-bios none \
-drive if=pflash,bus=0,unit=0,format=raw,file=$SHELL_FOLDER/output/fw/fw.bin \
-d in_asm -D qemu.log \
--serial vc:$DEFAULT_VC --serial vc:$DEFAULT_VC --serial vc:$DEFAULT_VC --monitor vc:$DEFAULT_VC --parallel none \
#-s -S
#-nographic --parallel none \

