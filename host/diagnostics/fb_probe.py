#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import socket, subprocess, time, os, sys
HOME=os.path.expanduser("~")
QEMU=f"{HOME}/ic705-emu/qemu-machine/qemu-src/build/qemu-system-arm"
FLASH=f"{HOME}/ic705-emu/ic705_E140_flash.bin"
SOCK="/tmp/ic705qmp.sock"
VDC50_BASE=0xFCFF7400
PLANES=[("GR0",0x200),("GR1",0x900),("GR2",0x300),("GR3",0x380),("GR_VIN",0xA00),("GR_OIR",0xB80)]
GPIO_PATH="/machine/gpio"
if os.path.exists(SOCK): os.remove(SOCK)
p=subprocess.Popen([QEMU,"-M","rz-a1h","-nographic","-kernel",FLASH,"-serial","none",
  "-monitor","none","-icount","shift=1,sleep=off","-qmp",f"unix:{SOCK},server,nowait"],
  stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
def qmp_open(sp):
    for _ in range(50):
        try:
            s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM); s.settimeout(8); s.connect(sp); break
        except OSError: time.sleep(0.2)
    else: raise SystemExit("qmp connect failed")
    s.recv(65536); s.send(b'{"execute":"qmp_capabilities"}'); s.recv(65536); return s
def cmd(s,execute,**a):
    import json
    s.send(json.dumps({"execute":execute,"arguments":a}).encode())
    while True:
        r=json.loads(s.recv(65536).decode().splitlines()[-1] if False else s.recv(65536).decode().split("\r\n")[0])
        return r
def hmp(s,line):
    import json
    s.send(json.dumps({"execute":"human-monitor-command","arguments":{"command-line":line}}).encode())
    buf=b""
    while b'"return"' not in buf and b'"error"' not in buf: buf+=s.recv(65536)
    return json.loads(buf.decode().strip().split("\n")[-1]).get("return","")
def ru32(s,addr):
    try: return int(hmp(s,f"xp /1xw 0x{addr:x}").strip().split()[1],16)
    except Exception: return -1
s=qmp_open(SOCK)
# press power button
import json
s.send(json.dumps({"execute":"qom-set","arguments":{"path":GPIO_PATH,"property":"pwrk-pressed","value":True}}).encode())
s.recv(65536)
print("booting (icount shift=1,sleep=off); waiting 20s emulated...")
time.sleep(20)
s.send(json.dumps({"execute":"stop"}).encode()); s.recv(65536)
print(f"{'plane':8} {'FLM2 (framebuffer ptr)':24} status")
anyactive=False
for name,block in PLANES:
    flm2=ru32(s,VDC50_BASE+block+0x0C)
    active = flm2 not in (0,-1,0xffffffff)
    anyactive = anyactive or active
    print(f"{name:8} 0x{flm2 & 0xffffffff:08x}{'':14} {'ACTIVE <-- drawing!' if active else ''}")
print()
print("RESULT:", "firmware reached a DRAWING state (a plane is active)" if anyactive
      else "no active plane yet (may need longer / different boot branch)")
p.terminate()
