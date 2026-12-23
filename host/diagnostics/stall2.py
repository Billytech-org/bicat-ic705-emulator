#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import socket, subprocess, time, os, json, re
H=os.path.expanduser("~")
QEMU=f"{H}/ic705-emu/qemu-machine/qemu-src/build/qemu-system-arm"
FLASH=f"{H}/ic705-emu/ic705_E140_flash.bin"
SOCK="/tmp/q4.sock"; TRACE=f"{H}/ic705-emu/t2.log"
if os.path.exists(SOCK): os.remove(SOCK)
p=subprocess.Popen([QEMU,"-M","rz-a1h","-nographic","-kernel",FLASH,"-serial","none",
 "-monitor","none","-icount","shift=1,sleep=off","-d","guest_errors","-D",TRACE,
 "-qmp",f"unix:{SOCK},server,nowait"],stdin=subprocess.DEVNULL,
 stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
def conn():
    for _ in range(60):
        try:
            s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM);s.settimeout(8);s.connect(SOCK);break
        except OSError: time.sleep(0.2)
    s.recv(65536);s.send(b'{"execute":"qmp_capabilities"}');s.recv(65536);return s
def q(s,e,**a):
    s.send(json.dumps({"execute":e,"arguments":a}).encode()); buf=""
    while True:
        buf+=s.recv(65536).decode()
        for ln in buf.splitlines():
            ln=ln.strip()
            if not ln: continue
            try: o=json.loads(ln)
            except: continue
            if "return" in o: return o["return"]
            if "error" in o: return o
def hmp(s,l): 
    r=q(s,"human-monitor-command",**{"command-line":l}); return r if isinstance(r,str) else json.dumps(r)
s=conn(); q(s,"qom-set",path="/machine/gpio",property="pwrk-pressed",value=True)
time.sleep(25)
pcs=[]
for i in range(12):
    q(s,"stop"); reg=hmp(s,"info registers")
    m=re.search(r"R15=([0-9a-fA-F]{8})",reg); pcs.append(m.group(1) if m else "?")
    q(s,"cont"); time.sleep(0.4)
from collections import Counter
print("PC histogram over ~5s (after 25s boot):")
for pc,n in Counter(pcs).most_common(): print(f"  {n:2}x  0x{pc}")
# any non-GIC guest errors?
q(s,"stop")
p.terminate(); time.sleep(0.5)
import subprocess as sp
errs=sp.run(["bash","-lc",f"grep -vE 'gic_dist_(write|read)b' {TRACE} 2>/dev/null | sed -E 's/0x[0-9a-f]+/A/g' | sort -u | head -15"],capture_output=True,text=True).stdout
print("non-GIC guest errors (new peripheral divergence?):")
print(errs if errs.strip() else "  (none - only GIC byte-write noise)")
