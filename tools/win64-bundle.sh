#!/bin/sh
# SPDX-License-Identifier: MIT
# Copy the Windows qemu-system-arm.exe and every MinGW-w64 DLL it needs (followed
# recursively through the DLLs' own imports) into one folder.
#   tools/win64-bundle.sh OUTDIR [EXE]
# Run where the MinGW-w64 sysroot is installed (tools/win64-installer.sh (MinGW-w64 sysroot)). System DLLs that
# ship with Windows (KERNEL32, USER32, WS2_32, ...) are not copied. The copied exe is
# stripped of its debug information (27 MB instead of 104 MB); KEEP_DEBUG=1 keeps it.
set -eu
OUT=${1:?usage: win64-bundle.sh OUTDIR [EXE]}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
EXE=${2:-$ROOT/qemu-machine/qemu-src/build-x86_64-w64-mingw32/qemu-system-arm.exe}
SYSROOT=${MINGW_BIN:-/usr/x86_64-w64-mingw32/sys-root/mingw/bin}
OBJDUMP=${OBJDUMP:-x86_64-w64-mingw32-objdump}
STRIP=${STRIP:-x86_64-w64-mingw32-strip}
mkdir -p "$OUT"
cp "$EXE" "$OUT/"
[ "${KEEP_DEBUG:-0}" = 1 ] || "$STRIP" "$OUT/$(basename "$EXE")"
todo=$(basename "$EXE")
while [ -n "$todo" ]; do
    next=
    for f in $todo; do
        for dll in $($OBJDUMP -p "$OUT/$f" | sed -n 's/^\s*DLL Name: //p'); do
            [ -f "$OUT/$dll" ] && continue
            src=$(ls "$SYSROOT"/* 2>/dev/null | grep -i "/$dll\$" | head -1 || true)
            [ -n "$src" ] || continue                  # a Windows system DLL
            cp "$src" "$OUT/$dll"
            next="$next $dll"
        done
    done
    todo=$next
done
ls -l "$OUT"
