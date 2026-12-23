#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""mkflash.py BODY STOCK_FLASH OUT: put a re-decoded main body (decoded/main_body.clear.bin from make_image.py's
re-decode, 0x9C0000 bytes) into a copy of the stock emulator flash (first 0x600000 at 0, the rest at 0xC00000).
Refuses anything else: feeding the 3.5 MB RAM image (bicat_main.bin) once produced a resized, unbootable flash."""
import sys
body = open(sys.argv[1], 'rb').read(); fl = bytearray(open(sys.argv[2], 'rb').read()); n = len(fl)
if len(body) <= 0x600000 or 0xC00000 + len(body) - 0x600000 > n:
    sys.exit(f'mkflash: body is {len(body):#x} bytes; expected main_body.clear.bin (> 0x600000, fits the flash)')
fl[0:0x600000] = body[0:0x600000]; fl[0xC00000:0xC00000 + len(body) - 0x600000] = body[0x600000:]
assert len(fl) == n
open(sys.argv[3], 'wb').write(fl); print('flash', len(fl), 'ok')
