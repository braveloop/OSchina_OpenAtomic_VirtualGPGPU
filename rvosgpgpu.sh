#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")" && pwd)
case "${1:-all}" in
    deps)
        exec "$ROOT/scripts/install-deps-ubuntu24.sh"
        ;;
    build)
        exec "$ROOT/scripts/build-rvosgpgpu.sh"
        ;;
    smoke)
        exec "$ROOT/scripts/smoke-rvosgpgpu.sh"
        ;;
    run)
        exec "$ROOT/scripts/run-rvosgpgpu.sh"
        ;;
    sync)
        shift
        exec "$ROOT/scripts/sync-rvosgpgpu-server.sh" "$@"
        ;;
    all)
        "$ROOT/scripts/build-rvosgpgpu.sh"
        exec "$ROOT/scripts/run-rvosgpgpu.sh"
        ;;
    *)
        echo "Usage: $0 {deps|smoke|build|run|all|sync [--dry-run|--sync|--build|--run|--build-and-run]}" >&2
        exit 2
        ;;
esac
