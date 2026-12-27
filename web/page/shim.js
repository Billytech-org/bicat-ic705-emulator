// SPDX-License-Identifier: MIT
// IC-705 web page: runs the desktop panel (host/panel/static/panel.js, unchanged) in the browser. The panel talks to
// host/panel/panel.py over /api/... and loads its art from /art/...; this shim answers those calls inside the page:
// the art is inlined at build time, the radio runs in the engine worker (web/engine/worker.js), imported images and
// the radio's settings stay in this browser (IndexedDB). Nothing goes over the network.
'use strict';
(() => {
  const ART = JSON.parse(document.getElementById('art-json').textContent);
  const WORKER_SRC = document.getElementById('worker-src').textContent;
  const json = (o, status = 200) => new Response(JSON.stringify(o), { status, headers: { 'Content-Type': 'application/json' } });

  // ---------------------------------------------------------------- storage (IndexedDB: images + settings)
  let dbp = null;
  const db = () => dbp || (dbp = new Promise((ok, no) => {
    const r = indexedDB.open('ic705-emulator', 1);
    r.onupgradeneeded = () => { r.result.createObjectStore('images'); r.result.createObjectStore('settings'); };
    r.onsuccess = () => ok(r.result); r.onerror = () => no(r.error);
  }));
  const idb = async (store, mode, fn) => {
    const d = await db();
    return new Promise((ok, no) => {
      const tx = d.transaction(store, mode), q = fn(tx.objectStore(store));
      tx.oncomplete = () => ok(q && q.result); tx.onerror = () => no(tx.error); tx.onabort = () => no(tx.error);
    });
  };
  const get = (s, k) => idb(s, 'readonly', (o) => o.get(k));
  const put = (s, k, v) => idb(s, 'readwrite', (o) => o.put(v, k));
  const del = (s, k) => idb(s, 'readwrite', (o) => o.delete(k));
  const keys = (s) => idb(s, 'readonly', (o) => o.getAllKeys());

  // ---------------------------------------------------------------- the radio
  const st = { phase: 'off', image: '', images: [], error: '', elapsed: 0, speed: 0, step: '' };
  let w = null, t0 = 0, frame = null, fseq = 0, saveWait = null, saveTimer = 0, dirty = false;
  const KEY_HOLD = 400, downAt = new Map();
  const memImages = new Map();        // images imported in this visit (used if the browser refuses to store them)
  const state = async () => {
    try { st.images = (await keys('images')).map(String); } catch (e) { st.images = []; }
    for (const n of memImages.keys()) if (!st.images.includes(n)) st.images.push(n);
    st.images.sort();
    if (w) st.elapsed = (performance.now() - t0) / 1000;
    return { ...st };
  };
  const save = () => new Promise((ok) => {
    if (!w) return ok();
    const t = setTimeout(() => { saveWait = null; ok(); }, 3000);
    saveWait = () => { clearTimeout(t); saveWait = null; ok(); };
    w.postMessage({ t: 'save' });
  });
  async function stop() {
    if (!w) return;
    clearInterval(saveTimer);
    await save();
    w.terminate(); w = null;
    st.phase = 'off'; st.speed = 0; st.elapsed = 0; st.step = '';
  }
  async function start(name) {
    await stop();
    st.error = '';
    let img = memImages.get(name);
    if (!img) { try { img = await get('images', name); } catch (e) { img = null; } }
    if (!img) { st.error = 'No imported image ' + name + ': import your update file again.'; return; }
    let settings;
    try { settings = await get('settings', name); } catch (e) { settings = undefined; }
    st.image = name; st.phase = 'booting'; st.step = 'loading'; t0 = performance.now(); frame = null; dirty = false;
    const url = URL.createObjectURL(new Blob([WORKER_SRC], { type: 'text/javascript' }));
    const me = new Worker(url);
    URL.revokeObjectURL(url);
    w = me;
    me.onmessage = ({ data: d }) => {
      if (w !== me) return;
      if (d.t === 'frame') { frame = d; fseq++; }
      else if (d.t === 'ready') st.step = 'the radio is starting';
      else if (d.t === 'stat') {
        st.speed = d.speed || 0; dirty = !!d.dirty;
        if (d.firstLitSec > 0 && st.phase === 'booting') { st.phase = 'on'; st.step = ''; }
      } else if (d.t === 'saved') {
        put('settings', st.image, d.settings).catch(() => {});
        if (saveWait) saveWait();
      } else if (d.t === 'error') { st.error = d.text; console.warn('[engine]', d.text); }
    };
    me.onerror = (e) => { st.error = 'engine: ' + (e.message || 'failed'); };
    // the radio's settings: written to this browser every 20 s while the radio has changed them, and on leaving
    saveTimer = setInterval(() => { if (w === me && dirty) me.postMessage({ t: 'save' }); }, 20000);
    me.postMessage({ t: 'load', image: img.slice(0), settings: settings ? settings.slice(0) : undefined });
  }
  addEventListener('pagehide', () => { if (w) w.postMessage({ t: 'save' }); });
  document.addEventListener('visibilitychange', () => { if (w && document.hidden && dirty) w.postMessage({ t: 'save' }); });

  async function importFile(file, name) {
    const r = await IC705_IMPORT.importUpdater(file, { progress: (step) => { st.step = step; } });
    const stem = String(name || 'IC-705').replace(/\.[^.]*$/, '').replace(/[^A-Za-z0-9._-]/g, '_').slice(0, 40) || 'IC-705';
    const buf = r.image.buffer.byteLength === r.image.length ? r.image.buffer : r.image.slice().buffer;
    memImages.set(stem, buf);
    try { await put('images', stem, buf); memImages.delete(stem); } catch (e) { /* kept for this visit only */ }
    st.image = stem;
    return stem;
  }

  // ---------------------------------------------------------------- the panel's calls
  const realFetch = window.fetch.bind(window);
  const body = async (init) => { try { return JSON.parse(init && init.body || '{}'); } catch (e) { return {}; } };
  window.fetch = async (input, init) => {
    const u = new URL(String(input), 'http://page.invalid/');
    const p = u.pathname;
    if (p.startsWith('/art/')) {
      const a = ART[p.slice(5)];
      return a === undefined ? new Response('', { status: 404 }) : new Response(a, { status: 200 });
    }
    if (!p.startsWith('/api/')) return realFetch(input, init);
    try {
      if (p === '/api/state') return json(await state());
      if (p === '/api/frame') {
        const since = +u.searchParams.get('since');
        if (!frame || fseq <= since) { await new Promise((ok) => setTimeout(ok, 40)); return new Response(null, { status: 204 }); }
        return new Response(frame.rgb, { status: 200, headers: { 'X-Seq': String(fseq), 'X-Width': String(frame.w), 'X-Height': String(frame.h) } });
      }
      if (p === '/api/import') {
        try { await importFile(init.body, u.searchParams.get('name')); } catch (e) { return json({ error: e.message }); }
        return json(await state());
      }
      const q = await body(init);
      switch (p) {
      case '/api/start': await start(String(q.image || st.image || st.images[0] || '')); break;
      case '/api/stop': await stop(); break;
      case '/api/key': {
        // the radio runs at about a third of real time here: a short click must still last long enough in the
        // radio's own time for its key scan, so a release comes at least KEY_HOLD ms after the press
        const k = String(q.key), me = w;
        if (!me) break;
        if (q.down) { downAt.set(k, performance.now()); me.postMessage({ t: 'key', k, down: true }); break; }
        const wait = Math.max(0, (downAt.get(k) || 0) + KEY_HOLD - performance.now());
        downAt.delete(k);
        setTimeout(() => { if (w === me) me.postMessage({ t: 'key', k, down: false }); }, wait);
        break;
      }
      case '/api/encoder': if (w) w.postMessage({ t: 'encoder', enc: q.enc | 0, steps: q.steps | 0 }); break;
      case '/api/dial': if (w) w.postMessage({ t: 'dial', counts: q.counts | 0 }); break;
      case '/api/touch': if (w) w.postMessage(q.up ? { t: 'touch', up: true } : { t: 'touch', x: q.x | 0, y: q.y | 0 }); break;
      case '/api/reset': {
        const running = w && st.image === q.image;
        if (running) { clearInterval(saveTimer); w.terminate(); w = null; st.phase = 'off'; }
        await del('settings', String(q.image));
        if (running) await start(String(q.image));
        break;
      }
      case '/api/delete': {
        if (w && st.image === q.image) { clearInterval(saveTimer); w.terminate(); w = null; st.phase = 'off'; }
        memImages.delete(String(q.image));
        await del('images', String(q.image)); await del('settings', String(q.image));
        if (st.image === q.image) st.image = '';
        break;
      }
      default: return json({ error: 'unknown ' + p }, 404);
      }
      return json(await state());
    } catch (e) {
      st.error = String(e && e.message || e);
      return json(await state());
    }
  };
  window.EventSource = class { constructor() {} close() {} };   // the desktop server's presence stream: not needed
  window.ic705web = { state, start, stop, save };
})();
