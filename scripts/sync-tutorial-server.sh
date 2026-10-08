#!/usr/bin/env bash
set -euo pipefail

# Limited one-way sync for the tutorial; all remote source writes are hash-checked.
ROOT=$(cd "$(dirname "$0")/.." && pwd)
REMOTE_HOST=gpgpu-server
REMOTE_ROOT=/home/rdpuser/OSchina_OpenAtomic_VirtualGPGPU
REMOTE_STATE=/home/rdpuser/.local/state/rvosgpgpu
WSL='C:\Progra~1\WSL\wsl.exe'
RSYNC_PATH="$WSL -d Ubuntu-24.04 --exec rsync"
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
