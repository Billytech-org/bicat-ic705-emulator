#!/bin/sh
# SPDX-License-Identifier: MIT
# Build the Windows installer (IC-705-Emulator-Setup-VERSION.exe) on Linux, after the MinGW-w64 build
# (QEMU_CROSS=x86_64-w64-mingw32- qemu-machine/setup.sh).
#   tools/win64-installer.sh OUTDIR
# Stages, in OUTDIR/stage:
#   qemu/      qemu-system-arm.exe + the MinGW-w64 DLLs it imports (tools/win64-bundle.sh)
#   python/    the official CPython embeddable package for Windows (downloaded, pinned by SHA-256)
#   host/panel/ the front panel (panel.py, static/, art/, windows/launch.py)
#   host/tools/ ic705_flash.py (your own firmware file -> flash image + blank settings EEPROM)
#   LICENSE, NOTICE.md, LICENSES/, README.md, docs/INSTALL_WINDOWS.md, SOURCE.txt (the corresponding-source
#   offer) and THIRD_PARTY/ (the licence of every bundled binary: QEMU, each DLL, CPython)
# then runs makensis on installer/windows/ic705-emulator.nsi. Nothing from Icom is staged.
# Environment: VERSION (default 0.1.0), COMMIT (default git HEAD), QEMU_SRC, QEMU_EXE, MINGW_BIN (DLL folder of the MinGW-w64 sysroot),
# MINGW_LICENSES (its share/licenses), RPMS (a folder of the mingw64-* RPMs, when the sysroot is not
# installed with rpm), PY_EMBED (a local copy of the zip), MAKENSIS, CC_WIN (x86_64-w64-mingw32-gcc).
set -eu
OUT=${1:?usage: win64-installer.sh OUTDIR}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
VERSION=${VERSION:-0.1.0}
QEMU_SRC=${QEMU_SRC:-$ROOT/qemu-machine/qemu-src}
QEMU_EXE=${QEMU_EXE:-$QEMU_SRC/build-x86_64-w64-mingw32/qemu-system-arm.exe}
MINGW_BIN=${MINGW_BIN:-/usr/x86_64-w64-mingw32/sys-root/mingw/bin}
MINGW_LICENSES=${MINGW_LICENSES:-/usr/share/licenses}
CC_WIN=${CC_WIN:-x86_64-w64-mingw32-gcc}
MAKENSIS=${MAKENSIS:-makensis}
# CPython embeddable package: version and SHA-256 as published on python.org's release page
PY_VER=3.14.11
PY_URL=https://www.python.org/ftp/python/$PY_VER/python-$PY_VER-embed-amd64.zip
PY_SHA256=52b9775fe08eb7344068fb2ea161482cd78fdccbbe921603271cd60aaaec5964
# QEMU, as qemu-machine/setup.sh pins it
QEMU_TAG=$(sed -n 's/^QEMU_TAG=//p' "$ROOT/qemu-machine/setup.sh")
QEMU_COMMIT=$(sed -n 's/^QEMU_COMMIT=//p' "$ROOT/qemu-machine/setup.sh")
QEMU_TARBALL_SHA256=$(sed -n 's/^QEMU_TARBALL_SHA256=//p' "$ROOT/qemu-machine/setup.sh")
REPO_URL=${REPO_URL:-https://github.com/Billytech-org/bicat-ic705-emulator}
COMMIT=${COMMIT:-$(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)}

sha256() { sha256sum "$1" | cut -d' ' -f1; }
S=$OUT/stage
rm -rf "$S"
mkdir -p "$S/qemu" "$S/python" "$S/docs" "$S/THIRD_PARTY"

# ---- QEMU + DLLs
MINGW_BIN=$MINGW_BIN sh "$ROOT/tools/win64-bundle.sh" "$S/qemu" "$QEMU_EXE" > /dev/null

# ---- CPython embeddable package
PYZ=${PY_EMBED:-$OUT/python-$PY_VER-embed-amd64.zip}
[ -f "$PYZ" ] || curl -fsSL --retry 3 -o "$PYZ" "$PY_URL"
if [ "$(sha256 "$PYZ")" != "$PY_SHA256" ]; then
    echo "win64-installer.sh: $PYZ does not match the pinned SHA-256" >&2; exit 1
fi
(cd "$S/python" && unzip -q "$PYZ")

# ---- the app (an allow-list, like the repository itself)
mkdir -p "$S/host/panel/windows" "$S/host/tools"
cp "$ROOT/host/panel/panel.py" "$S/host/panel/"
cp -r "$ROOT/host/panel/static" "$ROOT/host/panel/art" "$S/host/panel/"
cp "$ROOT/host/panel/windows/launch.py" "$S/host/panel/windows/"
cp "$ROOT/host/tools/ic705_flash.py" "$S/host/tools/"
cp "$ROOT/LICENSE" "$ROOT/NOTICE.md" "$ROOT/README.md" "$S/"
cp -r "$ROOT/LICENSES" "$S/"
cp "$ROOT/docs/INSTALL_WINDOWS.md" "$S/docs/"
find "$S" -name __pycache__ -prune -exec rm -rf {} +
rm -rf "$S/emu" "$S/tools"

# ---- licences of everything bundled
T=$S/THIRD_PARTY
mkdir -p "$T/qemu" "$T/python"
: > "$T/dlls.tsv"
cp "$QEMU_SRC/COPYING" "$QEMU_SRC/COPYING.LIB" "$QEMU_SRC/LICENSE" "$T/qemu/"
for sp in dtc berkeley-softfloat-3 keycodemapdb; do       # meson subprojects compiled into qemu-system-arm
    d=$QEMU_SRC/subprojects/$sp
    for f in "$d"/COPYING* "$d"/LICENSE* "$d"/BSD-2-Clause "$d"/GPL; do
        [ -f "$f" ] && { mkdir -p "$T/qemu/$sp"; cp "$f" "$T/qemu/$sp/"; }
    done
done
cp "$S/python/LICENSE.txt" "$T/python/LICENSE.txt"
owner() {   # DLL -> "package version-release|licence|source rpm" of the mingw64 RPM it came from
    if [ -n "${RPMS:-}" ]; then
        for r in "$RPMS"/*.rpm; do
            if rpm -qlp "$r" 2>/dev/null | grep -qi "/bin/$1\$"; then
                rpm -qp --qf '%{NAME} %{VERSION}-%{RELEASE}|%{LICENSE}|%{SOURCERPM}' "$r" 2>/dev/null; return
            fi
        done
    else
        rpm -qf --qf '%{NAME} %{VERSION}-%{RELEASE}|%{LICENSE}|%{SOURCERPM}' "$MINGW_BIN/$1" 2>/dev/null && return
    fi
    echo "unknown|unknown|unknown"
}
{
    echo "Third-party binaries in this installation"
    echo "========================================="
    echo
    echo "qemu\\qemu-system-arm.exe  QEMU $QEMU_TAG (commit $QEMU_COMMIT) with the IC-705 (rz-a1h) machine:"
    echo "    GPL-2.0 (QEMU, see THIRD_PARTY\\qemu\\COPYING and LICENSE), the machine files"
    echo "    MIT (LICENSE), the build patch GPL-2.0-or-later (LICENSES\\). Statically built in:"
    echo "    libfdt (dtc subproject, GPL-2.0-or-later OR BSD-2-Clause), Berkeley SoftFloat 3"
    echo "    (BSD-3-Clause), keycodemapdb tables (GPL-2.0-or-later)."
    echo
    echo "MinGW-w64 DLLs next to qemu-system-arm.exe (Fedora 42 mingw64 packages; sources: SOURCE.txt):"
    for f in "$S"/qemu/*.dll; do
        dll=$(basename "$f"); o=$(owner "$dll")
        srpm=${o##*|}; o=${o%|*}
        case $o in    # the libgcc package lists the licences of all of GCC; its DLLs are the runtime library
        mingw64-libgcc*) o="${o%%|*}|GPL-3.0-or-later WITH GCC-exception-3.1 (GCC runtime library)" ;;
        esac
        printf '    %-24s %-34s %s\n' "$dll" "${o%%|*}" "${o#*|}"
        printf '%s\t%s\t%s\t%s\n' "$dll" "${o%%|*}" "${o#*|}" "$srpm" >> "$T/dlls.tsv"
        pkg=${o%% *}
        if [ "$pkg" != unknown ] && [ -d "$MINGW_LICENSES/$pkg" ] && [ ! -d "$T/$pkg" ]; then
            cp -r "$MINGW_LICENSES/$pkg" "$T/$pkg"
        fi
    done
    echo
    echo "python\\  CPython $PY_VER embeddable package for Windows (python.org, SHA-256 $PY_SHA256):"
    echo "    PSF-2.0; THIRD_PARTY\\python\\LICENSE.txt also covers the libraries it bundles (OpenSSL,"
    echo "    SQLite, libffi, libmpdec, zlib-ng, zstd, ...)."
} > "$T/README.txt"
# zlib's licence is in zlib.h; win-iconv is public domain
if grep -q zlib1.dll "$T/README.txt"; then
    mkdir -p "$T/mingw64-zlib"
    sed -n '/Copyright (C)/,/\*\//p' "${MINGW_INCLUDE:-${MINGW_BIN%/bin}/include}/zlib.h" > "$T/mingw64-zlib/LICENSE" 2>/dev/null || true
fi
if grep -q iconv.dll "$T/README.txt"; then
    mkdir -p "$T/mingw64-win-iconv"
    echo "win-iconv (https://github.com/win-iconv/win-iconv) is in the public domain." > "$T/mingw64-win-iconv/README"
fi

# ---- corresponding source (GPL-2.0 section 3, LGPL-2.1 section 6)
{
    echo "Corresponding source of the IC-705 emulator $VERSION for Windows"
    echo "================================================================"
    echo
    echo "qemu\\qemu-system-arm.exe is covered by the GNU GPL version 2 (QEMU; the build patch GPL-2.0-or-later,"
    echo "the machine files MIT); some bundled DLLs by the GNU LGPL. Their complete corresponding"
    echo "source is available, without charge, from:"
    echo
    echo "1. This project: $REPO_URL"
    echo "   commit $COMMIT (the build scripts: qemu-machine/setup.sh, tools/win64-*.sh)."
    echo "   Each release also carries ic705-emulator-$VERSION-source.tar.xz, the whole corresponding source"
    echo "   in one file (this repository at that commit, the QEMU release tarball and the dtc subproject,"
    echo "   and the Fedora source RPMs of the bundled DLLs), built by the same CI job as this installer."
    echo "2. QEMU $QEMU_TAG, commit $QEMU_COMMIT"
    echo "   https://download.qemu.org/qemu-${QEMU_TAG#v}.tar.xz (SHA-256 $QEMU_TARBALL_SHA256)"
    echo "   https://gitlab.com/qemu-project/qemu/-/tree/$QEMU_TAG"
    echo "   with qemu-machine/patches/ and qemu-machine/src/ of this project applied by qemu-machine/setup.sh."
    echo "3. The MinGW-w64 libraries (Fedora 42 mingw64 packages, listed in THIRD_PARTY\\README.txt):"
    echo "   the source RPM of each package (THIRD_PARTY\\dlls.tsv, last column), from"
    echo "   https://dl.fedoraproject.org/pub/archive/fedora/linux/releases/42/Everything/source/tree/Packages/m/"
    echo "   https://dl.fedoraproject.org/pub/archive/fedora/linux/updates/42/Everything/source/tree/Packages/m/"
    echo "4. CPython $PY_VER: https://www.python.org/downloads/release/python-$(echo $PY_VER | tr -d .)/"
    echo
    echo "This offer is valid for three years from the date you received this installer, for anyone who has"
    echo "it. If a link above stops working, open an issue at $REPO_URL and a copy will be provided."
} > "$S/SOURCE.txt"

# ---- installer texts and makensis
sed 's/$/\r/' "$ROOT/LICENSE" > "$OUT/license.txt"
{ cat "$ROOT/LICENSE"; echo; echo "----------------------------------------------------------------------"; echo
  cat "$ROOT/NOTICE.md"; echo; echo "----------------------------------------------------------------------"; echo
  cat "$T/README.txt"; echo; echo "----------------------------------------------------------------------"; echo
  cat "$S/SOURCE.txt"; } | sed 's/$/\r/' > "$OUT/licence-page.txt"
sed 's/$/\r/' "$ROOT/installer/windows/bring-your-own.txt" > "$OUT/byo-page.txt"
SIZE_KB=$(du -sk "$S" | cut -f1)
"$MAKENSIS" -V2 -DVERSION="$VERSION" -DSTAGE="$S" -DTEXTS="$OUT" -DSIZE_KB="$SIZE_KB" \
    -DOUTFILE="$OUT/IC-705-Emulator-Setup-$VERSION.exe" "$ROOT/installer/windows/ic705-emulator.nsi"
ls -l "$OUT/IC-705-Emulator-Setup-$VERSION.exe"
echo "staged $(du -sh "$S" | cut -f1), $(find "$S" -type f | wc -l) files"
