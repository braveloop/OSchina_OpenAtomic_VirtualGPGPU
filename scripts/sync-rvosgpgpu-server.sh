#!/usr/bin/env bash
set -euo pipefail

# One-way source synchronization. Git and commits exist only in LOCAL_ROOT;
# the remote tree is deliberately metadata-free and is only for build/run work.
LOCAL_ROOT=/home/brave/OSchina_OpenAtomic_VirtualGPGPU
REMOTE_HOST=gpgpu-server
REMOTE_ROOT=/home/rdpuser/OSchina_OpenAtomic_VirtualGPGPU
REMOTE_STATE=/home/rdpuser/.local/state/rvosgpgpu
REMOTE_LOCK="$REMOTE_STATE/operation.lock"
WSL='C:\Progra~1\WSL\wsl.exe'
SSH=(ssh -o BatchMode=yes -o ConnectTimeout=10 "$REMOTE_HOST")
RSYNC_SHELL='ssh -o BatchMode=yes -o ConnectTimeout=10'
RSYNC_PATH="$WSL -d Ubuntu-24.04 --exec flock $REMOTE_LOCK rsync"
BUILD_JOBS=${RVOSGPGPU_BUILD_JOBS:-4}
RUN_TRACE=${RVOSGPGPU_TRACE:-0}
RUN_DIAGNOSTIC=${RVOSGPGPU_QWEN_DIAGNOSTIC:-0}
RUN_LABEL=${RVOSGPGPU_RUN_LABEL:-}
RUN_DEVICES=${RVOSGPGPU_DEVICE_COUNT:-6}
RUN_MODEL_CLOCK_HZ=${RVOSGPGPU_MODEL_CLOCK_HZ:-1000000000}

usage() {
    printf 'Usage: %s [--dry-run|--sync|--build|--run|--build-and-run]\n' "${0##*/}"
    printf '%s\n' 'Build/run modes synchronize first. Dry-run creates only the external state directories/lock, not the project tree.'
}

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

[[ "$BUILD_JOBS" =~ ^[1-9][0-9]*$ ]] ||
    die 'RVOSGPGPU_BUILD_JOBS must be a positive integer'
[[ "$RUN_TRACE" =~ ^[01]$ ]] ||
    die 'RVOSGPGPU_TRACE must be 0 or 1'
[[ "$RUN_DIAGNOSTIC" =~ ^[01]$ ]] ||
    die 'RVOSGPGPU_QWEN_DIAGNOSTIC must be 0 or 1'
[[ -z "$RUN_LABEL" || "$RUN_LABEL" =~ ^[a-z0-9-]+$ ]] ||
    die 'RVOSGPGPU_RUN_LABEL must contain lowercase letters, digits or hyphens'
[[ "$RUN_DEVICES" =~ ^[1-6]$ ]] ||
    die 'RVOSGPGPU_DEVICE_COUNT must be in 1..6'
[[ "$RUN_MODEL_CLOCK_HZ" =~ ^[1-9][0-9]{0,9}$ ]] &&
    (( RUN_MODEL_CLOCK_HZ <= 4294967295 )) ||
    die 'RVOSGPGPU_MODEL_CLOCK_HZ must be in 1..4294967295'

mode=sync
if [ "$#" -gt 1 ]; then
    usage >&2
    exit 2
fi
if [ "$#" -eq 1 ]; then
    case "$1" in
        --dry-run) mode=dry-run ;;
        --sync) mode=sync ;;
        --build) mode=build ;;
        --run) mode=run ;;
        --build-and-run) mode=build-and-run ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
fi

[ "$PWD" = "$LOCAL_ROOT" ] || cd "$LOCAL_ROOT"
[ -d .git ] || die "$LOCAL_ROOT is not the local Git worktree"
[ -d docs/.git ] || die "docs must remain a separate local private worktree"

tmp_dir=$(mktemp -d)
cleanup() {
    find "$tmp_dir" -depth -delete 2>/dev/null || true
}
trap cleanup EXIT
files="$tmp_dir/files.list"
hashes="$tmp_dir/managed.sha256"
vdso_allowlist=(
    tgpgpuos/linux-user/aarch64/vdso-be.so
    tgpgpuos/linux-user/aarch64/vdso-le.so
    tgpgpuos/linux-user/arm/vdso-be32.so
    tgpgpuos/linux-user/arm/vdso-be8.so
    tgpgpuos/linux-user/arm/vdso-le.so
    tgpgpuos/linux-user/hppa/vdso.so
    tgpgpuos/linux-user/i386/vdso.so
    tgpgpuos/linux-user/loongarch64/vdso.so
    tgpgpuos/linux-user/ppc/vdso-32.so
    tgpgpuos/linux-user/ppc/vdso-64.so
    tgpgpuos/linux-user/ppc/vdso-64le.so
    tgpgpuos/linux-user/riscv/vdso-32.so
    tgpgpuos/linux-user/riscv/vdso-64.so
    tgpgpuos/linux-user/s390x/vdso.so
    tgpgpuos/linux-user/x86_64/vdso.so
)

allowed_path() {
    local path=$1 part
    [ -n "$path" ] || return 1
    [[ "$path" != /* && "$path" != ../* && "$path" != */../* && "$path" != *$'\n'* && "$path" != *$'\r'* && "$path" != *$'\t'* ]] || return 1
    IFS=/ read -r -a parts <<<"$path"
    for part in "${parts[@]}"; do
        case "$part" in
            .git|.gitmodules|.venv*|venv*|__pycache__|.cache|cache|output|outputs|log|logs)
                return 1
                ;;
        esac
    done
    case "$path" in
        *.log|*.trace|*.pid|*.pyc|*.pyo|*.tmp|*~) return 1 ;;
    esac
    return 0
}

make_file_list() {
    local out=$1 path meson match
    : >"$out"
    while IFS= read -r -d '' path; do
        [ "$path" = docs ] && continue
        allowed_path "$path" || continue
        [ -f "$path" ] || [ -L "$path" ] || continue
        printf '%s\n' "$path" >>"$out"
    done < <(git ls-files -co --exclude-standard -z)
    while IFS= read -r -d '' path; do
        path="docs/$path"
        allowed_path "$path" || continue
        [ -f "$path" ] || [ -L "$path" ] || continue
        printf '%s\n' "$path" >>"$out"
    done < <(git -C docs ls-files -co --exclude-standard -z)
    for path in model-assets/qwen2-0.5b-fp32.bin model-assets/sincos.bin; do
        [ -f "$path" ] || die "required model asset is missing: $path"
        printf '%s\n' "$path" >>"$out"
    done
    for path in "${vdso_allowlist[@]}"; do
        [ -f "$path" ] && [ ! -L "$path" ] ||
            die "required VDSO must be a regular non-symlink file: $path"
        printf '%s\n' "$path" >>"$out"
    done
    vdso_expected="$tmp_dir/vdso.expected"
    vdso_referenced="$tmp_dir/vdso.referenced"
    printf '%s\n' "${vdso_allowlist[@]}" | LC_ALL=C sort -u >"$vdso_expected"
    : >"$vdso_referenced"
    for meson in tgpgpuos/linux-user/*/meson.build; do
        while IFS= read -r match; do
            path=${match#*\'}
            path=${path%\'}
            printf '%s/%s\n' "${meson%/meson.build}" "$path" >>"$vdso_referenced"
        done < <(grep -oE "gen_vdso\.process\('[^']+'" "$meson" || true)
    done
    LC_ALL=C sort -u -o "$vdso_referenced" "$vdso_referenced"
    cmp -s "$vdso_expected" "$vdso_referenced" || {
        diff -u "$vdso_expected" "$vdso_referenced" >&2 || true
        die 'VDSO allowlist differs from literal gen_vdso.process references'
    }
    LC_ALL=C sort -u -o "$out" "$out"
}

make_hashes() {
    local list=$1 out=$2
    tr '\n' '\0' <"$list" | xargs -0 sha256sum -- >"$out"
}

remote_script() {
    "${SSH[@]}" "$WSL -d Ubuntu-24.04 --exec bash -s"
}

make_file_list "$files"
make_hashes "$files" "$hashes"
source_generation=$(sha256sum "$hashes" | awk '{print $1}')
file_count=$(wc -l <"$files")
byte_count=$(tr '\n' '\0' <"$files" |
    du --apparent-size --bytes --total --files0-from=- 2>/dev/null |
    awk 'END {print $1}')
printf 'Managed source audit: files=%s bytes=%s\n' "$file_count" "$byte_count"
if grep -E '(^|/)(\.git|\.venv[^/]*|venv[^/]*|__pycache__|\.cache|cache|output|outputs|log|logs)(/|$)|\.(log|trace|pid|pyc|pyo|tmp)$' "$files"; then
    die 'managed manifest contains forbidden metadata or generated state'
fi
grep -Fx 'model-assets/qwen2-0.5b-fp32.bin' "$files" >/dev/null || die 'qwen model absent from manifest'
grep -Fx 'model-assets/sincos.bin' "$files" >/dev/null || die 'sincos model absent from manifest'

# Establish the external state directory and verify the exact modern WSL path.
remote_script <<'REMOTE'
set -euo pipefail
test "$(id -un)" = rdpuser
mkdir -p /home/rdpuser/.local/state/rvosgpgpu/logs \
    /home/rdpuser/.local/state/rvosgpgpu/incoming \
    /home/rdpuser/.local/state/rvosgpgpu/quarantine
command -v rsync >/dev/null
REMOTE

remote_preflight=$(remote_script <<'REMOTE'
set -euo pipefail
target=/home/rdpuser/OSchina_OpenAtomic_VirtualGPGPU
state=/home/rdpuser/.local/state/rvosgpgpu
manifest="$state/managed.sha256"
exec 9>"$state/operation.lock"
flock 9
if [ ! -e "$target" ] && [ ! -L "$target" ]; then
    printf 'absent -\n'
    exit 0
fi
[ -d "$target" ] && [ ! -L "$target" ] && [ -f "$manifest" ] || {
    printf 'conflict -\n'
    exit 0
}
generation=$(sha256sum "$manifest" | awk '{print $1}')
(cd "$target" && sha256sum -c --quiet "$manifest" >/dev/null) || {
    printf 'invalid %s\n' "$generation"
    exit 0
}
printf 'managed %s\n' "$generation"
REMOTE
)
read -r remote_target_state remote_generation <<<"$remote_preflight"
case "$remote_target_state" in
    absent|managed) ;;
    conflict) die 'remote target is a symlink, non-directory, or lacks the managed manifest' ;;
    invalid) die "remote managed content fails its prior manifest (generation $remote_generation)" ;;
    *) die "unexpected remote preflight result: $remote_preflight" ;;
esac

if [ "$mode" = dry-run ]; then
    rsync -anc --no-times --omit-dir-times --itemize-changes --stats \
        --files-from="$files" -e "$RSYNC_SHELL" \
        --rsync-path="$RSYNC_PATH" ./ "$REMOTE_HOST:$REMOTE_ROOT/"
    if [ "$remote_target_state" = managed ]; then
        printf 'Dry run: remote target exists; a real sync would use managed-file quarantine semantics.\n'
    else
        printf 'Dry run: remote target is absent; a real sync would use a same-filesystem atomic rename.\n'
    fi
    printf 'Dry run complete; no remote project files were changed.\n'
    exit 0
fi

run_id=$(date -u +%Y%m%dT%H%M%SZ).$$
remote_stage="/home/rdpuser/.OSchina_OpenAtomic_VirtualGPGPU.stage.$run_id"
incoming="$REMOTE_STATE/incoming/$run_id.sha256"

# The staging directory is always unique and outside the final source tree.
REMOTE_STAGE=$remote_stage REMOTE_ROOT_VALUE=$REMOTE_ROOT remote_script <<REMOTE
set -euo pipefail
exec 9>"$REMOTE_LOCK"
flock 9
stage='$remote_stage'
target='$REMOTE_ROOT'
case "\$stage" in /home/rdpuser/.OSchina_OpenAtomic_VirtualGPGPU.stage.*) ;; *) exit 90 ;; esac
[ ! -e "\$stage" ] && [ ! -L "\$stage" ]
mkdir -m 700 "\$stage"
REMOTE

link_dest=()
if [ "$remote_target_state" = managed ]; then
    link_dest=(--link-dest="$REMOTE_ROOT")
fi
rsync -ac --no-times --omit-dir-times --stats --files-from="$files" \
    "${link_dest[@]}" -e "$RSYNC_SHELL" \
    --rsync-path="$RSYNC_PATH" ./ "$REMOTE_HOST:$remote_stage/"
rsync -a -e "$RSYNC_SHELL" --rsync-path="$RSYNC_PATH" \
    "$hashes" "$REMOTE_HOST:$incoming"

# Prove the local source snapshot is still the one that was staged before any
# remote project path can be published or changed.
after_files="$tmp_dir/files.after.list"
after_hashes="$tmp_dir/managed.after.sha256"
make_file_list "$after_files"
make_hashes "$after_files" "$after_hashes"
cmp -s "$files" "$after_files" || die 'local managed file list changed during synchronization'
cmp -s "$hashes" "$after_hashes" || die 'local managed content changed during synchronization'
printf 'LOCAL_SNAPSHOT_STABLE_PASS files=%s\n' "$file_count"

# Verify every byte before making it visible. On the first sync, rename is atomic
# because the stage and target share /home/rdpuser's WSL filesystem.
remote_script <<REMOTE
set -euo pipefail
exec 9>"$REMOTE_LOCK"
flock 9
stage='$remote_stage'
target='$REMOTE_ROOT'
state='$REMOTE_STATE'
incoming='$incoming'
initial_state='$remote_target_state'
old_generation='$remote_generation'
new_generation='$source_generation'
case "\$stage" in /home/rdpuser/.OSchina_OpenAtomic_VirtualGPGPU.stage.*) ;; *) exit 90 ;; esac
[ -d "\$stage" ] && [ ! -L "\$stage" ]
[ -f "\$incoming" ] && [ ! -L "\$incoming" ]
[ "\$(sha256sum "\$incoming" | awk '{print \$1}')" = "\$new_generation" ]
if find "\$stage" -name .git -o -name .gitmodules | grep -q .; then
    echo 'ERROR: Git metadata reached remote staging' >&2
    exit 91
fi
cd "\$stage"
sha256sum -c --quiet "\$incoming"
(cd model-assets && sha256sum -c SHA256SUMS)
if [ "\$initial_state" = absent ]; then
    [ ! -e "\$target" ] && [ ! -L "\$target" ] || {
        echo 'ERROR: target appeared after the absent preflight' >&2
        exit 92
    }
    mv "\$stage" "\$target"
else
    previous="\$state/managed.sha256"
    [ -d "\$target" ] && [ ! -L "\$target" ] && [ -f "\$previous" ] || {
        echo 'ERROR: managed target shape changed after preflight' >&2
        exit 93
    }
    [ "\$(sha256sum "\$previous" | awk '{print \$1}')" = "\$old_generation" ] || {
        echo 'ERROR: managed manifest generation changed after preflight' >&2
        exit 94
    }
    (cd "\$target" && sha256sum -c --quiet "\$previous") || {
        echo 'ERROR: managed target changed after preflight' >&2
        exit 95
    }
    previous_paths="\$state/previous-paths.$run_id"
    new_paths="\$state/new-paths.$run_id"
    sed 's/^[^ ]*  //' "\$previous" >"\$previous_paths"
    sed 's/^[^ ]*  //' "\$incoming" >"\$new_paths"
    LC_ALL=C sort -c "\$previous_paths"
    LC_ALL=C sort -c "\$new_paths"
    while IFS= read -r path; do
        case "\$path" in ''|/*|../*|*/../*) exit 96 ;; esac
        if [ -e "\$target/\$path" ] || [ -L "\$target/\$path" ]; then
            echo "ERROR: new managed path collides with unknown remote file: \$path" >&2
            exit 97
        fi
    done < <(LC_ALL=C comm -13 "\$previous_paths" "\$new_paths")
    quarantine="\$state/quarantine/$run_id"
    while IFS= read -r path; do
        case "\$path" in ''|/*|../*|*/../*) exit 98 ;; esac
        if [ -e "\$target/\$path" ] || [ -L "\$target/\$path" ]; then
            mkdir -p "\$quarantine/\$(dirname "\$path")"
            mv "\$target/\$path" "\$quarantine/\$path"
            parent=\$(dirname "\$path")
            while [ "\$parent" != . ]; do
                rmdir -- "\$target/\$parent" 2>/dev/null || break
                parent=\$(dirname "\$parent")
            done
        fi
    done < <(LC_ALL=C comm -23 "\$previous_paths" "\$new_paths")
    rsync -ac --no-times --omit-dir-times "\$stage/" "\$target/"
fi
cd "\$target"
sha256sum -c --quiet "\$incoming"
if find . -name .git -o -name .gitmodules | grep -q .; then
    echo 'ERROR: Git metadata exists in remote execution tree' >&2
    exit 99
fi
next_manifest="\$state/managed.sha256.$run_id.tmp"
cp "\$incoming" "\$next_manifest"
mv "\$next_manifest" "\$state/managed.sha256"
if [ -d "\$stage" ] && [ ! -L "\$stage" ]; then
    find "\$stage" -depth -delete
fi
rm -f "\$incoming"
if [ -n "\${previous_paths:-}" ]; then
    rm -f "\$previous_paths" "\$new_paths"
fi
printf 'REMOTE_SOURCE_VERIFY_PASS files=%s generation=%s\n' \
    "\$(wc -l <"\$state/managed.sha256")" "\$new_generation"
REMOTE

run_remote_gate() {
    local action=$1 remote_command log_name
    case "$action" in
        build)
            remote_command="JOBS=$BUILD_JOBS RVOSGPGPU_QWEN_DIAGNOSTIC=$RUN_DIAGNOSTIC ./rvosgpgpu.sh build"
            log_name="build-$run_id.log"
            ;;
        run)
            remote_command="RVOSGPGPU_TRACE=$RUN_TRACE RVOSGPGPU_QWEN_DIAGNOSTIC=$RUN_DIAGNOSTIC RVOSGPGPU_RUN_LABEL=$RUN_LABEL RVOSGPGPU_DEVICE_COUNT=$RUN_DEVICES RVOSGPGPU_MODEL_CLOCK_HZ=$RUN_MODEL_CLOCK_HZ ./rvosgpgpu.sh run"
            log_name="run-$run_id.log"
            ;;
        *) die "unknown remote gate: $action" ;;
    esac
    remote_script <<REMOTE
set -euo pipefail
exec 9>"$REMOTE_LOCK"
flock 9
target='$REMOTE_ROOT'
state='$REMOTE_STATE'
manifest="\$state/managed.sha256"
expected_generation='$source_generation'
[ -d "\$target" ] && [ ! -L "\$target" ] && [ -f "\$manifest" ]
[ "\$(sha256sum "\$manifest" | awk '{print \$1}')" = "\$expected_generation" ] || {
    echo 'ERROR: remote generation does not match this local snapshot' >&2
    exit 100
}
cd "\$target"
sha256sum -c --quiet "\$manifest"
if find . -name .git -o -name .gitmodules | grep -q .; then
    echo 'ERROR: Git metadata exists before ${action}' >&2
    exit 101
fi
mkdir -p rscvos/os/user/bin '$REMOTE_STATE/logs'
log='$REMOTE_STATE/logs/$log_name'
set +e
set -o pipefail
$remote_command 2>&1 | tee "\$log"
rc=\${PIPESTATUS[0]}
set -e
post_rc=0
sha256sum -c --quiet "\$manifest" || post_rc=102
if find . -name .git -o -name .gitmodules | grep -q .; then
    post_rc=103
fi
if [ "\$post_rc" -ne 0 ]; then
    echo 'ERROR: managed content changed during ${action}' >&2
    exit "\$post_rc"
fi
printf '%s exit=%s log=%s\n' '${action^^}' "\$rc" "\$log"
exit "\$rc"
REMOTE
}

case "$mode" in
    sync) ;;
    build) run_remote_gate build ;;
    run) run_remote_gate run ;;
    build-and-run) run_remote_gate build; run_remote_gate run ;;
esac

printf 'Synchronization complete: %s -> %s:%s\n' "$LOCAL_ROOT" "$REMOTE_HOST" "$REMOTE_ROOT"
