#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
# The formal runner supplies the GPGPU devices, Qwen assets and headless I/O.
exec "$ROOT/rvosgpgpu.sh" run
