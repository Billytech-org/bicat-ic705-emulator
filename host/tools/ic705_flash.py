#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""ic705_flash.py: the emulator's flash image and settings EEPROM, made from your own copy of Icom's IC-705
firmware update file (705E140.dat, 705J140.dat, ...: the file Icom publishes for owners of the radio).

    ic705_flash.py flash UPDATE.dat OUT.bin       64 MiB flash image of a factory radio, for qemu-system-arm -kernel
    ic705_flash.py eeprom DIR [--force]           four blank 64 KiB settings EEPROM blocks DIR/ee705_{0..3}.bin
                                                  (the firmware writes its defaults into them on the first boot)

Nothing of Icom's is in this program or in the repository: it reads the update file you supply and writes the
results on your computer only. Do not publish them: they contain Icom's firmware.

The update file (a container): a 0x64-byte clear header whose u32 at 0x38 is the length of the scrambled domain
(0x9C0000), the domain, the MD5 of the domain as stored, then further components (not used here). The domain is
scrambled byte by byte with feedback on the previous clear byte:

    clear[n] = stored[n] XOR ((clear[n-1] + n - 0x19) mod 256)     n = file offset, clear[0x63] = V
    V = the sum of the header's version field (bytes 4..11, e.g. "4.52-E00") mod 256

The clear domain (the body) starts with the bootstrap (its first two words are the ARM instruction 0xE59FF018,
LDR PC, [PC, #0x18]), then the main image section from 0x10000 and the resources from 0x600000. A factory radio's flash holds
body[0, 0x600000) at 0 (bootstrap and firmware slot A), slot B (0x600000..0xBF0000) empty with its marker at
0xBF0000 erased, and body[0x600000, end) at 0xC00000. The emulator maps 64 MiB of flash; the rest is 0xFF.
"""
import argparse, hashlib, os, sys

HEADER_LEN = 0x64
DOMAIN_LEN = 0x9C0000
DOMAIN_FIELD = 0x38
DIGEST_LEN = 16
KEY = 0x19
VERSION = slice(4, 12)
VECTORS = bytes.fromhex('18f09fe518f09fe5')
SLOT_A_END = 0x600000                 # body [0, 0x600000) -> flash 0 (bootstrap + slot A)
RESOURCES = 0xC00000                  # body [0x600000, end) -> flash 0xC00000
FLASH_LEN = 64 << 20
EE_BLOCKS, EE_LEN = 4, 0x10000


class Refused(Exception):
    pass


class Update:
    def __init__(self, body, version):
        self.body, self.version = body, version


def feedback_init(header):
    return sum(header[VERSION]) & 0xFF


def scramble(clear, init, start=HEADER_LEN):
    """stored bytes of a clear domain (every clear byte is known, so the key stream is built at once)"""
    n = len(clear)
    prev = bytes([init]) + bytes(clear[:-1])
    stream = bytearray(n)
    for r in range(256):
        add = (start + r - KEY) & 0xFF
        stream[r::256] = prev[r::256].translate(bytes((x + add) & 0xFF for x in range(256)))
    return (int.from_bytes(stream, 'little') ^ int.from_bytes(clear, 'little')).to_bytes(n, 'little')


def descramble(stored, init, start=HEADER_LEN):
    out = bytearray(len(stored))
    p, k = init, (start - KEY) & 0xFF
    for i, c in enumerate(stored):
        p = c ^ ((p + k + i) & 0xFF)
        out[i] = p
    return bytes(out)


def open_update(raw):
    """the clear body of an IC-705 update file; Refused if it is not one or is damaged"""
    end = HEADER_LEN + DOMAIN_LEN
    if len(raw) < end + DIGEST_LEN:
        raise Refused(f'too short for an IC-705 update file ({len(raw)} bytes)')
    header = raw[:HEADER_LEN]
    if int.from_bytes(header[DOMAIN_FIELD:DOMAIN_FIELD + 4], 'little') != DOMAIN_LEN:
        raise Refused('the header does not give the IC-705 domain length (0x9C0000)')
    domain = raw[HEADER_LEN:end]
    if hashlib.md5(domain).digest() != raw[end:end + DIGEST_LEN]:
        raise Refused('the digest does not match: the file is damaged or not an official update file')
    body = descramble(domain, feedback_init(header))
    if body[:8] != VECTORS:
        raise Refused('the bootstrap does not start with the ARM vectors: not an IC-705 update file')
    return Update(body, header[VERSION].decode('ascii', 'replace'))


def stock_flash(body):
    fl = bytearray(b'\xff' * FLASH_LEN)
    fl[0:SLOT_A_END] = body[0:SLOT_A_END]
    fl[RESOURCES:RESOURCES + len(body) - SLOT_A_END] = body[SLOT_A_END:]
    return bytes(fl)


def blank_eeprom(folder, force=False):
    names = [os.path.join(folder, f'ee705_{i}.bin') for i in range(EE_BLOCKS)]
    have = [n for n in names if os.path.exists(n)]
    if have and not force:
        raise Refused(f"{', '.join(os.path.basename(n) for n in have)} already in {folder} (your settings): --force "
                      'replaces them')
    os.makedirs(folder, exist_ok=True)
    for n in names:
        with open(n, 'wb') as f:
            f.write(b'\xff' * EE_LEN)
    return names


def write_atomic(path, data):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    tmp = path + '.part'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, path)


def main(argv=None):
    ap = argparse.ArgumentParser(description='IC-705 emulator flash image and settings EEPROM from your own update file')
    sub = ap.add_subparsers(dest='cmd', required=True)
    f = sub.add_parser('flash', help='64 MiB flash image of a factory radio')
    f.add_argument('update'); f.add_argument('out')
    e = sub.add_parser('eeprom', help='four blank settings EEPROM blocks')
    e.add_argument('folder'); e.add_argument('--force', action='store_true')
    a = ap.parse_args(argv)
    try:
        if a.cmd == 'flash':
            with open(a.update, 'rb') as fh:
                u = open_update(fh.read())
            write_atomic(a.out, stock_flash(u.body))
            print(f'ic705_flash: {a.out}: 64 MiB flash, firmware {u.version} in slot A (from {os.path.basename(a.update)})')
        else:
            blank_eeprom(a.folder, a.force)
            print(f'ic705_flash: {a.folder}: ee705_0..3.bin, blank (the firmware writes its defaults on the first boot)')
    except Refused as x:
        print(f'ic705_flash: refused: {x}')
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
