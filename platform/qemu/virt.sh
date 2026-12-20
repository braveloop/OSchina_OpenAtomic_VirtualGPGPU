#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
out=${OUT:-$root/build/linux-stack}
qemu="$root/qemu-10.2.50"
machine=virt,aia=aplic-imsic,large-pcie-window=on
console=()
stop_delay=${TGPU_IOMMU_STOP_DELAY_US:-0}
if [[ ! $stop_delay =~ ^(0|[1-9][0-9]{0,9})$ ]] || ((stop_delay > 4294967295)); then
    echo "TGPU_IOMMU_STOP_DELAY_US must be a uint32 in decimal" >&2
    exit 2
fi
args=(-m 2G -smp 4 -cpu rv64 -display none -monitor none
      -nodefaults -no-reboot -device "riscv-iommu-pci,addr=1,queue-stop-delay-us=$stop_delay"
      -device pcie-root-port,id=storage,addr=9,chassis=7,slot=7,x-width=4,x-speed=16)
if [[ ${TGPU_TEST_EMPTY_PORT:-0} != 1 ]]; then
    args+=(-drive "if=none,format=raw,id=system,file=${TGPU_NVME:-$out/nvme.img},cache=writethrough"
           -device nvme,drive=system,serial=TGPU001,bus=storage,addr=0)
fi
layout=${TGPU_QWEN_CARDS:-auto}
assets="$root/model-assets"
if [[ ${1:-} == dtb || (${1:-} == batch && $layout == auto) ]]; then
    layout=0
elif [[ $layout == auto ]]; then
    layout=0
    if [[ -s "$assets/qwen2-0.5b-fp32.bin" && -s "$assets/sincos.bin" ]]; then
        layout=both
        for i in {1..5}; do
            if [[ ! -s "$assets/qwen2-0.5b-fp32.card$i.bin" ]]; then
                bash "$root/scripts/model/prepare-qwen-shards.sh"
                break
            fi
        done
    else
        echo 'Qwen weights unavailable. See model-assets/README.md to enable chat.' >&2
    fi
fi
case "$layout" in
    0|1|6|both) ;;
    *) echo 'TGPU_QWEN_CARDS must be auto, 0, 1, 6 or both' >&2; exit 2 ;;
esac
for i in {0..5}; do
    preload=
    case "$layout:$i" in
        1:0|both:0) weights=qwen2-0.5b-fp32.bin ;;
        6:*|both:*) weights=qwen2-0.5b-fp32.card$i.bin ;;
        *) weights= ;;
    esac
    if [[ -n $weights && ${1:-} != dtb ]]; then
        preload=",preload-file=$root/model-assets/$weights,preload-offset=0x10000000"
        preload+=",sincos-file=$root/model-assets/sincos.bin,sincos-offset=0x0f000000"
    fi
    args+=(-device "pcie-root-port,id=rp$i,addr=$((i+3)),chassis=$((i+1)),slot=$((i+1))"
           -device "gpgpu,id=gpu$i,bus=rp$i,addr=0,trace-device-id=$i,vram_size=4294967296$preload")
done
if [[ ${1:-} == dtb ]]; then
    args+=(-serial null -bios none)
    machine+=",dumpdtb=$out/virt.dtb"
else
    if [[ -n ${TGPU_NVME_TRACE:-} ]]; then
        args+=(-trace "enable=pci_nvme_*,file=$TGPU_NVME_TRACE")
    fi
    machine+=",tgpu-se-uart=on,tgpu-otp=${TGPU_OTP:-$out/otp.bin}"
    # First -serial is the interactive AP. The SE port has TX capture only.
    logs=${TGPU_UART_DIR:-$(python3 "$root/platform/qemu/bootlog.py" --new "$out/boot-logs")}
    if [[ ${1:-} == batch ]]; then
        printf 'Boot logs: %s/{se,ap}.log\n' "$logs" >&2
    else
        console=(python3 -B "$root/platform/qemu/console.py" "$logs")
    fi
    logs=${logs//,/,,}  # Escape commas in QEMU option values.
    args+=(-chardev "stdio,id=ap,logfile=$logs/ap.log,logtimestamp=on" -serial chardev:ap
           -chardev "null,id=se,logfile=$logs/se.log,logtimestamp=on" -serial chardev:se)
    args+=(-bios "${TGPU_BROM:-$out/brom.elf}"
           -drive "if=pflash,unit=0,format=raw,readonly=on,file=${TGPU_FLASH:-$out/flash.bin}")
fi
exec "${console[@]}" "$out/qemu/qemu-system-riscv64" -L "$qemu/pc-bios" -M "$machine" "${args[@]}"
