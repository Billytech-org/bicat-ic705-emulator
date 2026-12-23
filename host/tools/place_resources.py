#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Place the IC-705 main-body resource segment (fonts) into an emulator flash image.

main_body.clear.bin (decoded from 705Exxx.dat) is two segments:
  body[0x000000:0x600000] -> flash 0x18000000  (program; already placed by the repack)
  body[0x600000:end]      -> flash 0x18C00000  (resources: length-prefixed TrueType fonts,
                                                 0x18C00004 3.8 MB main font, 0x18FA258C small font)
Derived from the firmware's FreeType calls: TxtRender_FT2_Create(base=0x18C00004 / 0x18FA258C,
size=*(base-4)). Without this segment every FT_New_Memory_Face fails (error 6) and no text renders.
usage: place_resources.py main_body.clear.bin flash.bin   (edits flash.bin in place)"""
import sys
body = open(sys.argv[1], 'rb').read()
seg = body[0x600000:]
with open(sys.argv[2], 'r+b') as f:
    f.seek(0xC00000); f.write(seg)
print(f"placed {len(seg):#x} bytes at flash 0x18C00000 (body 0x600000..{len(body):#x})")
