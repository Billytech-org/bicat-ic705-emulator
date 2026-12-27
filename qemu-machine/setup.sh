#!/bin/sh
# SPDX-License-Identifier: MIT
# Build qemu-system-arm with the rz-a1h machine (-M rz-a1h, the IC-705 main board).
#   qemu-machine/setup.sh          fetch QEMU v11.1.1, patch, configure, build
#   qemu-machine/setup.sh build    rebuild only
#
# Environment (all optional):
#   QEMU_SRC        where the QEMU tree lives / is created (default qemu-machine/qemu-src)
#   QEMU_FROM       where the QEMU source comes from:
#                     (unset)     git clone of tag v11.1.1, checked against the pinned commit
#                     download    the release tarball from download.qemu.org, checked
#                                 against the pinned SHA-256
#                     a directory or a tarball (.tar.xz/.tar.gz/.tar.bz2) you already have
#   QEMU_GIT        clone URL (default https://gitlab.com/qemu-project/qemu.git)
#   QEMU_BUILD      build directory (default $QEMU_SRC/build)
#   QEMU_CROSS      cross-compiler prefix, e.g. x86_64-w64-mingw32- for a Windows build
#                   (QEMU_BUILD then defaults to $QEMU_SRC/build-<prefix>)
#   QEMU_CONFIGURE  extra arguments for QEMU's configure
#   JOBS            ninja parallelism (default: ninja's own)
# Needs: git (or a tarball), a C compiler, python3 (>= 3.9) with venv, ninja, pkg-config,
# patch, glib-2.0 and pixman development files. Only hw-arm-build.patch is applied; the
# other patches in patches/ are optional debugging traces.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=${QEMU_SRC:-$HERE/qemu-src}
QEMU_TAG=v11.1.1
QEMU_COMMIT=c3d48b7d1e89604920e5b81b91140c2ad39a1943
QEMU_TARBALL=https://download.qemu.org/qemu-11.1.1.tar.xz
QEMU_TARBALL_SHA256=079ffbff8a7111bbc89022107cbabf3bbfd614d5fc9d7cc675991196aca12482
QEMU_GIT=${QEMU_GIT:-https://gitlab.com/qemu-project/qemu.git}
CROSS=${QEMU_CROSS:-}
if [ -n "$CROSS" ]; then
    BUILD=${QEMU_BUILD:-$SRC/build-${CROSS%-}}
else
    BUILD=${QEMU_BUILD:-$SRC/build}
fi
# Keep in sync with the files() list in patches/hw-arm-build.patch.
FILES="adc.c dmac.c dmac_hi.c dsp_ctl.c dsp_link.c fake_dsp.c fake_dsp.h fake_fpga.c fake_fpga.h gpio.c l2c.c
       mmc.c mtu2.c openvg.c ostm.c riic.c rspi2.c rx8803.c rz_a1h.c rz_a1h.h rza1h_debug.h scif.c sdhi.c
       spibsc.c ssif.c stbc.c usb_rza1.c vdc5.c wdt.c"

command -v ninja >/dev/null || { echo "setup.sh: ninja not found (install ninja-build)" >&2; exit 1; }
sha256() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }

if [ "${1:-}" != build ]; then
    if [ ! -d "$SRC" ]; then
        case "${QEMU_FROM:-}" in
        "")
            git clone --depth 1 --branch "$QEMU_TAG" "$QEMU_GIT" "$SRC"
            got=$(git -C "$SRC" rev-parse HEAD)
            if [ "$got" != "$QEMU_COMMIT" ]; then
                echo "setup.sh: $QEMU_TAG is $got, expected $QEMU_COMMIT; refusing to build" >&2
                exit 1
            fi
            ;;
        download)
            tb=$HERE/qemu-11.1.1.tar.xz
            [ -f "$tb" ] || curl -fL --retry 3 -o "$tb" "$QEMU_TARBALL"
            if [ "$(sha256 "$tb")" != "$QEMU_TARBALL_SHA256" ]; then
                echo "setup.sh: $tb does not match the pinned SHA-256; delete it and retry" >&2
                exit 1
            fi
            mkdir -p "$SRC"
            tar -xf "$tb" -C "$SRC" --strip-components=1
            ;;
        *)
            mkdir -p "$SRC"
            if [ -d "$QEMU_FROM" ]; then
                cp -a "$QEMU_FROM/." "$SRC/"
            else
                tar -xf "$QEMU_FROM" -C "$SRC" --strip-components=1
            fi
            ;;
        esac
    fi
    if [ "$(cat "$SRC/VERSION" 2>/dev/null)" != "${QEMU_TAG#v}" ]; then
        echo "setup.sh: $SRC is not QEMU ${QEMU_TAG#v} (VERSION says $(cat "$SRC/VERSION" 2>/dev/null))" >&2
        exit 1
    fi
    pt=$HERE/patches/hw-arm-build.patch            # skipped if already applied
    if patch -p1 -d "$SRC" --dry-run -s -f < "$pt" >/dev/null 2>&1; then
        patch -p1 -d "$SRC" -s -f < "$pt"
    fi
    for f in $FILES; do
        ln -sf "$HERE/src/$f" "$SRC/hw/arm/$f"
    done
    mkdir -p "$BUILD"
    # shellcheck disable=SC2086
    (cd "$BUILD" && "$SRC/configure" --target-list=arm-softmmu --disable-werror --disable-docs \
        ${CROSS:+--cross-prefix="$CROSS"} ${QEMU_CONFIGURE:-} > "$BUILD/configure.log" 2>&1) || {
        echo "setup.sh: configure failed, see $BUILD/configure.log" >&2; tail -20 "$BUILD/configure.log" >&2; exit 1; }
fi
case "$CROSS" in
*mingw*) TARGETS=qemu-system-arm.exe ;;
*) TARGETS=qemu-system-arm ;;
esac
# shellcheck disable=SC2086
cd "$BUILD" && ninja ${JOBS:+-j "$JOBS"} $TARGETS
echo "built $(ls -d "$BUILD"/qemu-system-arm "$BUILD"/qemu-system-arm.exe 2>/dev/null | head -1)"
