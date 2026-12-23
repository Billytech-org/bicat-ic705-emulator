#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""One-shot breakpoint via a minimal GDB-RSP client (no gdb needed). Boots the IC-705 image with
-gdb, presses PWRK over QMP, sets ONE breakpoint, waits for the hit, dumps r0-r15/CPSR + stack words,
removes the breakpoint and exits.  usage: rsp_break.py <hex addr> [timeout_s]"""
import socket,subprocess,time,os,json,sys,struct
H=os.path.expanduser("~")
QEMU=f"{H}/ic705-emu/qemu-machine/qemu-src/build/qemu-system-arm"
FLASH=f"{H}/ic705-emu/ic705_E140_flash.bin"; QS=f"/tmp/rsp{os.getpid()}.sock"; PORT=12000+os.getpid()%1000
KIND,LEN=("2",2) if sys.argv[1].startswith("w:") else ("0",4); BP=int(sys.argv[1].split(":")[-1],16); TMO=float(sys.argv[2]) if len(sys.argv)>2 else 120
p=subprocess.Popen([QEMU,"-M","rz-a1h","-nographic","-kernel",FLASH,"-serial","none","-monitor","none",
 "-icount","shift=1,sleep=off","-qmp",f"unix:{QS},server,nowait","-gdb",f"tcp:127.0.0.1:{PORT}","-S"],
 stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
for _ in range(80):
    try: q=socket.socket(socket.AF_UNIX);q.connect(QS);break
    except OSError: time.sleep(0.2)
q.recv(65536);q.send(b'{"execute":"qmp_capabilities"}');q.recv(65536)
q.send(json.dumps({"execute":"qom-set","arguments":{"path":"/machine/gpio","property":"pwrk-pressed","value":True}}).encode());q.recv(65536)
g=socket.create_connection(("127.0.0.1",PORT)); g.settimeout(TMO)
def pkt(body):
    g.sendall(f"${body}#{sum(body.encode())&0xff:02x}".encode())
def rx():
    buf=b""
    while True:
        buf+=g.recv(65536)
        if b"$" in buf:
            i=buf.index(b"$")
            if b"#" in buf[i:] and len(buf)>=buf.index(b"#",i)+3:
                body=buf[i+1:buf.index(b"#",i)].decode(); g.sendall(b"+"); return body
def cmd(body): pkt(body); return rx()
print("status:",cmd("?"))                       # started paused (-S)
print("Z:",cmd(f"Z{KIND},{BP:x},{LEN}")); t0=time.time()
SKIP=int(os.environ.get("SKIP_BELOW","0"),16)
for n in range(int(os.environ.get("MAXHITS","1"))):
    pkt("c")
    try: stop=rx()
    except socket.timeout: print("no (further) hit within timeout"); p.terminate(); sys.exit()
    regs=bytes.fromhex(cmd("g")); r=struct.unpack_from("<16I",regs)
    print(f"hit {n} after {time.time()-t0:.1f}s wall: pc={r[15]:08x} lr={r[14]:08x} val={cmd(f'm{BP:x},{LEN}')}")
    if r[15]>=SKIP: break
    cmd(f"z{KIND},{BP:x},{LEN}"); cmd("s"); cmd(f"Z{KIND},{BP:x},{LEN}")   # step past, re-arm
print("HIT (reporting this one)")
print(" ".join(f"r{i}={v:08x}" for i,v in enumerate(r)))
sp=r[13]; m=bytes.fromhex(cmd(f"m{sp:x},100")); w=struct.unpack_from("<64I",m)
print("stack words that look like code addrs (0x2000_0000-0x2037_0000):")
for i,v in enumerate(w):
    if 0x20005000<=v<0x20370000: print(f"  [sp+0x{i*4:03x}] {v:08x}")
for spec in os.environ.get("MEM","").split():
    a,n=spec.split(":"); a=int(a,16); n=int(n,16)
    print(f"  mem {a:08x}: {cmd(f'm{a:x},{n:x}')}")
cmd(f"z{KIND},{BP:x},{LEN}"); p.terminate()
