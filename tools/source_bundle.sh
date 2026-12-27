#!/bin/sh
# SPDX-License-Identifier: MIT
# The complete corresponding source of the Windows installer, in one file (GPL-2.0 section 3(a),
# LGPL-2.1 section 6(a)):
#   tools/source_bundle.sh OUTDIR [STAGE]
# writes OUTDIR/ic705-emulator-VERSION-source.tar.xz with:
#   ic705-emulator/                  this repository at HEAD (git archive)
#   qemu/qemu-11.1.1.tar.xz          the QEMU release tarball (checked against qemu-machine/setup.sh's pin)
#   qemu/dtc/                        the dtc subproject QEMU's configure fetched (libfdt, linked in)
#   mingw/*.src.rpm                  the Fedora 42 source RPMs of every DLL the installer bundles, read
#                                    from STAGE/THIRD_PARTY/dlls.tsv (default OUTDIR/stage), unless SRPMS=0
# Environment: VERSION, QEMU_SRC, QEMU_TARBALL (a local copy), FEDORA_ARCHIVE, SRPM_DIR (local copies of the
# source RPMs, checked against the names in dlls.tsv).
set -eu
OUT=${1:?usage: source_bundle.sh OUTDIR [STAGE]}
STAGE=${2:-$OUT/stage}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
VERSION=${VERSION:-0.1.0}
QEMU_SRC=${QEMU_SRC:-$ROOT/qemu-machine/qemu-src}
FEDORA_ARCHIVE=${FEDORA_ARCHIVE:-https://dl.fedoraproject.org/pub/archive/fedora/linux}
SHA=$(sed -n 's/^QEMU_TARBALL_SHA256=//p' "$ROOT/qemu-machine/setup.sh")
URL=$(sed -n 's/^QEMU_TARBALL=//p' "$ROOT/qemu-machine/setup.sh")
W=$OUT/ic705-emulator-$VERSION-source
rm -rf "$W"
mkdir -p "$W/qemu" "$W/mingw"
git -C "$ROOT" archive --format=tar --prefix=ic705-emulator/ HEAD | tar -x -C "$W"
TB=${QEMU_TARBALL:-$ROOT/qemu-machine/$(basename "$URL")}
[ -f "$TB" ] || curl -fsSL --retry 3 -o "$TB" "$URL"
[ "$(sha256sum "$TB" | cut -d' ' -f1)" = "$SHA" ] || { echo "source_bundle.sh: $TB: wrong SHA-256" >&2; exit 1; }
cp "$TB" "$W/qemu/"
if [ -d "$QEMU_SRC/subprojects/dtc" ]; then
    tar -C "$QEMU_SRC/subprojects" --exclude=.git -cf - dtc | tar -x -C "$W/qemu"
fi
if [ "${SRPMS:-1}" != 0 ] && [ -f "$STAGE/THIRD_PARTY/dlls.tsv" ]; then
    # the source RPM of every bundled DLL's package (last column of dlls.tsv, from the RPM headers)
    for src in $(cut -f4 "$STAGE/THIRD_PARTY/dlls.tsv" | grep '\.src\.rpm$' | sort -u); do
        ok=
        if [ -n "${SRPM_DIR:-}" ] && [ -f "$SRPM_DIR/$src" ]; then cp "$SRPM_DIR/$src" "$W/mingw/"; continue; fi
        for repo in updates/42/Everything/source/tree releases/42/Everything/source/tree; do
            if curl -fsL --retry 2 -o "$W/mingw/$src" "$FEDORA_ARCHIVE/$repo/Packages/m/$src"; then ok=1; break; fi
        done
        [ -n "$ok" ] || { rm -f "$W/mingw/$src"; echo "source_bundle.sh: no source RPM $src found" >&2; exit 1; }
    done
fi
tar -C "$OUT" -cJf "$OUT/ic705-emulator-$VERSION-source.tar.xz" "ic705-emulator-$VERSION-source"
rm -rf "$W"
ls -l "$OUT/ic705-emulator-$VERSION-source.tar.xz"
