#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import socket, subprocess, time, os, json, re
HOME=os.path.expanduser("~")
QEMU=f"{HOME}/ic705-emu/qemu-machine/qemu-src/build/qemu-system-arm"
FLASH=f"{HOME}/ic705-emu/ic705_E140_flash.bin"
SOCK="/tmp/ic705qmp3.sock"
if os.path.exists(SOCK): os.remove(SOCK)
p=subprocess.Popen([QEMU,"-M","rz-a1h","-nographic","-kernel",FLASH,"-serial","none",
  "-monitor","none","-icount","shift=1,sleep=off","-qmp",f"unix:{SOCK},server,nowait"],
  stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
def conn():
    for _ in range(50):
        try:
            s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM);s.settimeout(8);s.connect(SOCK);break
        except OSError: time.sleep(0.2)
    s.recv(65536);s.send(b'{"execute":"qmp_capabilities"}');s.recv(65536);return s
def q(s,execute,**a):
    s.send(json.dumps({"execute":execute,"arguments":a}).encode())
    buf=""
    while True:
        buf+=s.recv(65536).decode()
        for line in buf.splitlines():
            line=line.strip()
            if not line: continue
            try: obj=json.loads(line)
            except: continue
            if "return" in obj: return obj["return"]
            if "error" in obj: return {"__error__":obj["error"]}
def hmp(s,line): return q(s,"human-monitor-command",**{"command-line":line})
s=conn()
q(s,"qom-set",path="/machine/gpio",property="pwrk-pressed",value=True)
time.sleep(12)
pcs=[]
for i in range(6):
    q(s,"stop")
    reg=hmp(s,"info registers")
    reg=reg if isinstance(reg,str) else json.dumps(reg)
    m=re.search(r"R15=([0-9a-fA-F]{8})", reg) or re.search(r"\bpc=?\s*0?x?([0-9a-fA-F]{8})", reg, re.I)
    pc=m.group(1) if m else "????"
    pcs.append(pc); print(f"  sample {i}: PC=0x{pc}")
    q(s,"cont"); time.sleep(1)
print("distinct PCs:", sorted(set(pcs)))
q(s,"stop")
reg=hmp(s,"info registers"); reg=reg if isinstance(reg,str) else json.dumps(reg)
print("=== register snapshot ==="); print(reg[:500])
p.terminate()
