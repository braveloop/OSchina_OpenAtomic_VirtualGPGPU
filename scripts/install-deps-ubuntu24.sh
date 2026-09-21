#!/usr/bin/env bash
set -euo pipefail
if [ "$(id -u)" -eq 0 ]; then
    SUDO=
else
    SUDO=sudo
fi
$SUDO apt-get update
$SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y \
    build-essential git wget curl ca-certificates rsync file xz-utils \
    python3 python3-venv python3-pip ninja-build meson pkg-config \
    flex bison device-tree-compiler libfdt-dev libglib2.0-dev libpixman-1-dev \
    libslirp-dev libcap-ng-dev libattr1-dev libncurses-dev zlib1g-dev \
    libffi-dev libselinux1-dev gcc-riscv64-unknown-elf \
    binutils-riscv64-unknown-elf
ROOT=$(cd "$(dirname "$0")/.." && pwd)
python3 -m venv "$ROOT/.venv-tokenizer"
"$ROOT/.venv-tokenizer/bin/pip" install --upgrade pip
"$ROOT/.venv-tokenizer/bin/pip" install \
    transformers==4.44.2 tokenizers==0.19.1 \
    huggingface-hub==0.24.7 safetensors==0.4.5
printf 'RVOSGPGPU_DEPENDENCIES_READY ubuntu=%s\n' "$(. /etc/os-release && printf '%s' "$VERSION_ID")"
