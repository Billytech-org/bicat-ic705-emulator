#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build an SD-card image for the IC-705 emulator (SDHI0, `-drive if=sd`, usbhost.py SDIMG=...).

Layout matches an SD-Association-formatted card: MBR with one FAT32-LBA (0x0C) partition at sector
8192 (4 MiB), hidden-sectors field set in the boot sector and its backup. A superfloppy (no MBR) is
NOT accepted by the IC-705 firmware: it reads sector 0, rejects it and reports "No SD card".
Total size must be a power of two (QEMU's sd-card enforces it).

usage: mksdimg.py OUT.img [--size-mib 256] [--cluster-kb 32] [--dir SRC_DIR:/DEST/PATH ...]
  e.g. mksdimg.py sd705.img --dir icap_bundle:/IC-705/Apps
Needs pyfatfs (pip install --target <dir> pyfatfs "setuptools<81").
"""
import argparse, os, struct
from pyfatfs.PyFat import PyFat
from pyfatfs.PyFatFS import PyFatFS

ap = argparse.ArgumentParser()
ap.add_argument("out"); ap.add_argument("--size-mib", type=int, default=256)
ap.add_argument("--cluster-kb", type=int, default=0, help="FAT32 cluster size (pyfatfs picks 4 KB below 8 GB; a 32 GB card has 32 KB)")
ap.add_argument("--dir", action="append", default=[], help="LOCAL_DIR:/PATH/ON/CARD")
a = ap.parse_args()
DISK = a.size_mib * 1024 * 1024
assert DISK & (DISK - 1) == 0, "size must be a power of two"
START = 8192
PSEC = DISK // 512 - START
part = a.out + ".part"
open(part, "wb").truncate(PSEC * 512)
if a.cluster_kb:                                # the radio's FS walks cluster chains on seeks: match a real card's cluster size
    import inspect, textwrap, pyfatfs.PyFat as _m
    src = textwrap.dedent(inspect.getsource(PyFat.mkfs)).replace("(16777216, 8)", "(16777216, %d)" % (a.cluster_kb * 2)).replace("(33554432, 16)", "(33554432, %d)" % (a.cluster_kb * 2))
    src = "class PyFat:\n" + textwrap.indent(src, "    ")        # compiled in a class named PyFat: __private names mangle
    ns = {}; exec(compile(src, "mkfs", "exec"), vars(_m), ns); PyFat.mkfs = ns["PyFat"].mkfs
pf = PyFat(); pf.mkfs(part, fat_type=PyFat.FAT_TYPE_FAT32, size=PSEC * 512, label="IC705SD"); pf.close()
fs = PyFatFS(part)
for spec in a.dir:
    src, dest = spec.split(":", 1)
    def copy(src, dest):                        # recursive: folders (e.g. Apps/LOGS) are created on the card
        fs.makedirs(dest, recreate=True)
        for n in sorted(os.listdir(src)):
            if os.path.isdir(os.path.join(src, n)): copy(os.path.join(src, n), dest.rstrip("/") + "/" + n); continue
            with open(os.path.join(src, n), "rb") as f, fs.openbin(dest.rstrip("/") + "/" + n, "w") as g:
                while True:                     # in 64 MB pieces: map packs are GBs
                    d = f.read(64 << 20)
                    if not d: break
                    g.write(d)
    copy(src, dest)
    print(dest, sorted(fs.listdir(dest)))
fs.close()
with open(part, "r+b") as p:                    # hidden sectors in the boot sector and its backup (streamed: cards are GBs)
    for bs in (0, 6 * 512):
        p.seek(bs + 510)
        if p.read(2) == b"\x55\xaa":
            p.seek(bs + 0x1C); p.write(struct.pack("<I", START))
    # FSInfo free-cluster count: pyfatfs leaves the empty-card value; the radio's SD Card Info trusts it (2026-12-04)
    p.seek(0); bpb = p.read(512)
    bps, spc, rsv, nf = struct.unpack_from("<H", bpb, 11)[0], bpb[13], struct.unpack_from("<H", bpb, 14)[0], bpb[16]
    tot, fsz, fsi = struct.unpack_from("<I", bpb, 32)[0], struct.unpack_from("<I", bpb, 36)[0], struct.unpack_from("<H", bpb, 48)[0]
    ncl = (tot - rsv - nf * fsz) // spc
    p.seek(rsv * bps); fat = memoryview(p.read((ncl + 2) * 4)).cast("I")
    free = sum(1 for c in range(2, ncl + 2) if fat[c] & 0x0FFFFFFF == 0)
    nxt = next((c for c in range(2, ncl + 2) if fat[c] & 0x0FFFFFFF == 0), 0xFFFFFFFF)
    for sec in (fsi, 6 + fsi):
        p.seek(sec * bps); x = bytearray(p.read(bps))
        if x[0:4] == b"RRaA" and x[484:488] == b"rrAa":
            struct.pack_into("<II", x, 488, free, nxt); p.seek(sec * bps); p.write(x)
mbr = bytearray(512)
mbr[446:462] = bytes([0x00, 0xFE, 0xFF, 0xFF, 0x0C, 0xFE, 0xFF, 0xFF]) + struct.pack("<II", START, PSEC)
mbr[510:512] = b"\x55\xaa"
import shutil
with open(a.out, "wb") as f, open(part, "rb") as p:
    f.write(mbr); f.write(b"\0" * (START * 512 - 512)); shutil.copyfileobj(p, f, 64 << 20)
os.remove(part)
print("wrote", a.out, DISK, "bytes")
