// SPDX-License-Identifier: GPL-2.0-or-later
// IC-705 engine worker (page/engine contract of the billytech emulators; grown from the TH-D7x engine worker).
// Built into one file with the wasm inlined (build.py). No network, no SharedArrayBuffer; works from file:// too.
//   in:  {t:'load', image:ArrayBuffer (64 MiB flash image from the importer), settings?:ArrayBuffer (256 KiB EEPROM)}
//        {t:'key', k, down} (names below), {t:'encoder', steps, enc?} (no enc: the main dial, 1 step = 1 detent;
//        enc 0 TWIN PBT, 1 AF/RF-SQL, 2 MULTI), {t:'dial', counts} (4 counts = 1 detent), {t:'touch', x, y} or
//        {t:'touch', up:true} (screen pixels 480 x 272), {t:'power', down}, {t:'pause'}, {t:'resume'}, {t:'save'},
//        {t:'speed', max}; 'volume', 'ptt', 'rx', 'mic' are accepted and ignored (no sound in this engine yet).
//   out: {t:'ready'}, {t:'frame', w, h, rgb}, {t:'stat', ...}, {t:'saved', settings}, {t:'log', text}, {t:'error', text}
'use strict';
const WASM_B64 = '/*WASM*/';
// front keys: sub = bit of the sub-CPU's key mask (/machine/scif3 keys705), adc = resistor ladder [channel, level],
// pin = GPIO (as host/panel/panel.py)
const KEYS = {
  'TWIN PBT': { sub: 0 }, MULTI: { sub: 1 }, 'RIT/ΔTX': { sub: 2 }, MENU: { sub: 3 }, 'AF/RF-SQL': { sub: 4 },
  'CALL/DR': { sub: 5 }, 'VOX/BK-IN': { sub: 6 }, FUNCTION: { sub: 7 }, 'M.SCOPE': { sub: 8 }, QUICK: { sub: 9 },
  EXIT: { sub: 10 }, 'SPEECH/LOCK': { sub: 11 }, 'AUTO TUNE': { sub: 12 }, SCAN: { sub: 13 }, MPAD: { sub: 14 },
  XFC: { sub: 15 }, UP: { adc: [6, 350] }, DN: { adc: [6, 550] }, 'V/M': { adc: [6, 64] }, POWER: { pin: '3.9' },
};
KEYS.DOWN = KEYS.DN; KEYS.RIT = KEYS['RIT/ΔTX']; KEYS.PBT = KEYS['TWIN PBT']; KEYS.AF = KEYS['AF/RF-SQL'];
let E = null, paused = false, maxSpeed = false, timer = 0, last = 0, debt = 0, keyMask = 0;
let lastFrameHash = -1, speed = 0, frames = 0, statAt = 0, t0 = 0, firstLit = 0;

function wasiImports(module) {
  // a minimal WASI: no files, no args, clock from performance.now(); everything else fails cleanly
  const view = () => new DataView(E.memory.buffer);
  const impl = {
    fd_write(fd, iovs, n, nwritten) {
      const v = view(); let total = 0, s = '';
      for (let i = 0; i < n; i++) {
        const p = v.getUint32(iovs + 8 * i, true), l = v.getUint32(iovs + 8 * i + 4, true);
        s += new TextDecoder().decode(new Uint8Array(E.memory.buffer, p, l)); total += l;
      }
      if (s.trim()) console.log('[engine]', s.trimEnd());
      v.setUint32(nwritten, total, true); return 0;
    },
    clock_time_get(id, prec, out) { view().setBigUint64(out, BigInt(Math.round(performance.now() * 1e6)), true); return 0; },
    clock_res_get(id, out) { view().setBigUint64(out, 1000n, true); return 0; },
    random_get(buf, len) { crypto.getRandomValues(new Uint8Array(E.memory.buffer, buf, len)); return 0; },
    environ_sizes_get(c, s) { const v = view(); v.setUint32(c, 0, true); v.setUint32(s, 0, true); return 0; },
    environ_get() { return 0; },
    args_sizes_get(c, s) { const v = view(); v.setUint32(c, 0, true); v.setUint32(s, 0, true); return 0; },
    args_get() { return 0; },
    fd_prestat_get() { return 8; },          // EBADF: no preopened directories
    proc_exit(code) { throw new Error('engine exited with ' + code); },
  };
  const imp = {};
  for (const i of WebAssembly.Module.imports(module)) (imp[i.module] ??= {})[i.name] = impl[i.name] || (() => 52);
  return imp;
}

const cstr = p => { const m = new Uint8Array(E.memory.buffer, p, E.e_strmax()); return new TextDecoder().decode(m.subarray(0, m.indexOf(0))); };
function qom(path, prop, value) {
  const s = new TextEncoder().encode(`${path}\0${prop}\0${value}\0`);
  new Uint8Array(E.memory.buffer, E.e_str(), s.length).set(s);
  if (E.e_qom_set() !== 0) postMessage({ t: 'error', text: 'qom-set: ' + cstr(E.e_str()) });
}
function qomGet(path, prop) {
  const s = new TextEncoder().encode(`${path}\0${prop}\0`);
  new Uint8Array(E.memory.buffer, E.e_str(), s.length).set(s);
  return E.e_qom_get() === 0 ? cstr(E.e_str()) : null;
}

function sendFrame(force) {
  const p = E.e_lcd(), w = E.e_lcd_w(), h = E.e_lcd_h();
  if (!p || !w) return;
  const px = new Uint32Array(E.memory.buffer, p, w * h);
  let hash = 0, lit = 0;
  for (let i = 0; i < px.length; i += 7) { const v = px[i]; hash = (hash * 31 + v) | 0; if (v & 0xe0e0e0) lit++; }
  if (!force && hash === lastFrameHash) return;
  lastFrameHash = hash;
  if (!firstLit && lit > 50) firstLit = performance.now();
  const rgb = new Uint8Array(w * h * 3);
  for (let i = 0, j = 0; i < px.length; i++, j += 3) { const v = px[i]; rgb[j] = v >> 16; rgb[j + 1] = v >> 8; rgb[j + 2] = v; }
  frames++;
  postMessage({ t: 'frame', w, h, rgb }, [rgb.buffer]);
}

// pacing: keep virtual time with wall time (or run flat out with speed.max). A tick that ends behind schedules the
// next one at once through a MessageChannel (no timer clamping); messages from the page still run between ticks.
const kick = new MessageChannel();
let kicked = false;
kick.port1.onmessage = () => { kicked = false; tick(); };
function tick() {
  if (paused || !E) return;
  const now = performance.now();
  debt = Math.min(debt + (now - last), 200); last = now;
  const ts = now; let ran = 0;
  while ((maxSpeed || debt >= 5) && performance.now() - ts < 14) { E.e_run(5000); ran += 5; debt -= 5; }
  if (debt < -50) debt = -50;
  if (debt >= 5 && !kicked) { kicked = true; kick.port2.postMessage(0); }
  const d = performance.now() - ts;
  if (ran && d > 0.2) speed = speed ? speed * 0.9 + (ran / d) * 0.1 : ran / d;
  sendFrame(false);
  const lg = cstr(E.e_log());
  if (lg) postMessage({ t: 'log', text: lg.trimEnd() });
  if (now - statAt > 500) {
    statAt = now;
    postMessage({ t: 'stat', speed, vtime: E.e_virtual_us() / 1e6, idle: E.e_idle_us() / 1e6, insns: E.e_insns(), frames,
                  radio: 'ic705', power: E.e_power_state(), firstLitSec: firstLit ? (firstLit - t0) / 1000 : 0,
                  tx: false, off: false, dirty: !!E.e_settings_dirty() });
  }
}

async function instantiate() {
  const bin = Uint8Array.from(atob(WASM_B64), c => c.charCodeAt(0));
  const module = await WebAssembly.compile(bin);
  return (await WebAssembly.instantiate(module, wasiImports(module))).exports;
}

onmessage = async ({ data: d }) => {
  try {
    switch (d.t) {
    case 'load': {
      if (E) throw new Error('already loaded: start a new worker for another image');
      if (!d.image || d.image.byteLength !== 64 << 20) throw new Error('the image must be the 64 MiB flash image from the importer');
      E = await instantiate();
      E._initialize?.();
      const src = new Uint8Array(d.image), p = E.e_alloc(src.length);
      new Uint8Array(E.memory.buffer, p, src.length).set(src);
      let sp = 0, sl = 0;
      if (d.settings && d.settings.byteLength === E.e_settings_len()) {
        sl = d.settings.byteLength; sp = E.e_alloc(sl);
        new Uint8Array(E.memory.buffer, sp, sl).set(new Uint8Array(d.settings));
      }
      E.e_set_rtc(Date.now() / 1000 - new Date().getTimezoneOffset() * 60);
      const rc = E.e_load(p, src.length, sp, sl, 1);
      if (rc) throw new Error('the image does not start (code ' + rc + ')');
      t0 = last = performance.now(); debt = 0;
      timer = setInterval(tick, 16);
      postMessage({ t: 'ready', radio: 'ic705' });
      break;
    }
    case 'key': {
      const k = KEYS[d.k];
      if (!k) throw new Error('unknown key ' + d.k);
      if ('sub' in k) { keyMask = d.down ? keyMask | (1 << k.sub) : keyMask & ~(1 << k.sub); qom('/machine/scif3', 'keys705', String(keyMask)); }
      else if (k.adc) qom('/machine/adc', 'an' + k.adc[0], String(d.down ? k.adc[1] : 1023));
      else qom('/machine/gpio', 'pin', `${k.pin}=${d.down ? 1 : 0}`);
      break;
    }
    case 'power': qom('/machine/gpio', 'pin', `3.9=${d.down ? 1 : 0}`); break;
    case 'encoder': {
      const steps = Math.max(-64, Math.min(64, d.steps | 0));
      if (d.enc === 0 || d.enc === 1 || d.enc === 2) { qom('/machine/gpio', 'enc', `${d.enc},${steps}`); break; }
      dial(steps * 4);
      break;
    }
    case 'dial': dial(Math.max(-4096, Math.min(4096, d.counts | 0))); break;
    case 'touch':
      if (d.up) qom('/machine/gpio', 'touch', 'up');
      else qom('/machine/gpio', 'touch', `${Math.max(0, Math.min(479, d.x | 0))},${Math.max(0, Math.min(271, d.y | 0))}`);
      break;
    case 'pause': paused = true; break;
    case 'resume': paused = false; last = performance.now(); debt = 0; break;
    case 'speed': maxSpeed = !!d.max; break;
    case 'save': {
      const s = new Uint8Array(E.memory.buffer, E.e_settings(), E.e_settings_len()).slice();
      postMessage({ t: 'saved', settings: s.buffer }, [s.buffer]);
      break;
    }
    case 'volume': case 'ptt': case 'rx': case 'mic': break;
    default: throw new Error('unknown message ' + d.t);
    }
  } catch (e) {
    postMessage({ t: 'error', text: String(e && e.message || e) });
  }
};
function dial(counts) {
  const cur = qomGet('/machine/mtu2', 'dial');
  const c = cur && /^-?(0x[0-9a-fA-F]+|\d+)$/.test(cur.trim()) ? Number(cur.trim()) : 0;
  qom('/machine/mtu2', 'dial', String(((c + counts) >>> 0)));
}
