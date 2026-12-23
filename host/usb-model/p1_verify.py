#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""USB P1 verification: 90s boot with USB write trace; PC histogram (compare to baseline
20261123T063726Z_longboot_90s_final), GIC ID 73 enable/priority, USB register snapshot."""
import socket,subprocess,time,os,json,re
from collections import Counter
H=os.path.expanduser("~")
QEMU=f"{H}/ic705-emu/qemu-machine/qemu-src/build/qemu-system-arm"
FLASH=f"{H}/ic705-emu/ic705_E140_flash.bin"; SOCK="/tmp/p1v.sock"; TR="/tmp/p1_usbtrace.txt"
if os.path.exists(SOCK): os.remove(SOCK)
env=dict(os.environ, RZA1H_USB_TRACE="0")
p=subprocess.Popen([QEMU,"-M","rz-a1h","-nographic","-kernel",FLASH,"-serial","none","-monitor","none",
 "-icount","shift=1,sleep=off","-qmp",f"unix:{SOCK},server,nowait"],
 stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=open(TR,"w"),env=env)
for _ in range(80):
    try: s=socket.socket(socket.AF_UNIX);s.settimeout(12);s.connect(SOCK);break
    except OSError: time.sleep(0.2)
s.recv(65536);s.send(b'{"execute":"qmp_capabilities"}');s.recv(65536)
def q(e,**a):
    s.send(json.dumps({"execute":e,"arguments":a}).encode());buf=""
    while True:
        buf+=s.recv(65536).decode()
        for ln in buf.splitlines():
            try:o=json.loads(ln)
            except:continue
            if "return" in o:return o["return"]
            if "error" in o:return o
hmp=lambda l:(lambda r:r if isinstance(r,str) else "")(q("human-monitor-command",**{"command-line":l}))
q("qom-set",path="/machine/gpio",property="pwrk-pressed",value=True)
time.sleep(90)
pcs=[]
for _ in range(60):
    q("stop");r=hmp("info registers");m=re.search(r"R15=([0-9a-f]{8})",r)
    pcs.append(int(m.group(1),16) if m else 0);q("cont");time.sleep(0.15)
print(f"after 90s boot: {len(set(pcs))} distinct PCs over 60 samples")
for pc,n in Counter(pcs).most_common(12): print(f"  {n:2}x 0x{pc:08x}")
VDC=0xFCFF7400; act=[]
for name,blk in [("GR0",0x200),("GR1",0x900),("GR2",0x300),("GR3",0x380)]:
    try: v=int(hmp(f"xp /1xw 0x{VDC+blk+0xc:x}").split()[1],16)
    except: v=0
    if v not in (0,0xffffffff): act.append(f"{name}=0x{v:08x}")
print("active display planes:", act if act else "NONE (no screen drawn)")
q("stop")
w=lambda a:int(hmp(f"xp /1xw 0x{a:x}").split()[1],16)
h=lambda a:int(hmp(f"xp /1xh 0x{a:x}").split()[1],16)
en2=w(0xE8201108); pri=w(0xE8201448)
print(f"GICD_ISENABLER2=0x{en2:08x}  bit9(ID73)={(en2>>9)&1}   IPRIORITYR[0x448]=0x{pri:08x} -> ID73 prio byte=0x{(pri>>8)&0xff:02x}")
print("qom /machine/usb0 vbus =", q("qom-get",path="/machine/usb0",property="vbus"))
U=0xE8010000
for n,o in [("SYSCFG0",0),("SYSSTS0",4),("DVSTCTR0",8),("CFIFOSEL",0x20),("CFIFOCTR",0x22),("INTENB0",0x30),
            ("INTENB1",0x32),("BRDYENB",0x36),("NRDYENB",0x38),("BEMPENB",0x3a),("INTSTS0",0x40),("INTSTS1",0x42),
            ("BRDYSTS",0x46),("NRDYSTS",0x48),("BEMPSTS",0x4a),("DCPCFG",0x5c),("DCPMAXP",0x5e),("DCPCTR",0x60),
            ("PIPESEL",0x64),("SUSPMODE",0x102)]:
    print(f"  {n:9} +0x{o:03x} = 0x{h(U+o):04x}")
p.terminate(); p.wait()
lines=open(TR).read().splitlines()
print(f"--- USB trace: {len(lines)} lines (cap 3000) ---")
offs=Counter(re.search(r"\+0x([0-9a-f]+)",l).group(1) for l in lines if "w16" in l)
print("writes per offset:", dict(sorted(offs.items())))
print("--- first 150 trace lines ---"); print("\n".join(lines[:150]))
print("--- last 20 trace lines ---"); print("\n".join(lines[-20:]))
