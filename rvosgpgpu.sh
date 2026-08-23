#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")" && pwd)
case "${1:-all}" in
    deps)
        exec "$ROOT/install-deps-ubuntu24.sh"
        ;;
    build)
        exec "$ROOT/build-rvosgpgpu.sh"
        ;;
    run)
        exec "$ROOT/run-rvosgpgpu.sh"
        ;;
    all)
        "$ROOT/build-rvosgpgpu.sh"
        exec "$ROOT/run-rvosgpgpu.sh"
        ;;
    *)
        echo "Usage: $0 {deps|build|run|all}" >&2
        exit 2
        ;;
esac
