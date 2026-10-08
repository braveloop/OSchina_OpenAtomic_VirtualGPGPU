#!/usr/bin/env bash
set -euo pipefail

# Exact, recoverable managed-source update for formal Trace work while other
# modules in the shared local worktree are still under construction.
ROOT=$(cd "$(dirname "$0")/.." && pwd)
REMOTE_HOST=gpgpu-server
REMOTE_ROOT=/home/rdpuser/OSchina_OpenAtomic_VirtualGPGPU
REMOTE_STATE=/home/rdpuser/.local/state/rvosgpgpu
WSL='C:\Progra~1\WSL\wsl.exe'
RSYNC_PATH="$WSL -d Ubuntu-24.04 --exec rsync"

if [ "$#" -gt 1 ] || { [ "$#" -eq 1 ] && [ "$1" != --sync ]; }; then
    echo 'Usage: scripts/sync-trace-server.sh [--sync]' >&2
    exit 2
fi
cd "$ROOT"
test -d .git
test -d docs/.git
tmp_dir=$(mktemp -d)
trap 'find "$tmp_dir" -depth -delete' EXIT
files="$tmp_dir/files.list"
hashes="$tmp_dir/trace.sha256"
printf '%s\n' \
    GPU_operator_optimized.md \
    Items_tobe_optimized.md \
    docs/移植-P36-统一GPU时间线与Chrome-Perfetto-Trace复现.md \
    scripts/export-gpgpu-trace.py \
    scripts/run-rvosgpgpu.sh \
    scripts/test-export-gpgpu-trace.py \
    tgpgpuos/hw/gpgpu/gpgpu.c \
    tgpgpuos/hw/gpgpu/gpgpu_core.c \
    tgpgpuos/hw/gpgpu/gpgpu_core.h \
    tgpgpuos/hw/gpgpu/gpgpu_trace.c \
    tgpgpuos/hw/gpgpu/gpgpu_trace.h >"$files"
while IFS= read -r path; do
    test -f "$path" && test ! -L "$path" || {
        echo "ERROR: missing or symlinked Trace source: $path" >&2
        exit 1
    }
done <"$files"
tr '\n' '\0' <"$files" | xargs -0 sha256sum -- >"$hashes"
run_id=$(date -u +%Y%m%dT%H%M%SZ)-$$
stage="$REMOTE_STATE/incoming/trace-$run_id"
ssh -o BatchMode=yes "$REMOTE_HOST" "$WSL -d Ubuntu-24.04 --exec bash -s" <<REMOTE
set -euo pipefail
test "\$(id -un)" = rdpuser
test ! -e '$stage'
mkdir -p '$stage'
REMOTE
rsync -ac --no-times --omit-dir-times --files-from="$files" \
    -e 'ssh -o BatchMode=yes' --rsync-path="$RSYNC_PATH" \
    ./ "$REMOTE_HOST:$stage/"
rsync -ac -e 'ssh -o BatchMode=yes' --rsync-path="$RSYNC_PATH" \
    "$hashes" "$REMOTE_HOST:$stage/new.sha256"
after="$tmp_dir/after.sha256"
tr '\n' '\0' <"$files" | xargs -0 sha256sum -- >"$after"
cmp "$hashes" "$after" >/dev/null || {
    echo 'ERROR: local Trace files changed during staging' >&2
    exit 1
}
ssh -o BatchMode=yes "$REMOTE_HOST" "$WSL -d Ubuntu-24.04 --exec bash -s" <<REMOTE
set -euo pipefail
python3 - <<'PY'
from pathlib import Path
import fcntl
import hashlib

root = Path('$REMOTE_ROOT')
state = Path('$REMOTE_STATE')
stage = Path('$stage')
manifest = state / 'managed.sha256'
quarantine = state / 'quarantine' / 'trace-$run_id'
allowed = {
    'GPU_operator_optimized.md', 'Items_tobe_optimized.md',
    'docs/移植-P36-统一GPU时间线与Chrome-Perfetto-Trace复现.md',
    'scripts/export-gpgpu-trace.py', 'scripts/run-rvosgpgpu.sh',
    'scripts/test-export-gpgpu-trace.py',
    'tgpgpuos/hw/gpgpu/gpgpu.c', 'tgpgpuos/hw/gpgpu/gpgpu_core.c',
    'tgpgpuos/hw/gpgpu/gpgpu_core.h',
    'tgpgpuos/hw/gpgpu/gpgpu_trace.c',
    'tgpgpuos/hw/gpgpu/gpgpu_trace.h',
}

def parse(path):
    entries = {}
    for line in path.read_text().splitlines():
        digest, name = line.split('  ', 1)
        if (len(digest) != 64 or not name or name.startswith('/') or
                '..' in Path(name).parts or name in entries):
            raise SystemExit('invalid managed manifest')
        entries[name] = digest
    return entries

def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

with (state / 'operation.lock').open('a+') as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    if not root.is_dir() or root.is_symlink() or not manifest.is_file():
        raise SystemExit('managed remote root unavailable')
    old = parse(manifest)
    new = parse(stage / 'new.sha256')
    if set(new) != allowed:
        raise SystemExit('Trace source allowlist mismatch')
    for name, expected in new.items():
        target = root / name
        staged = stage / name
        if (name not in old or not target.is_file() or
                target.is_symlink() or not staged.is_file() or
                staged.is_symlink() or digest(target) != old[name] or
                digest(staged) != expected):
            raise SystemExit('unmanaged or modified Trace path: ' + name)
        if any(parent.is_symlink() for parent in target.parents
               if parent != root and root in parent.parents):
            raise SystemExit('symlinked Trace parent: ' + name)
    replaced = []
    try:
        for name in sorted(new):
            target = root / name
            backup = quarantine / name
            backup.parent.mkdir(parents=True, exist_ok=True)
            target.rename(backup)
            replaced.append(name)
            (stage / name).rename(target)
        old.update(new)
        candidate = state / 'managed.trace.next'
        candidate.write_text(''.join(
            f'{old[name]}  {name}\n' for name in sorted(old)))
        candidate.replace(manifest)
    except Exception:
        for name in reversed(replaced):
            target = root / name
            if target.exists():
                target.rename(stage / name)
            (quarantine / name).rename(target)
        raise
    for name, expected in new.items():
        if digest(root / name) != expected:
            raise SystemExit('post-sync Trace hash mismatch: ' + name)
    print(f'TRACE SOURCE VERIFY PASS files={len(new)}')
PY
REMOTE
