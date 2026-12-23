#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode a USB configuration descriptor (hex) as captured from the emulated IC-705."""
import sys
d=bytes.fromhex(sys.argv[1]); i=0
CS={0x00:"CDC Header",0x01:"CDC CallMgmt",0x02:"CDC ACM",0x06:"CDC Union"}
while i<len(d):
    L,t=d[i],d[i+1]; b=d[i:i+L]
    if t==2: print(f"CONFIG  total={b[2]|b[3]<<8} nIF={b[4]} cfg={b[5]} attr=0x{b[7]:02x} maxpower={b[8]*2}mA")
    elif t==0x0b: print(f"  IAD   firstIF={b[2]} count={b[3]} class={b[4]:02x}/{b[5]:02x}/{b[6]:02x}")
    elif t==4: print(f"  IF {b[2]} alt={b[3]} nEP={b[4]} class={b[5]:02x}/{b[6]:02x}/{b[7]:02x}")
    elif t==0x24: print(f"    {CS.get(b[2],'CS 0x%02x'%b[2])}: {b[3:].hex(' ')}")
    elif t==5:
        a=b[2]; ty=["ctrl","iso","bulk","intr"][b[3]&3]
        print(f"    EP 0x{a:02x} {'IN ' if a&0x80 else 'OUT'} {ty} maxp={b[4]|b[5]<<8} interval={b[6]}")
    else: print("  ?", b.hex(' '))
    i+=L
print(f"parsed {i} of {len(d)} bytes")
