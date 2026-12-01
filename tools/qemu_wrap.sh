#!/usr/bin/env bash
# Transparent QEMU wrapper for fakeos:
# Uses native qemu-system-x86_64 when installed outside this wrapper on the host;
# otherwise runs qemu-system-x86_64 inside the local fakeos-qemu:24.04 container
# with the workspace and /tmp bind-mounted at identical paths so all image/disk
# paths and stdin/stdout serial pipes work transparently.
set -euo pipefail

SELF_REAL=$(readlink -f "${BASH_SOURCE[0]}")
ROOT_DIR=$(cd "$(dirname "$SELF_REAL")/.." && pwd)

IFS=':' read -r -a path_dirs <<< "${PATH:-}"
for d in "${path_dirs[@]}"; do
    [ -z "$d" ] && continue
    cand="$d/qemu-system-x86_64"
    if [ -x "$cand" ]; then
        cand_real=$(readlink -f "$cand" 2>/dev/null || echo "$cand")
        if [ "$cand_real" != "$SELF_REAL" ]; then
            exec "$cand" "$@"
        fi
    fi
done

PROJECT_PARENT=$(cd "$ROOT_DIR/.." && pwd)

exec docker run --rm -i \
    --security-opt seccomp=unconfined \
    -v "$PROJECT_PARENT:$PROJECT_PARENT" \
    -v /tmp:/tmp \
    -w "$PWD" \
    fakeos-qemu:24.04 \
    qemu-system-x86_64 "$@"
