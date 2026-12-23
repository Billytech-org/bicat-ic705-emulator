#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Virtual-USB-host driver for the IC-705 emulator (P2+). Boots the radio, then runs a
host script against /machine/usb0 'host' over QMP, logging every step + the model's USB
write trace.  usage: usbhost.py <boot_s> <cmd>[;<cmd>...]   (cmd 'wait N' sleeps N s)"""
import socket,subprocess,time,os,json,re,sys
from collections import Counter
H=os.path.expanduser("~")
QEMU=f"{H}/ic705-emu/qemu-machine/qemu-src/build/qemu-system-arm"
FLASH=os.environ.get("FLASH",f"{H}/ic705-emu/ic705_E140_flash.bin")
SOCK=f"/tmp/uh{os.getpid()}.sock"; GDBPORT=13000+os.getpid()%1000; TR="/tmp/usbhost_trace.txt"
os.environ.setdefault("RZA1H_SSIF_HZ","48000")   # IC-705 I2S frame rate (#31)
env=dict(os.environ, RZA1H_USB_TRACE="5000", RZA1H_DEBUG=os.environ.get("RZA1H_DEBUG",""))
EXTRA=[]
if os.environ.get("EE705"):          # persistent RIIC0 settings EEPROM (#21): dir with ee705_{0..3}.bin
    eed=os.path.expanduser(os.environ["EE705"]); os.makedirs(eed,exist_ok=True)
    for n in range(4):
        f=f"{eed}/ee705_{n}.bin"
        if not os.path.exists(f): open(f,"wb").write(b"\xff"*0x10000)
        EXTRA+=["-drive",f"if=none,id=ee705{n},format=raw,file={f}"]
    EXTRA+=["-global","rza1h-riic.ee705-prefix=ee705"]
if os.environ.get("SDIMG"):          # SD card image on SDHI0 (sdhi.c + QEMU sd-card); size = power of two
    EXTRA+=["-drive",f"if=sd,format=raw,file={os.path.expanduser(os.environ['SDIMG'])}"]
# IC-705: the RTC (RX-8803 on RIIC1) and GPS follow the guest's virtual clock, so the radio clock ticks at the
# same rate as the OS tick (ICAP's clock lock needs second edges within +-30 ms). RTC_CLOCK=host restores the old way.
EXTRA+=["-rtc",f"base=utc,clock={'host' if os.environ.get('RTC_CLOCK')=='host' else 'vm'}"]
if os.environ.get("DMACHI_CHMASK"):  # bank-1 DMA channels that really transfer (dmac_hi.c chmask), e.g. 0xa400 = ch10,13,15
    EXTRA+=["-global",f"rza1h-dmac-hi.chmask={int(os.environ['DMACHI_CHMASK'],0)}"]
# VNC=1: QEMU's VNC server with WebSocket (display :0 -> ws port 5700) for the noVNC browser viewer
if os.environ.get("QEMU_EXTRA"):     # extra QEMU arguments, e.g. the firmware-update rig's -global rza1h-spibsc.* (#42)
    import shlex; EXTRA+=shlex.split(os.environ["QEMU_EXTRA"])
DISP=["-display","none","-vnc","127.0.0.1:0,websocket=on"] if os.environ.get("VNC") else ["-nographic"]
p=subprocess.Popen([QEMU,"-M","rz-a1h",*DISP,"-kernel",FLASH,"-serial","none","-monitor","none",*EXTRA,
 "-icount","shift=1,sleep=off","-qmp",f"unix:{SOCK},server,nowait","-gdb",f"tcp:127.0.0.1:{GDBPORT}"],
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
            if "event" in o and o["event"] not in EVSEEN:
                EVSEEN.add(o["event"]); print(f"    !! QMP EVENT {o['event']} t={time.time()-T0:.1f}s {o.get('data','')}")
            if "return" in o:return o["return"]
            if "error" in o:return o
EVSEEN=set(); T0=time.time()
hmp=lambda l:(lambda r:r if isinstance(r,str) else "")(q("human-monitor-command",**{"command-line":l}))
def hist(tag,n=30):
    pcs=[]
    for _ in range(n):
        q("stop");r=hmp("info registers");m=re.search(r"R15=([0-9a-f]{8})",r)
        pcs.append(int(m.group(1),16) if m else 0);q("cont");time.sleep(0.1)
    print(f"[{tag}] {len(set(pcs))} distinct PCs:", ", ".join(f"{n}x{pc:08x}" for pc,n in Counter(pcs).most_common(8)))
def rw(a): return int(hmp(f"xp /1xw 0x{a:x}").split()[1],16)
def rb(a): return int(hmp(f"xp /1xb 0x{a:x}").split()[1],16)
def dump():
    """Live CDC app-layer state (FUN_2010f69c / FUN_2010f544 globals, E140)."""
    top=0x20402c14; lat=0x20403424; cnt=0x20401fe4
    out=[f"open(+3)={rb(top+3)} devstate(+0xd)={rb(top+0xd)} connected={rb(0x203809e9)} tick(+0x21)={rb(cnt+0x21)}"]
    for port in (0,1):
        po=rw(top+4+4*port); L=lat+0x50*port
        out.append(f"port{port}: obj=0x{po:08x} obj+0x10={rw(po+0x10) if po else '-'} latched={rw(L)} seen={rw(L+4)} pending={rb(L+8)}")
    print("    DUMP "+" | ".join(out))
if os.environ.get("PWRK_SCHED"):
    # "t:v,t:v,..." wall-clock seconds since start : 1 pressed / 0 released (runs, then boot wait)
    tprev=0.0
    for ev in os.environ["PWRK_SCHED"].split(","):
        t,v=ev.split(":"); t=float(t); time.sleep(max(0,t-tprev)); tprev=t
        q("qom-set",path="/machine/gpio",property="pwrk-pressed",value=bool(int(v)))
        print(f"    PWRK {'pressed' if int(v) else 'released'} at {time.time()-T0:.1f}s")
else:
    q("qom-set",path="/machine/gpio",property="pwrk-pressed",value=True)
if os.environ.get("PWRK_RELEASE"):
    time.sleep(float(os.environ["PWRK_RELEASE"])); q("qom-set",path="/machine/gpio",property="pwrk-pressed",value=False)
    print(f"    PWRK released at {time.time()-T0:.1f}s")
time.sleep(float(sys.argv[1]))
mark=len(open(TR).read().splitlines())
hist("before host")
from collections import deque
CMDQ=deque(sys.argv[2].split(";"))
LIVE=os.path.expanduser(os.environ.get("LIVE_CMD","~/ic705-emu/live_cmd.txt"))   # LIVE_CMD: a second rig (emu_fwupdate.sh) uses its own file   # 'listen': commands appended here run live
while CMDQ:
    cmd=CMDQ.popleft().strip()
    if cmd.startswith("wait"): time.sleep(float(cmd.split()[1])); continue
    if cmd.startswith("listen"):           # listen [SECS] : keep running; execute lines written to ~/ic705-emu/live_cmd.txt
        left=float(cmd.split()[1]) if len(cmd.split())>1 else 1e9
        if left<=0 or p.poll() is not None: continue
        if os.path.exists(LIVE):
            try:
                os.replace(LIVE, LIVE+'.take'); new=open(LIVE+'.take').read(); os.remove(LIVE+'.take')   # rename first: lines appended meanwhile go to a new file (read+remove lost them)
                new=[c for l in new.splitlines() for c in l.split(";") if c.strip()]
                if new and os.environ.get("LISTEN_ECHO","1")=="1": print(f"    listen: {new}", flush=True)
                if "quit" in [c.strip() for c in new]: continue
                CMDQ.extendleft(reversed(new+[f"listen {left-0.05}"])); continue
            except OSError: pass
        time.sleep(0.05); CMDQ.appendleft(f"listen {left-0.05}"); continue
    if cmd=="hist": hist("now"); continue
    if cmd=="dump": dump(); continue
    if cmd.startswith("smcal"):            # smcal : inject S-meter cal points (factory alignment, blank in the emulated EEPROM)
        # X points (raw level) for S0 / S9 / S9+60 of cal sets 0 (HF) and 1 (25 MHz+) at 0x203ebd97 (see emulator/DSP.md)
        cmd="poke 203ebd97 40000002c00340000002c003"
    if cmd.startswith("poke "):            # poke ADDR HEXBYTES : write guest memory via GDB-RSP 'M'
        _a,_h=cmd.split()[1],cmd.split()[2]
        try: int(_a,16); bytes.fromhex(_h); assert _h
        except Exception: print(f"    poke REFUSED (address/data must be hex): {cmd}"); continue
        g=socket.create_connection(("127.0.0.1",GDBPORT)); g.settimeout(10)
        def _pk(b,g=g): g.sendall(f"${b}#{sum(b.encode())&0xff:02x}".encode())
        def _rx(g=g):
            buf=b""
            while True:
                buf+=g.recv(65536)
                if b"$" in buf:
                    i=buf.index(b"$")
                    if b"#" in buf[i:] and len(buf)>=buf.index(b"#",i)+3:
                        g.sendall(b"+"); return buf[i+1:buf.index(b"#",i)].decode()
        _pk("?"); _rx(); _pk(f"M{_a},{len(_h)//2:x}:{_h}"); r_=_rx(); _pk(f"m{_a},{len(_h)//2:x}"); rb_=_rx(); _pk("D")
        try: _rx()
        except Exception: pass
        g.close(); print(f"    poke {_a} <- {_h}: {r_}, readback {rb_}"); continue
    if cmd.startswith("dial "):            # dial N : set main-dial absolute position (MTU2 ch1 phase count)
        print(f"    dial -> {cmd.split()[1]}:", q("qom-set",path="/machine/mtu2",property="dial",value=int(cmd.split()[1]))); continue
    if cmd.startswith("touch "):           # touch X Y : press the touch panel at screen pixel (X,Y) (#26)
        print(f"    touch {cmd.split()[1]},{cmd.split()[2]}:", q("qom-set",path="/machine/gpio",property="touch",value=f"{cmd.split()[1]},{cmd.split()[2]}")); continue
    if cmd=="untouch":                     # untouch : release the touch panel
        print("    untouch:", q("qom-set",path="/machine/gpio",property="touch",value="up"), q("qom-get",path="/machine/gpio",property="touch")); continue
    if cmd.startswith("tap "):             # tap X Y : press, hold 0.6 s, release
        x,y=cmd.split()[1:3]; q("qom-set",path="/machine/gpio",property="touch",value=f"{x},{y}"); time.sleep(0.6)
        q("qom-set",path="/machine/gpio",property="touch",value="up"); print(f"    tap {x},{y}:", q("qom-get",path="/machine/gpio",property="touch")); continue
    if cmd.startswith("adc "):             # adc N V : ADC channel N reads V (10-bit); V>1023 = model default (#27)
        print(f"    adc {cmd.split()[1]}={cmd.split()[2]}:", q("qom-set",path="/machine/adc",property=f"an{cmd.split()[1]}",value=int(cmd.split()[2],0))); continue
    if cmd.startswith("keys "):            # keys V : set the sub-CPU key bitmap (rows 0/1) without releasing
        print(f"    keys705={cmd.split()[1]}:", q("qom-set",path="/machine/scif3",property="keys705",value=int(cmd.split()[1],0))); continue
    if cmd.startswith("key "):             # key BIT [SECS] : hold sub-CPU front key bit 0..15 (rows 0/1) then release (#28)
        b=int(cmd.split()[1]); hold=float(cmd.split()[2]) if len(cmd.split())>2 else 0.8
        q("qom-set",path="/machine/scif3",property="keys705",value=1<<b); time.sleep(hold)
        q("qom-set",path="/machine/scif3",property="keys705",value=0); print(f"    key bit {b} pressed {hold}s"); continue
    if cmd.startswith("keyadc "):          # keyadc CH V [SECS] : hold a ladder key (ADC CH at V) then release
        ch,v=cmd.split()[1:3]; hold=float(cmd.split()[3]) if len(cmd.split())>3 else 0.8
        q("qom-set",path="/machine/adc",property=f"an{ch}",value=int(v)); time.sleep(hold)
        q("qom-set",path="/machine/adc",property=f"an{ch}",value=1023); print(f"    ladder AN{ch}={v} pressed {hold}s"); continue
    if cmd.startswith("enc "):             # enc N STEPS : turn knob encoder N (0..2) by STEPS detents (#29)
        print(f"    enc {cmd.split()[1]} {cmd.split()[2]}:", q("qom-set",path="/machine/gpio",property="enc",value=f"{cmd.split()[1]},{cmd.split()[2]}")); continue
    if cmd.startswith("dialrel "):         # dialrel D : turn the main dial D counts relative (4 counts = 1 detent)
        cur=q("qom-get",path="/machine/mtu2",property="dial"); cur=cur if isinstance(cur,int) else 0
        q("qom-set",path="/machine/mtu2",property="dial",value=(cur+int(cmd.split()[1]))&0xffffffff); continue
    if cmd.startswith("qomset "):          # qomset PATH PROP VALUE : generic QOM string/int set (e.g. /machine/ssif af-tone 700:0.1)
        _p,_k,_v=cmd.split(None,3)[1:4]; _v=(lambda x: int(x,0) if __import__('re').fullmatch(r'-?(0x[0-9a-fA-F]+|\d+)',x) else x)(_v)
        print(f"    qomset {_p} {_k}={_v}:", q("qom-set",path=_p,property=_k,value=_v)); continue
    if cmd.startswith("usbwait"):          # usbwait [SECS] : wait until the firmware's USB driver is up (INTENB0 != 0)
        lim=float(cmd.split()[1]) if len(cmd.split())>1 else 120; t1=time.time(); v=0
        while time.time()-t1 < lim:
            try: v=int(hmp("xp /1xh 0xe8010030").split()[1],16)
            except Exception: v=0
            if v: break
            time.sleep(1)
        print(f"    usbwait: INTENB0={v:#06x} after {time.time()-t1:.0f}s"); continue
    if cmd.startswith("ctlwait"):          # ctlwait [SECS] : wait for the device to finish the control transfer (ctsq=0)
        lim=float(cmd.split()[1]) if len(cmd.split())>1 else 30; t1=time.time(); st=""
        while time.time()-t1 < lim:
            st=str(q("qom-get",path="/machine/usb0",property="host"))
            m=re.search(r"ctsq=(\d)",st)
            if m and m.group(1)=="0": break
            time.sleep(0.5)
        m=re.search(r"ctsq=\d.*?ccpl=\d",st); print(f"    ctlwait: {m.group(0) if m else st[:60]} after {time.time()-t1:.1f}s"); continue
    if cmd.startswith("enum"):             # enum [TRIES] : full USB enumeration + CDC setup, verified by CI-V 18 01 -> FB; retries
        def H(c):
            q("qom-set",path="/machine/usb0",property="host",value=c); time.sleep(0.4)
            return str(q("qom-get",path="/machine/usb0",property="host"))
        def CW(lim=30):
            t1=time.time()
            while time.time()-t1<lim:
                if re.search(r"ctsq=0",str(q("qom-get",path="/machine/usb0",property="host"))): return True
                time.sleep(0.3)
            return False
        tries=int(cmd.split()[1]) if len(cmd.split())>1 else 3; ok=False
        for n in range(tries):
            H("attach"); time.sleep(1); H("reset"); time.sleep(1)
            for c in ["setup 80 06 0100 0000 0040","in 0","status","setup 00 05 0007 0000 0000","setup 80 06 0200 0000 00ff",
                      "in 0","in 0","in 0","status","setup 00 09 0001 0000 0000"]:
                H(c); time.sleep(0.6)
            CW(30)
            for itf in ("0000","0002"):
                H(f"setup 21 20 0000 {itf} 0007"); time.sleep(0.6); H("out 0 00c20100000008"); time.sleep(0.6); H("status"); CW(20)
                H(f"setup 21 22 0003 {itf} 0000"); time.sleep(0.6); CW(20)
            for k in range(4):
                H("out 1 fefea4e01801fd"); time.sleep(3); r=H("in 2")
                if "fbfd" in r: ok=True; break
            print(f"    enum try {n+1}: {'OK (18 01 -> FB)' if ok else 'no FB: '+r[:70]}", flush=True)
            if ok: break
        continue
    if cmd.startswith("smeter "):          # smeter N : raw S-meter level 0..1023 the emulated DSP reports (RSPI3 type-1 word)
        print(f"    smeter -> {cmd.split()[1]}:", q("qom-set",path="/machine/dspctl",property="smeter",value=int(cmd.split()[1],0))); continue
    if cmd.startswith("ramsave "):        # ramsave FILE : save main RAM 0x20000000..+10MB for offline analysis
        q("stop"); print("    ramsave:", q("pmemsave",val=0x20000000,size=0xa00000,filename=cmd.split()[1])); q("cont"); continue
    if cmd.startswith("shot "):           # shot FILE : QMP screendump (PPM)
        print("    shot:", q("screendump",filename=cmd.split()[1])); continue
    if cmd.startswith("regs "):           # regs BASE LEN : print nonzero 32-bit words of an MMIO/RAM range
        b=int(cmd.split()[1],16); n=int(cmd.split()[2],16); f="/tmp/uh_regs.bin"
        q("stop"); q("pmemsave",val=b,size=n,filename=f); q("cont"); time.sleep(0.3)
        import struct as _s; raw=open(f,"rb").read()
        nz=[(b+i,_s.unpack_from("<I",raw,i)[0]) for i in range(0,len(raw)-3,4) if _s.unpack_from("<I",raw,i)[0]]
        print(f"    regs {b:08x}+{n:x}: {len(nz)} nonzero words")
        for a,v in nz[:60]: print(f"      {a:08x}: {v:08x}")
        continue
    if cmd.startswith("bparm ") or cmd.startswith("bpwait"):
        import struct as _st
        global_g = globals()
        if cmd.startswith("bparm "):
            spec=cmd.split()[1]; kind,ln=("2",1) if spec.startswith("w:") else ("0",4); a=int(spec.split(":")[-1],16)
            g=socket.create_connection(("127.0.0.1",GDBPORT)); g.settimeout(30)
            def _pk(b,g=g): g.sendall(f"${b}#{sum(b.encode())&0xff:02x}".encode())
            def _rx(g=g):
                buf=b""
                while True:
                    buf+=g.recv(65536)
                    if b"$" in buf:
                        i=buf.index(b"$")
                        if b"#" in buf[i:] and len(buf)>=buf.index(b"#",i)+3:
                            g.sendall(b"+"); return buf[i+1:buf.index(b"#",i)].decode()
            _pk("?"); _rx(); _pk(f"Z{kind},{a:x},{ln}"); _rx(); _pk("c")
            global_g["_BP"]=(g,_pk,_rx,a,kind,ln); print(f"    bparm {a:08x} armed"); continue
        g,_pk,_rx,a,kind,ln=global_g["_BP"]; tmo=float(cmd.split()[1]) if len(cmd.split())>1 else 10
        g.settimeout(tmo)
        try:
            _rx(); _pk("g"); r=_st.unpack_from("<16I",bytes.fromhex(_rx()))
            _pk(f"m{r[13]:x},180"); st=bytes.fromhex(_rx()); w=_st.unpack_from("<96I",st)
            ra=[f"{v:08x}" for v in w if 0x20005000<=v<0x20370000 and v&1==0][:14]
            print(f"    bpwait {a:08x} HIT pc={r[15]:08x} lr={r[14]:08x} r0={r[0]:08x} r1={r[1]:08x} r2={r[2]:08x} r3={r[3]:08x}")
            print(f"      stack code-ptrs: {' '.join(ra)}")
            _pk(f"m{r[1]:x},20"); print(f"      mem@r1: {_rx()}")
        except socket.timeout:
            g.sendall(b"\x03")
            try: _rx()
            except socket.timeout: pass
            print(f"    bpwait {a:08x} not hit within {tmo}s")
        g.settimeout(5); _pk(f"z{kind},{a:x},{ln}"); _rx(); _pk("D")
        try: _rx()
        except Exception: pass
        g.close(); continue
    if cmd.startswith("bpcollect "):      # bpcollect ADDR N SECS : log N hits; arg5 (ptr at [sp]) decoded as UTF-16, count = arg6 [sp+4]
        import struct as _st
        parts=cmd.split(); kd,ln=("2",2) if parts[1].startswith("w:") else (("3",4) if parts[1].startswith("r:") else ("0",4)); a=int(parts[1].split(":")[-1],16); n=int(parts[2]); tmo=float(parts[3]); mode=parts[4] if len(parts)>4 else "stack"
        g=socket.create_connection(("127.0.0.1",GDBPORT)); g.settimeout(tmo)
        def _pk(b): g.sendall(f"${b}#{sum(b.encode())&0xff:02x}".encode())
        def _rx():
            buf=b""
            while True:
                buf+=g.recv(65536)
                if b"$" in buf:
                    i=buf.index(b"$")
                    if b"#" in buf[i:] and len(buf)>=buf.index(b"#",i)+3:
                        g.sendall(b"+"); return buf[i+1:buf.index(b"#",i)].decode()
        def _c(b): _pk(b); return _rx()
        _c("?"); _c(f"Z{kd},{a:x},{ln}"); seen=0; texts=[]
        try:
            while seen<n:
                _pk("c"); _rx()
                r=_st.unpack_from("<16I",bytes.fromhex(_c("g")))
                if mode!="r0str": seen+=1
                if mode=="stk":
                    stk=bytes.fromhex(_c(f"m{r[13]:x},600")); ws=_st.unpack_from("<384I",stk)
                    cp=" ".join(f"{v:08x}" for v in ws if 0x20005000<=v<0x20370000 and v&1==0)
                    mm=""
                    for spec in os.environ.get("BPMEM","").split():
                        ma,mn=spec.split(":"); mm+=f" [{ma}]={_c(f'm{ma},{mn}')}"
                    print(f"    hit{seen+1} t={time.time()-T0:.0f}s pc={r[15]:08x} lr={r[14]:08x} r0={r[0]:08x} r1={r[1]:08x}{mm} stack: {cp[:120]}")
                    seen+=1; _c(f"z{kd},{a:x},{ln}"); _c("s"); _c(f"Z{kd},{a:x},{ln}"); continue
                if mode=="regs":
                    hd=bytes.fromhex(_c(f"m{r[1]:x},10")).hex() if 0x18000000<=r[1]<0x21000000 else "-"
                    print(f"    hit{seen+1} t={time.time()-T0:.0f}s lr={r[14]:08x} r0={r[0]:08x} r1={r[1]:08x} r2={r[2]:08x} r3={r[3]:08x} [r1]={hd}")
                    seen+=1; _c(f"z{kd},{a:x},{ln}"); _c("s"); _c(f"Z{kd},{a:x},{ln}"); continue
                if mode=="r0str":
                    raw=bytes.fromhex(_c(f"m{r[0]:x},60")); t=raw.split(b"\0")[0].decode("latin1")
                    a1=bytes.fromhex(_c(f"m{r[1]:x},20")).split(b"\0")[0].decode("latin1") if 0x18000000<=r[1]<0x21000000 else ""
                    print(f"    hit{seen+1} t={time.time()-T0:.0f}s lr={r[14]:08x} fmt={t!r} r1={r[1]:08x} {a1!r} r2={r[2]:08x}")
                    seen+=1; _c(f"z0,{a:x},4"); _c("s"); _c(f"Z0,{a:x},4"); continue
                if mode=="r1r2": p5,p6=r[1],r[2]
                else:
                    sp=bytes.fromhex(_c(f"m{r[13]:x},8")); p5,p6=_st.unpack_from("<II",sp)
                txt=""
                if 0x20000000<=p5<0x21000000 and 0<p6<200:
                    raw=bytes.fromhex(_c(f"m{p5:x},{2*p6:x}")); txt=raw.decode("utf-16le","replace")
                extra=""
                if mode=="r1r2" and ("DSP" in txt or "FPGA" in txt or "\u30d5" in txt):
                    stk=bytes.fromhex(_c(f"m{r[13]:x},400")); ws=_st.unpack_from("<256I",stk)
                    extra=" stack="+" ".join(f"{v:08x}" for v in ws if 0x20005000<=v<0x20370000 and v&1==0)
                print(f"    hit{seen} t={time.time()-T0:.0f}s lr={r[14]:08x} n={p6} text={txt!r}{extra}")
                _c(f"z0,{a:x},4"); _c("s"); _c(f"Z0,{a:x},4")
        except socket.timeout:
            g.sendall(b"\x03")
            try: _rx()
            except socket.timeout: pass
            print(f"    bpcollect: {seen} hits, then quiet for {tmo}s")
        g.settimeout(5); _c(f"z0,{a:x},4"); _pk("D")
        try: _rx()
        except Exception: pass
        g.close(); continue
    _tw=None
    if cmd.startswith("tapwatch "):          # tapwatch X Y ADDR SECS : arm a write watchpoint, then tap (press+release) -
        _p=cmd.split(); _tw=(_p[1],_p[2]); cmd="watch "+" ".join(_p[3:])   # catches writes a UI action does on release
    if cmd.startswith("taprwatch "):         # taprwatch X Y ADDR SECS : read watchpoint, then tap
        _p=cmd.split(); _tw=(_p[1],_p[2]); cmd="rwatch "+" ".join(_p[3:])
    if cmd.startswith("bp ") or cmd.startswith("watch ") or cmd.startswith("rwatch "):  # bp ADDR SECS : one-shot breakpoint via GDB-RSP; watch ADDR SECS : write watchpoint (Z2); rwatch: read watchpoint (Z3)
        import struct as _st; _z={"watch":"Z2","rwatch":"Z3"}.get(cmd.split()[0],"Z0")
        a=int(cmd.split()[1],16); tmo=float(cmd.split()[2]) if len(cmd.split())>2 else 10
        g=socket.create_connection(("127.0.0.1",GDBPORT)); g.settimeout(tmo)
        def _pk(b): g.sendall(f"${b}#{sum(b.encode())&0xff:02x}".encode())
        def _rx():
            buf=b""
            while True:
                buf+=g.recv(65536)
                if b"$" in buf:
                    i=buf.index(b"$")
                    if b"#" in buf[i:] and len(buf)>=buf.index(b"#",i)+3:
                        g.sendall(b"+"); return buf[i+1:buf.index(b"#",i)].decode()
        def _c(b): _pk(b); return _rx()
        _c("?"); _c(f"{_z},{a:x},4"); _pk("c")
        if _tw:
            q("qom-set",path="/machine/gpio",property="touch",value=f"{_tw[0]},{_tw[1]}"); time.sleep(0.6)
            q("qom-set",path="/machine/gpio",property="touch",value="up")
        try:
            _rx(); r=_st.unpack_from("<16I",bytes.fromhex(_c("g")))
            print(f"    {cmd.split()[0]} {a:08x} HIT pc={r[15]:08x} lr={r[14]:08x} r0={r[0]:08x} r1={r[1]:08x} r2={r[2]:08x} r3={r[3]:08x} r4={r[4]:08x} sp={r[13]:08x}")
        except socket.timeout:
            g.sendall(b"\x03")
            try: _rx()
            except socket.timeout: pass
            print(f"    bp {a:08x} not hit within {tmo}s")
        g.settimeout(5); _c(f"{_z.lower()},{a:x},4"); _pk("D")
        try: _rx()
        except Exception: pass
        g.close(); continue
    if cmd.startswith("find "):           # find HEX : pmemsave main RAM and search for the byte pattern
        pat=bytes.fromhex(cmd.split()[1]); f="/tmp/uh_ram.bin"
        q("stop"); r_=q("pmemsave",val=0x20000000,size=0xa00000,filename=f); q("cont"); time.sleep(0.5); print("    pmemsave:", r_) if r_ else None
        ram=open(f,"rb").read(); hits=[]; i=ram.find(pat)
        while i>=0 and len(hits)<20: hits.append(hex(0x20000000+i)); i=ram.find(pat,i+1)
        print(f"    find {cmd.split()[1]}: {hits}"); continue
    if cmd.startswith("pin "):
        q("qom-set",path="/machine/gpio",property="pin",value=cmd.split()[1])
        print(f"    {cmd} => {q('qom-get',path='/machine/gpio',property='pin')} t={time.time()-T0:.1f}s"); continue
    if cmd.startswith("hmp "):            # hmp CMD... : run any HMP monitor command, print the output
        print(f"    {cmd}: {hmp(cmd[4:]).strip()}"); continue
    if cmd.startswith("pcs "):            # pcs N [GAP] : sample PC/LR/CPSR N times (histogram of where the CPU sits)
        import collections as _c; _a=cmd.split(); _n=int(_a[1]); _g=float(_a[2]) if len(_a)>2 else 0.2; _h=_c.Counter()
        for _ in range(_n):
            _r=hmp("info registers"); _m=dict(__import__('re').findall(r'(R1[45])=([0-9a-f]{8})',_r))
            _cp=__import__('re').search(r'PSR=([0-9a-f]{8})',_r)
            _h[(_m.get('R15'),_m.get('R14'),_cp.group(1) if _cp else '')]+=1; time.sleep(_g)
        print("    pcs:", ", ".join(f"pc={k[0]} lr={k[1]} psr={k[2]} x{v}" for k,v in _h.most_common(12))); continue
    if cmd.startswith("civ "):             # civ ID HEX : one CI-V frame out over USB CDC, print "CIV ID <reply hex>" (test bench)
        _id,_h=cmd.split()[1:3]
        q("qom-set",path="/machine/usb0",property="host",value=f"out 1 {_h}"); time.sleep(0.35)
        q("qom-set",path="/machine/usb0",property="host",value="in 2"); time.sleep(0.45)
        _r=str(q('qom-get',path='/machine/usb0',property='host'))
        _m=__import__('re').search(r'len \d+: ([0-9a-f]+)',_r)
        print(f"    CIV {_id} {_m.group(1) if _m else '-'}", flush=True); continue
    if cmd.startswith("qomget "):          # qomget ID PATH PROP : print "QOMGET ID <value>" (test bench)
        _id,_p,_k=cmd.split()[1:4]
        print(f"    QOMGET {_id} {q('qom-get',path=_p,property=_k)}", flush=True); continue
    if cmd.startswith("x "):
        print(f"    {cmd}: {hmp('xp /4xw '+cmd.split()[1]).strip()}"); continue
    q("qom-set",path="/machine/usb0",property="host",value=cmd)
    time.sleep(0.5)
    print(f">>> {cmd:40} => {q('qom-get',path='/machine/usb0',property='host')}")
U=0xE8010000; q("stop")
h=lambda a:int(hmp(f"xp /1xh 0x{a:x}").split()[1],16)
print("regs:", " ".join(f"{n}=0x{h(U+o):04x}" for n,o in [("SYSCFG0",0),("DVSTCTR0",8),("INTENB0",0x30),
  ("BRDYENB",0x36),("NRDYENB",0x38),("BEMPENB",0x3a),("INTSTS0",0x40),("DCPCFG",0x5c),("DCPMAXP",0x5e),("DCPCTR",0x60)]))
p.terminate(); p.wait()
lines=open(TR).read().splitlines()[mark:]
print(f"--- USB trace after boot mark: {len(lines)} lines ---"); print("\n".join(lines[:400]))
if os.environ.get("TRACEGREP"):          # TRACEGREP=regex [TRACEDROP=regex]: all matching trace lines (whole run)
    import re as _re; tg=_re.compile(os.environ["TRACEGREP"]); td=_re.compile(os.environ["TRACEDROP"]) if os.environ.get("TRACEDROP") else None
    sel=[l for l in open(TR).read().splitlines() if tg.search(l) and not (td and td.search(l))]
    print(f"--- TRACEGREP {os.environ['TRACEGREP']!r}: {len(sel)} lines ---"); print("\n".join(sel[-3000:]))
