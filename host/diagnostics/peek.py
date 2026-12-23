#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Boot the IC-705 image, wait, then read addresses/registers via QMP (GDB-free).
usage: peek.py <wait_s> <spec>...   spec = b:ADDR | h:ADDR | w:ADDR  (byte/half/word)
       env FLASH overrides the flash image."""
import socket, subprocess, time, os, json, re, sys
H=os.path.expanduser("~")
QEMU=f"{H}/ic705-emu/qemu-machine/qemu-src/build/qemu-system-arm"
FLASH=os.environ.get("FLASH",f"{H}/ic705-emu/ic705_E140_flash.bin")
SOCK=f"/tmp/peek{os.getpid()}.sock"
p=subprocess.Popen([QEMU,"-M","rz-a1h","-nographic","-kernel",FLASH,"-serial","none","-monitor","none",
  "-icount","shift=1,sleep=off","-qmp",f"unix:{SOCK},server,nowait"],
  stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
for _ in range(80):
    try: s=socket.socket(socket.AF_UNIX);s.settimeout(10);s.connect(SOCK);break
    except OSError: time.sleep(0.2)
s.recv(65536);s.send(b'{"execute":"qmp_capabilities"}');s.recv(65536)
def q(e,**a):
    s.send(json.dumps({"execute":e,"arguments":a}).encode());buf=""
    while True:
        buf+=s.recv(65536).decode()
        for ln in buf.splitlines():
            try:o=json.loads(ln)
            except: continue
            if "return" in o: return o["return"]
            if "error" in o: return {"error":o["error"]}
hmp=lambda l: q("human-monitor-command",**{"command-line":l})
q("qom-set",path="/machine/gpio",property="pwrk-pressed",value=True)
time.sleep(float(sys.argv[1])); q("stop")
r=hmp("info registers"); g=lambda n: (re.search(n+r"=([0-9a-f]{8})",r) or [None,"?"])[1]
print(f"PC=0x{g('R15')} LR=0x{g('R14')} SP=0x{g('R13')} R0=0x{g('R00')} R1=0x{g('R01')}")
for spec in sys.argv[2:]:
    k,a=spec.split(":"); fmt={"b":"b","h":"h","w":"w"}[k]
    out=hmp(f"xp /1x{fmt} {a}").strip()
    print(f"  {spec:18} {out}")
p.terminate()
