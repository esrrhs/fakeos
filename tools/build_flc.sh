#!/usr/bin/env bash
# ==============================================================================
# Build the native static x86-64 `flc` Fakelua compiler (Stage 0 -> Stage 1).
# The resulting binary uses raw Linux/fakeos syscalls via flrt_os, so the exact
# same ELF runs both on the Linux build host and as /bin/flc inside fakeos.
# ==============================================================================
set -euo pipefail

OUT="${1:?usage: build_flc.sh <out_bin>}"
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
FCC="${FCC:-fakecc}"
LUA_BOOT="${LUA_BOOT:-lua}"

case "$OUT" in
    /*) ;;
    *)  OUT="$ROOT/$OUT" ;;
esac

STAGE_DIR="$(dirname "$OUT")/flc_stage0"
mkdir -p "$(dirname "$OUT")" "$STAGE_DIR"

FLC_MODS=(tok ast parser sema cgen main)
LUA_SRCS=()
for m in "${FLC_MODS[@]}"; do
    LUA_SRCS+=("$ROOT/flc/$m.lua")
done

SIG="$STAGE_DIR/flc.flsig"
"$LUA_BOOT" "$ROOT/tools/flc_boot.lua" --scan "${LUA_SRCS[@]}" -o "$SIG"

OBJS=()
for m in "${FLC_MODS[@]}"; do
    EXTRA=()
    if [ "$m" = "main" ]; then
        EXTRA=(--entry --init-pkgs=tok,ast,parser,sema,cgen)
    fi
    "$LUA_BOOT" "$ROOT/tools/flc_boot.lua"         --mode=user "--c-pkg=flc_$m" -I "$SIG" "${EXTRA[@]}"         -c "$ROOT/flc/$m.lua" -o "$STAGE_DIR/$m.c"
    FAKECC_PKG="$ROOT" "$FCC" -O0 -c "$STAGE_DIR/$m.c" -o "$STAGE_DIR/$m.o"
    OBJS+=("$STAGE_DIR/$m.o")
done

FAKECC_PKG="$ROOT" "$FCC" -O0 -c "$ROOT/flrt/flrt.c" -o "$STAGE_DIR/flrt.o"
FAKECC_PKG="$ROOT" "$FCC" -O0 -c "$ROOT/flrt_os/flrt_os.c" -o "$STAGE_DIR/flrt_os.o"
FAKECC_PKG="$ROOT" "$FCC" -O0 -c "$ROOT/arch/x86_64/setjmp.S" -o "$STAGE_DIR/setjmp.o"

FAKECC_PKG="$ROOT" "$FCC" -O0 "${OBJS[@]}"     "$STAGE_DIR/flrt.o" "$STAGE_DIR/flrt_os.o" "$STAGE_DIR/setjmp.o"     -o "$OUT"
