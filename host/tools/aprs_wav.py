#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Make a test APRS packet as Bell 202 AFSK audio (1200 baud, mark 1200 Hz / space 2200 Hz), 8 kHz mono WAV.
AX.25 UI frame, HDLC flags, bit stuffing, NRZI, CRC-16/X.25. For feeding an emulated radio's RX audio.
Usage: aprs_wav.py OUT.wav SRC DEST "INFO" [repeat]
Example: aprs_wav.py aprs8k.wav N0CALL-9 APRS "!5128.67N/00000.09W>Hellbilly test" 3"""
import sys, math, wave, array

def ax25_addr(call, last=False):
    c, _, ssid = call.partition('-'); c = c.upper().ljust(6)[:6]
    b = bytes(ord(x) << 1 for x in c)
    return b + bytes([0x60 | ((int(ssid or 0) & 15) << 1) | (1 if last else 0)])

def crc16(data):
    crc = 0xFFFF
    for b in data:
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8408 if (crc ^ b) & 1 else crc >> 1
            b >>= 1
    return crc ^ 0xFFFF

def frame_bits(src, dst, info):
    f = ax25_addr(dst) + ax25_addr(src, last=True) + b'\x03\xf0' + info.encode()
    c = crc16(f); f += bytes([c & 0xFF, c >> 8])
    bits, ones = [], 0
    for b in f:
        for i in range(8):
            bit = (b >> i) & 1; bits.append(bit)
            ones = ones + 1 if bit else 0
            if ones == 5: bits.append(0); ones = 0
    flag = [0, 1, 1, 1, 1, 1, 1, 0]
    return flag * 40 + bits + flag * 4

def afsk(bits, rate=8000, baud=1200, level=0.5):
    out, phase, nrzi, t = array.array('h'), 0.0, 1, 0.0
    spb = rate / baud
    for bit in bits:
        if bit == 0: nrzi ^= 1                      # NRZI: 0 = change
        f = 1200 if nrzi else 2200
        t += spb; n = int(t); t -= n
        for _ in range(n):
            phase += 2 * math.pi * f / rate; out.append(int(level * 32767 * math.sin(phase)))
    return out

if __name__ == '__main__':
    out, src, dst, info = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
    rep = int(sys.argv[5]) if len(sys.argv) > 5 else 3
    a = array.array('h')
    for _ in range(rep):
        a += array.array('h', [0] * 4000); a += afsk(frame_bits(src, dst, info)); a += array.array('h', [0] * 8000)
    w = wave.open(out, 'wb'); w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000); w.writeframes(a.tobytes()); w.close()
    print(out, len(a) / 8000, 's')
