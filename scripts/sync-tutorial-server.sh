#!/usr/bin/env bash
set -euo pipefail

# Limited one-way sync for the tutorial; all remote source writes are hash-checked.
ROOT=$(cd "$(dirname "$0")/.." && pwd)
REMOTE_HOST=gpgpu-server
REMOTE_ROOT=/home/rdpuser/OSchina_OpenAtomic_VirtualGPGPU
REMOTE_STATE=/home/rdpuser/.local/state/rvosgpgpu
WSL='C:\Progra~1\WSL\wsl.exe'
RSYNC_PATH="$WSL -d Ubuntu-24.04 --exec rsync"

# Publish the chapter catalog and book without touching cumulative program code.
if [ "${1:-}" = --catalog-only ] && [ "$#" -eq 1 ]; then
    cd "$ROOT"
    tmp_dir=$(mktemp -d)
    trap 'find "$tmp_dir" -depth -delete' EXIT
    files="$tmp_dir/catalog-files.list"
    hashes="$tmp_dir/catalog-new.sha256"
    find manuscripts website -type f \
        ! -name '*.pyc' ! -name '*.log' ! -path '*/__pycache__/*' \
        ! -path '*/build/*' | LC_ALL=C sort >"$files"
    printf '%s\n' README.md examples/tutorial/README.md \
        examples/tutorial/stages.json examples/tutorial/build.py \
        scripts/sync-tutorial-server.sh >>"$files"
    LC_ALL=C sort -u -o "$files" "$files"
    while IFS= read -r path; do
        case "$path" in
            manuscripts/*|website/*|README.md|examples/tutorial/README.md|examples/tutorial/stages.json|examples/tutorial/build.py|scripts/sync-tutorial-server.sh) ;;
            *) echo "refusing catalog path: $path" >&2; exit 1 ;;
        esac
        test -f "$path" && test ! -L "$path" || {
            echo "missing or symlinked catalog source: $path" >&2; exit 1;
        }
    done <"$files"
    tr '\n' '\0' <"$files" | xargs -0 sha256sum -- >"$hashes"
    python3 - "$tmp_dir/old-catalog.json" "$tmp_dir/retirements.tsv" <<'PY'
import json
import sys
from pathlib import Path

current = json.loads(Path('examples/tutorial/stages.json').read_text())
chapters = current.pop('chapters')
redirect_catalog = json.loads(Path('website/chapter_redirects.json').read_text())
if (len(chapters) != 62 or
        [c['unit_id'] for c in chapters] !=
        [None if i == 6 else f'{i if i < 6 else i - 1:02d}'
         for i in range(62)]):
    raise SystemExit('invalid local chapter catalog')
if (redirect_catalog.get('version') != 1 or
        len(redirect_catalog.get('redirects', [])) != 55 or
        [entry['new'] for entry in redirect_catalog['redirects']] !=
        [chapter['document'] for chapter in chapters[7:]]):
    raise SystemExit('invalid reviewed redirect catalog')
retire = []
for index, entry in enumerate(redirect_catalog['redirects'], 7):
    expected = str(Path(entry['new']).with_name(
        f'{index-1:02d}-' + Path(entry['new']).name[3:]))
    if set(entry) != {'old', 'new'} or entry['old'] != expected:
        raise SystemExit('redirect path differs from approved chapter shift')
    predecessor = 'manuscripts/' + entry['old']
    successor = 'manuscripts/' + entry['new']
    retire.append((predecessor, successor))
    current['units'][index-1]['document'] = entry['old']
for part in current['parts'][1:]:
    if part is current['parts'][1]:
        part['last'] = '11'
    else:
        part['first'] = f'{int(part["first"])-1:02d}'
        part['last'] = f'{int(part["last"])-1:02d}'
if len(retire) != 55 or len(set(old for old, _ in retire)) != 55:
    raise SystemExit('expected exactly 55 reviewed retirement paths')
Path(sys.argv[1]).write_text(json.dumps(current, ensure_ascii=False, sort_keys=True))
Path(sys.argv[2]).write_text(''.join(f'{old}\t{new}\n' for old, new in retire))
PY
    run_id="$(date -u +%Y%m%dT%H%M%SZ)-$$"
    stage="$REMOTE_STATE/incoming/catalog-$run_id"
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
    rsync -ac -e 'ssh -o BatchMode=yes' --rsync-path="$RSYNC_PATH" \
        "$tmp_dir/old-catalog.json" "$tmp_dir/retirements.tsv" \
        "$REMOTE_HOST:$stage/"
    tr '\n' '\0' <"$files" | xargs -0 sha256sum -- >"$tmp_dir/catalog-after.sha256"
    cmp -s "$hashes" "$tmp_dir/catalog-after.sha256" || {
        echo 'local catalog changed during staging; commit refused' >&2
        exit 1
    }
    ssh -o BatchMode=yes "$REMOTE_HOST" "$WSL -d Ubuntu-24.04 --exec bash -s" <<REMOTE
set -euo pipefail
python3 - <<'PY'
from pathlib import Path
import fcntl
import hashlib
import json
import re

root = Path('$REMOTE_ROOT')
state = Path('$REMOTE_STATE')
stage = Path('$stage')
manifest = state / 'managed.sha256'
quarantine = state / 'quarantine' / 'catalog-$run_id'

def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def parse(path):
    entries = {}
    for line in path.read_text().splitlines():
        value, name = line.split('  ', 1)
        if (not re.fullmatch(r'[0-9a-f]{64}', value) or
                not name or name.startswith('/') or
                '..' in Path(name).parts or Path(name).as_posix() != name or
                name in entries):
            raise SystemExit('invalid managed manifest line')
        entries[name] = value
    return entries

def safe_path(path, base):
    if path.is_symlink() or any(parent.is_symlink() for parent in path.parents
                                if parent != base and base in parent.parents):
        raise SystemExit('symlinked catalog path: ' + str(path))

if (not root.is_dir() or root.is_symlink() or
        not state.is_dir() or state.is_symlink() or
        not stage.is_dir() or stage.is_symlink() or
        not manifest.is_file() or manifest.is_symlink()):
    raise SystemExit('catalog state unavailable')
with (state / 'operation.lock').open('a+') as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    old = parse(manifest)
    new = parse(stage / 'new.sha256')
    before = json.loads((stage / 'old-catalog.json').read_text())
    after = json.loads((stage / 'examples/tutorial/stages.json').read_text())
    remote_catalog = root / 'examples/tutorial/stages.json'
    safe_path(remote_catalog, root)
    if old.get('examples/tutorial/stages.json') != digest(remote_catalog):
        raise SystemExit('remote catalog differs from managed manifest')
    remote_semantics = json.loads(remote_catalog.read_text())
    repeated = remote_semantics == after
    if repeated:
        retired_names = [line.split('\t', 1)[0] for line in
                         (stage / 'retirements.tsv').read_text().splitlines()]
        if len(retired_names) != 55 or any(name in old or (root / name).exists()
                                             for name in retired_names):
            raise SystemExit('repeat catalog retirement state differs')
    elif remote_semantics != before:
        raise SystemExit('remote old catalog differs from local pre-edit semantics')
    retire = {}
    for line in (stage / 'retirements.tsv').read_text().splitlines():
        prior, successor = line.split('\t')
        if (prior in retire or prior == successor or prior in new or
                (prior in old) == repeated or successor not in new or
                not prior.startswith('manuscripts/') or
                not successor.startswith('manuscripts/') or
                '..' in Path(prior).parts or '..' in Path(successor).parts):
            raise SystemExit('invalid catalog retirement: ' + prior)
        retire[prior] = successor
    if len(retire) != 55:
        raise SystemExit('catalog retirement must contain exactly 55 paths')
    allowed = {'README.md', 'examples/tutorial/README.md',
               'examples/tutorial/stages.json', 'examples/tutorial/build.py',
               'scripts/sync-tutorial-server.sh'}
    if not new or not allowed <= set(new):
        raise SystemExit('incomplete catalog allowlist')
    for name, expected in new.items():
        if not (name.startswith(('manuscripts/', 'website/')) or
                name in allowed):
            raise SystemExit('catalog allowlist violation: ' + name)
        target, staged = root / name, stage / name
        safe_path(target, root)
        safe_path(staged, stage)
        if not staged.is_file() or digest(staged) != expected:
            raise SystemExit('staged catalog hash mismatch: ' + name)
        if target.exists():
            if (name not in old or not target.is_file() or
                    digest(target) != old[name]):
                raise SystemExit('unknown or modified remote catalog file: ' + name)
        elif name in old:
            raise SystemExit('managed catalog file missing: ' + name)
    retire_now = {} if repeated else retire
    for name, successor in retire_now.items():
        target = root / name
        safe_path(target, root)
        if not target.is_file() or digest(target) != old[name]:
            raise SystemExit('retired catalog file modified or missing: ' + name)
        if not (stage / successor).is_file():
            raise SystemExit('retirement successor not staged: ' + successor)
    changed = [name for name in new if old.get(name) != new[name]]
    if not changed and not retire_now:
        print(f'CATALOG SOURCE VERIFY PASS files={len(new)} changed=0 retired=0 repeat=1')
        raise SystemExit(0)
    if quarantine.exists() or quarantine.is_symlink():
        raise SystemExit('catalog quarantine collision')
    updated = dict(old)
    for name in retire_now:
        updated.pop(name)
    updated.update(new)
    candidate = state / 'managed.catalog-$run_id.next'
    if candidate.exists() or candidate.is_symlink():
        raise SystemExit('catalog manifest candidate collision')
    candidate.write_text(''.join(f'{updated[name]}  {name}\n'
                                 for name in sorted(updated)))
    operations = sorted(set(changed) | set(retire_now))
    journal = []
    try:
        for name in operations:
            target = root / name
            if target.exists():
                backup = quarantine / name
                backup.parent.mkdir(parents=True, exist_ok=True)
                target.rename(backup)
            journal.append((name, name in new and name in changed))
            if name in changed:
                target.parent.mkdir(parents=True, exist_ok=True)
                (stage / name).rename(target)
        for name in changed:
            if digest(root / name) != new[name]:
                raise SystemExit('post-sync catalog hash mismatch: ' + name)
        for name in retire_now:
            if (root / name).exists():
                raise SystemExit('retired catalog path still present: ' + name)
        candidate.replace(manifest)
    except BaseException:
        for name, installed in reversed(journal):
            target = root / name
            if installed and target.exists():
                staged = stage / name
                staged.parent.mkdir(parents=True, exist_ok=True)
                target.rename(staged)
            backup = quarantine / name
            if backup.exists():
                backup.rename(target)
        if candidate.exists():
            candidate.unlink()
        raise
    print(f'CATALOG SOURCE VERIFY PASS files={len(new)} changed={len(changed)} retired={len(retire_now)}')
PY
REMOTE
    exit 0
fi

# Publish book sources while development and device sources are being edited.
# This branch never retires paths or touches examples/tutorial.
if [ "${1:-}" = --site-only ] && [ "$#" -eq 1 ]; then
    cd "$ROOT"
    test -d manuscripts && test ! -L manuscripts
    test -d website && test ! -L website
    tmp_dir=$(mktemp -d)
    trap 'find "$tmp_dir" -depth -delete' EXIT
    files="$tmp_dir/site-files.list"
    hashes="$tmp_dir/site-new.sha256"
    after="$tmp_dir/site-after.sha256"
    find manuscripts website -type f \
        ! -name '*.pyc' ! -name '*.log' ! -path '*/__pycache__/*' \
        ! -path '*/build/*' | LC_ALL=C sort >"$files"
    printf '%s\n' scripts/sync-tutorial-server.sh >>"$files"
    LC_ALL=C sort -u -o "$files" "$files"
    while IFS= read -r path; do
        case "$path" in
            manuscripts/*|website/*|scripts/sync-tutorial-server.sh) ;;
            *) echo "refusing site path: $path" >&2; exit 1 ;;
        esac
        test -f "$path" && test ! -L "$path" || {
            echo "missing or symlinked site source: $path" >&2; exit 1;
        }
    done <"$files"
    tr '\n' '\0' <"$files" | xargs -0 sha256sum -- >"$hashes"

    # stages.json is not in this allowlist: reject a mixed site/program build.
    local_stages_sha=$(sha256sum examples/tutorial/stages.json | cut -d' ' -f1)
    remote_stages_sha=$(ssh -o BatchMode=yes "$REMOTE_HOST" \
        "$WSL -d Ubuntu-24.04 --exec bash -s" <<REMOTE
set -euo pipefail
python3 - <<'PY'
from pathlib import Path
import hashlib
root = Path('$REMOTE_ROOT')
state = Path('$REMOTE_STATE')
target = root / 'examples/tutorial/stages.json'
manifest = state / 'managed.sha256'
if (not root.is_dir() or root.is_symlink() or not target.is_file() or
        target.is_symlink() or not manifest.is_file() or
        any(p.is_symlink() for p in target.parents if p != root and root in p.parents)):
    raise SystemExit('remote stages.json unavailable or symlinked')
digest = hashlib.sha256(target.read_bytes()).hexdigest()
if not any(line == f'{digest}  examples/tutorial/stages.json'
           for line in manifest.read_text().splitlines()):
    raise SystemExit('remote stages.json differs from managed manifest')
print(digest)
PY
REMOTE
)
    if [ "$local_stages_sha" != "$remote_stages_sha" ]; then
        echo 'local and remote stages.json differ; site-only sync refused' >&2
        exit 1
    fi

    run_id="$(date -u +%Y%m%dT%H%M%SZ)-$$"
    stage="$REMOTE_STATE/incoming/site-$run_id"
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
    tr '\n' '\0' <"$files" | xargs -0 sha256sum -- >"$after"
    cmp "$hashes" "$after" >/dev/null || {
        echo 'site source changed during staging; sync refused' >&2; exit 1;
    }
    if [ "$(sha256sum examples/tutorial/stages.json | cut -d' ' -f1)" != "$local_stages_sha" ]; then
        echo 'local stages.json changed during staging; sync refused' >&2
        exit 1
    fi

    ssh -o BatchMode=yes "$REMOTE_HOST" "$WSL -d Ubuntu-24.04 --exec bash -s" <<REMOTE
set -euo pipefail
python3 - <<'PY'
from pathlib import Path
import fcntl
import hashlib
import re

root = Path('$REMOTE_ROOT')
state = Path('$REMOTE_STATE')
stage = Path('$stage')
manifest = state / 'managed.sha256'
quarantine = state / 'quarantine' / 'site-$run_id'

def parse(path):
    entries = {}
    for line in path.read_text().splitlines():
        parts = line.split('  ', 1)
        if len(parts) != 2:
            raise SystemExit('invalid managed hash line')
        digest, name = parts
        if (not re.fullmatch(r'[0-9a-f]{64}', digest) or
                not name or name.startswith('/') or
                str(Path(name)) != name or '..' in Path(name).parts or
                name in entries):
            raise SystemExit('invalid managed hash entry')
        entries[name] = digest
    return entries

def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def safe_parents(path, base):
    if base.is_symlink() or any(p.is_symlink() for p in path.parents
                                if p != base and base in p.parents):
        raise SystemExit('symlinked parent: ' + str(path))

if (not state.is_dir() or state.is_symlink() or
        (state / 'operation.lock').is_symlink()):
    raise SystemExit('managed site state is symlinked or missing')
with (state / 'operation.lock').open('a+') as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    if (not state.is_dir() or state.is_symlink() or
            not root.is_dir() or root.is_symlink() or
            not stage.is_dir() or stage.is_symlink() or
            not (stage / 'new.sha256').is_file() or
            (stage / 'new.sha256').is_symlink() or
            not manifest.is_file() or manifest.is_symlink()):
        raise SystemExit('managed site state unavailable')
    safe_parents(stage, state)
    safe_parents(quarantine, state)
    old = parse(manifest)
    new = parse(stage / 'new.sha256')
    stages = root / 'examples/tutorial/stages.json'
    safe_parents(stages, root)
    if (not stages.is_file() or stages.is_symlink() or
            old.get('examples/tutorial/stages.json') != '$local_stages_sha' or
            digest(stages) != '$local_stages_sha'):
        raise SystemExit('stages.json changed since site preflight')
    if not new:
        raise SystemExit('empty site allowlist')
    for name, expected in new.items():
        if not (name.startswith('manuscripts/') or
                name.startswith('website/') or
                name == 'scripts/sync-tutorial-server.sh'):
            raise SystemExit('site allowlist violation: ' + name)
        target = root / name
        staged = stage / name
        safe_parents(target, root)
        safe_parents(staged, stage)
        if (not staged.is_file() or staged.is_symlink() or
                digest(staged) != expected):
            raise SystemExit('staged site hash mismatch: ' + name)
        if target.is_symlink():
            raise SystemExit('symlinked remote site target: ' + name)
        if target.exists():
            if (name not in old or not target.is_file() or
                    digest(target) != old[name]):
                raise SystemExit('unknown or modified remote site file: ' + name)
        elif name in old:
            raise SystemExit('managed remote site file missing: ' + name)
    changed = [name for name in sorted(new) if old.get(name) != new[name]]
    installed = []
    candidate = state / 'managed.site-$run_id.next'
    if (candidate.exists() or candidate.is_symlink() or
            quarantine.exists() or quarantine.is_symlink()):
        raise SystemExit('site sync state collision')
    try:
        for name in changed:
            target = root / name
            staged = stage / name
            had_target = target.exists()
            if had_target:
                backup = quarantine / name
                backup.parent.mkdir(parents=True, exist_ok=True)
                target.rename(backup)
            installed.append((name, had_target))
            target.parent.mkdir(parents=True, exist_ok=True)
            staged.rename(target)
        for name in changed:
            if digest(root / name) != new[name]:
                raise SystemExit('post-sync site hash mismatch: ' + name)
        updated = dict(old)
        updated.update(new)
        candidate.write_text(''.join(
            f'{updated[name]}  {name}\n' for name in sorted(updated)))
        candidate.replace(manifest)
    except Exception:
        for name, had_target in reversed(installed):
            target = root / name
            if target.exists():
                target.rename(stage / name)
            if had_target:
                (quarantine / name).rename(target)
        if candidate.exists():
            candidate.unlink()
        raise
    print(f'SITE SOURCE VERIFY PASS files={len(new)} changed={len(changed)}')
PY
REMOTE
    exit 0
fi
if [ "$#" -ne 0 ]; then
    echo 'Usage: scripts/sync-tutorial-server.sh [--site-only|--catalog-only]' >&2
    exit 2
fi

tmp_dir=$(mktemp -d)
trap 'find "$tmp_dir" -depth -delete' EXIT
files="$tmp_dir/files.list"
hashes="$tmp_dir/new.sha256"
retirements="$tmp_dir/retirements.tsv"

cd "$ROOT"
find examples/tutorial manuscripts website -type f \
    ! -name '*.pyc' ! -name '*.log' ! -path '*/__pycache__/*' \
    ! -path '*/build/*' | LC_ALL=C sort >"$files"
printf '%s\n' README.md Items_tobe_optimized.md GPU_operator_optimized.md \
    scripts/run-rvosgpgpu.sh \
    scripts/compare-qwen-hidden.sh \
    scripts/sync-tutorial-server.sh \
    skills/rvosgpgpu-engineering/references/test-failure-ledger.md >>"$files"
LC_ALL=C sort -u -o "$files" "$files"
while IFS= read -r path; do
    case "$path" in
        examples/tutorial/*|manuscripts/*|website/*|README.md|Items_tobe_optimized.md|GPU_operator_optimized.md|scripts/run-rvosgpgpu.sh|scripts/compare-qwen-hidden.sh|scripts/sync-tutorial-server.sh|skills/rvosgpgpu-engineering/references/test-failure-ledger.md) ;;
        *) echo "refusing path: $path" >&2; exit 1 ;;
    esac
    test -f "$path" || { echo "missing source: $path" >&2; exit 1; }
done <"$files"
tr '\n' '\0' <"$files" | xargs -0 sha256sum -- >"$hashes"
printf '%s\n' "${RVOSGPGPU_RETIREMENT_MAP:-}" >"$retirements"
run_id="$(date -u +%Y%m%dT%H%M%SZ)-$$"
stage="$REMOTE_STATE/incoming/tutorial-$run_id"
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
rsync -ac -e 'ssh -o BatchMode=yes' --rsync-path="$RSYNC_PATH" \
    "$retirements" "$REMOTE_HOST:$stage/retirements.tsv"
ssh -o BatchMode=yes "$REMOTE_HOST" "$WSL -d Ubuntu-24.04 --exec bash -s" <<REMOTE
set -euo pipefail
python3 - <<'PY'
from pathlib import Path
import fcntl
import hashlib
import os

root = Path('$REMOTE_ROOT')
state = Path('$REMOTE_STATE')
stage = Path('$stage')
manifest = state / 'managed.sha256'
quarantine = state / 'quarantine' / 'tutorial-$run_id'
assert root.is_dir() and manifest.is_file() and stage.is_dir()

def parse(path):
    entries = {}
    for line in path.read_text().splitlines():
        digest, name = line.split('  ', 1)
        assert len(digest) == 64 and name and not name.startswith('/')
        assert '..' not in Path(name).parts
        entries[name] = digest
    return entries

def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

with (state / 'operation.lock').open('a+') as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    old = parse(manifest)
    new = parse(stage / 'new.sha256')
    retire = {}
    for line in (stage / 'retirements.tsv').read_text().splitlines():
        if not line:
            continue
        names = line.split('\t')
        if len(names) != 2:
            raise SystemExit('invalid retirement pair')
        prior, successor = names
        if (prior in retire or prior == successor or prior in new or
                prior not in old or successor not in new or
                not prior.startswith('examples/tutorial/') or
                not successor.startswith('examples/tutorial/') or
                '..' in Path(prior).parts or '..' in Path(successor).parts):
            raise SystemExit('invalid managed retirement: ' + prior)
        retire[prior] = successor
    if retire:
        roots = {Path(*Path(name).parts[:3]) for name in retire}
        if len(roots) != 1:
            raise SystemExit('retirement paths must have one exact source root')
        retired_root = root / next(iter(roots))
        if not retired_root.is_dir() or retired_root.is_symlink():
            raise SystemExit('retirement source root missing or symlink')
        actual = {str(path.relative_to(root)) for path in retired_root.rglob('*')
                  if path.is_file() or path.is_symlink()}
        if actual != set(retire):
            raise SystemExit('unknown file or missing source in retirement root')
    obsolete = {
        'examples/tutorial/tests/gpu/tlb_permission.S',
        'examples/tutorial/tests/gpu/u29_reduce.S',
        'manuscripts/part-06-copy-pool-engines/25-pitched-copies.md',
        'manuscripts/part-06-copy-pool-engines/26-device-to-device-copy.md',
        'manuscripts/part-06-copy-pool-engines/27-memory-pools.md',
        'manuscripts/part-06-copy-pool-engines/28-stream-ordered-free.md',
        'manuscripts/part-06-copy-pool-engines/29-copy-compute-engines.md',
        'manuscripts/part-07-dependencies-faults/30-cross-engine-dependencies.md',
        'manuscripts/part-07-dependencies-faults/31-managed-address-space.md',
        'manuscripts/part-07-dependencies-faults/32-managed-cpu-fault.md',
        'manuscripts/part-07-dependencies-faults/33-managed-gpu-fault.md',
        'mkdocs.yml',
        'manuscripts/index.md',
        'manuscripts/00-环境准备与学习方法.md',
        'manuscripts/01-用户任务与系统调用.md',
        'manuscripts/02-PCI发现与命令提交.md',
        'manuscripts/03-RV32向量加法.md',
        'manuscripts/04-SIMT分歧与线程通信.md',
        'manuscripts/05-记分牌与延迟隐藏.md',
        'manuscripts/06-内存对象与地址空间.md',
        'manuscripts/07-GPU页表与映射事务.md',
        'manuscripts/08-Runtime与Driver上下文.md',
        'manuscripts/09-页锁定内存与DMA.md',
        'manuscripts/10-异步内存池.md',
        'manuscripts/11-Managed排他所有权.md',
        'manuscripts/12-缺页等待与恢复.md',
        'manuscripts/13-双引擎与流事件.md',
        'manuscripts/14-计算图与间接命令.md',
        'manuscripts/15-六设备通信与故障隔离.md',
        'manuscripts/16-Qwen推理与性能分析.md',
        'examples/tutorial/starter/ch00.c',
        'examples/tutorial/solutions/ch00.c',
        'examples/tutorial/starter/ch01.c',
        'examples/tutorial/solutions/ch01.c',
        'examples/tutorial/starter/ch02.c',
        'examples/tutorial/solutions/ch02.c',
        'examples/tutorial/starter/ch03.c',
        'examples/tutorial/solutions/ch03.c',
        'examples/tutorial/starter/ch04.c',
        'examples/tutorial/solutions/ch04.c',
        'examples/tutorial/starter/ch05.c',
        'examples/tutorial/solutions/ch05.c',
        'examples/tutorial/starter/ch06.c',
        'examples/tutorial/solutions/ch06.c',
        'examples/tutorial/starter/ch07.c',
        'examples/tutorial/solutions/ch07.c',
        'examples/tutorial/starter/ch08.c',
        'examples/tutorial/solutions/ch08.c',
        'examples/tutorial/starter/ch09.c',
        'examples/tutorial/solutions/ch09.c',
        'examples/tutorial/starter/ch10.c',
        'examples/tutorial/solutions/ch10.c',
        'examples/tutorial/starter/ch11.c',
        'examples/tutorial/solutions/ch11.c',
        'examples/tutorial/starter/ch12.c',
        'examples/tutorial/solutions/ch12.c',
        'examples/tutorial/starter/ch13.c',
        'examples/tutorial/solutions/ch13.c',
        'examples/tutorial/starter/ch14.c',
        'examples/tutorial/solutions/ch14.c',
        'examples/tutorial/starter/ch15.c',
        'examples/tutorial/solutions/ch15.c',
        'examples/tutorial/starter/ch16.c',
        'examples/tutorial/solutions/ch16.c',
        'examples/tutorial/chapters.json',
        'examples/tutorial/os-override.mk',
        'examples/tutorial/common/main.c',
        'examples/tutorial/common/helpers.c',
        'manuscripts/chapters/00/implementation.md',
        'manuscripts/chapters/00/mechanism.md',
        'manuscripts/chapters/00/exercise.md',
        'manuscripts/chapters/01/implementation.md',
        'manuscripts/chapters/01/mechanism.md',
        'manuscripts/chapters/01/exercise.md',
        'manuscripts/chapters/02/implementation.md',
        'manuscripts/chapters/02/mechanism.md',
        'manuscripts/chapters/02/exercise.md',
        'manuscripts/chapters/03/implementation.md',
        'manuscripts/chapters/03/mechanism.md',
        'manuscripts/chapters/03/exercise.md',
        'manuscripts/chapters/04/implementation.md',
        'manuscripts/chapters/04/mechanism.md',
        'manuscripts/chapters/04/exercise.md',
        'manuscripts/units/00-boot-contract.md',
        'manuscripts/units/01-pci-enumeration.md',
        'manuscripts/units/02-sv39-vram.md',
        'manuscripts/units/03-ring-dma-irq.md',
        'manuscripts/units/04-rv32-simt.md',
        'manuscripts/units/05-simt-control-flow.md',
        'manuscripts/units/06-cta-shared-barrier.md',
        'manuscripts/units/07-warp-scoreboard.md',
        'manuscripts/units/08-rv32-floating-point.md',
        'manuscripts/chapters/05/mechanism.md',
        'manuscripts/chapters/05/exercise.md',
        'manuscripts/chapters/06/mechanism.md',
        'manuscripts/chapters/06/exercise.md',
        'manuscripts/chapters/07/mechanism.md',
        'manuscripts/chapters/07/exercise.md',
        'manuscripts/chapters/08/mechanism.md',
        'manuscripts/chapters/08/exercise.md',
        'manuscripts/chapters/09/mechanism.md',
        'manuscripts/chapters/09/exercise.md',
        'manuscripts/chapters/10/mechanism.md',
        'manuscripts/chapters/10/exercise.md',
        'manuscripts/chapters/11/mechanism.md',
        'manuscripts/chapters/11/exercise.md',
        'manuscripts/chapters/12/mechanism.md',
        'manuscripts/chapters/12/exercise.md',
        'manuscripts/chapters/13/mechanism.md',
        'manuscripts/chapters/13/exercise.md',
        'manuscripts/chapters/14/mechanism.md',
        'manuscripts/chapters/14/exercise.md',
        'manuscripts/chapters/15/mechanism.md',
        'manuscripts/chapters/15/exercise.md',
        'manuscripts/chapters/16/mechanism.md',
        'manuscripts/chapters/16/exercise.md',
        'manuscripts/appendices/abi-boundaries.md',
        'manuscripts/appendices/source-map.md',
        'manuscripts/appendices/test-evidence.md',
        'manuscripts/appendices/trace-reading.md',
        'manuscripts/appendices/vendor-comparison.md',
        'manuscripts/development/build-site.md',
        'manuscripts/development/writing-guide.md',
        'manuscripts/assets/reading.css',
    }
    tutorial_scope = (lambda name: name.startswith(
        ('examples/tutorial/', 'manuscripts/', 'website/')) or name in {
        'README.md', 'Items_tobe_optimized.md', 'GPU_operator_optimized.md',
        'scripts/run-rvosgpgpu.sh',
        'scripts/compare-qwen-hidden.sh',
        'scripts/sync-tutorial-server.sh',
        'skills/rvosgpgpu-engineering/references/test-failure-ledger.md'})
    missing_managed = {name for name in old if tutorial_scope(name) and name not in new}
    removed = sorted(((set(old) & obsolete) | set(retire)) - set(new))
    unexpected = missing_managed - obsolete - set(retire)
    if unexpected:
        raise SystemExit('refusing unplanned tutorial source removal: ' +
                         ', '.join(sorted(unexpected)[:12]))
    for name, expected in new.items():
        target = root / name
        staged = stage / name
        if not staged.is_file() or digest(staged) != expected:
            raise SystemExit('staged hash mismatch: ' + name)
        if target.exists():
            adopted = (name == 'scripts/compare-qwen-hidden.sh' and
                       name not in old and target.is_file() and
                       digest(target) ==
                       'b88d816ca7605660e31d94c9272cb20ddbf3f44db2c6008f73f448731e188ea1')
            if not adopted and (name not in old or not target.is_file() or
                                digest(target) != old[name]):
                raise SystemExit('unknown or modified remote source: ' + name)
        elif name in old:
            raise SystemExit('managed remote source missing: ' + name)
    for name in removed:
        target = root / name
        if (not target.is_file() or target.is_symlink() or
                any(parent.is_symlink() for parent in target.parents
                    if parent != root and root in parent.parents) or
                digest(target) != old[name]):
            raise SystemExit('obsolete source is modified: ' + name)
        if name in retire:
            successor = root / retire[name]
            if successor.is_symlink() or any(
                    parent.is_symlink() for parent in successor.parents
                    if parent != root and root in parent.parents):
                raise SystemExit('retirement successor has symlink: ' + retire[name])
    for name in [*new, *removed]:
        target = root / name
        if target.exists():
            backup = quarantine / name
            backup.parent.mkdir(parents=True, exist_ok=True)
            target.rename(backup)
        if name in new:
            target.parent.mkdir(parents=True, exist_ok=True)
            (stage / name).rename(target)
    for name in removed:
        old.pop(name)
    if retire:
        retired_root = root / next(iter(roots))
        for directory in sorted((path for path in retired_root.rglob('*')
                                 if path.is_dir()), key=lambda path: len(path.parts),
                                reverse=True):
            directory.rmdir()
        retired_root.rmdir()
    old.update(new)
    candidate = state / 'managed.tutorial.next'
    candidate.write_text(''.join(f'{old[name]}  {name}\n' for name in sorted(old)))
    candidate.replace(manifest)
    for name, expected in new.items():
        if digest(root / name) != expected:
            raise SystemExit('post-sync hash mismatch: ' + name)
    print(f'TUTORIAL SOURCE VERIFY PASS files={len(new)} quarantined={len(removed)}')
PY
REMOTE
