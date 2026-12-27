// SPDX-License-Identifier: MIT
// IC-705 emulator panel: live touch screen, front keys, knobs, main dial, start/stop, import. Talks to host/panel/panel.py.
// The radio is drawn from a face (art/faces/ic705.json + .svg): the art, where the screen goes, every key's hit area,
// the knobs and the dial; a theme (art/faces/themes.json) sets the drawing's CSS variables, as on the TH-D74 panel.
"use strict";
(async () => {
  const $ = (id) => document.getElementById(id);
  const status = $("status"), imageSel = $("image"), runBtn = $("run");
  const lcdFrame = document.createElement("div");
  lcdFrame.className = "lcd-frame";
  lcdFrame.innerHTML = '<canvas id="lcd" width="480" height="272" aria-label="Touch screen"></canvas>' +
                       '<div id="overlay" class="overlay"><span id="overlay-text">off</span></div>';
  const lcd = lcdFrame.querySelector("#lcd"), ctx = lcd.getContext("2d");
  const overlay = lcdFrame.querySelector("#overlay"), overlayText = lcdFrame.querySelector("#overlay-text");
  let layout = null, refit = () => {}, state = { phase: "off" }, seq = -1, imagesSig = null;
  window.addEventListener("resize", () => refit());

  const post = (path, body) => fetch(path, {
    method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body || {}),
  }).then((r) => r.json()).then((s) => { if (s.phase) show(s); return s; }).catch(() => ({}));

  // ------------------------------------------------------------- radio from the layout
  function buildRadio(L, svg) {
    const root = $("radio"), pct = (v, of) => `${(100 * v / of).toFixed(3)}%`;
    const place = (el, r) => {
      el.style.left = pct(r.x, L.width); el.style.top = pct(r.y, L.height);
      el.style.width = pct(r.w, L.width); el.style.height = pct(r.h, L.height);
      return el;
    };
    root.innerHTML = "";
    const skin = document.createElement("div");
    skin.className = "skin";
    skin.style.setProperty("--art-w", L.width);
    skin.style.setProperty("--art-h", L.height);
    const art = document.createElement("div");
    art.className = "art";                                // ids get a prefix: they must not hide the page's own
    art.innerHTML = svg.replace(/\bid="([^"]+)"/g, 'id="art-$1"').replace(/url\(#/g, "url(#art-");
    skin.dataset.art = art.querySelector("svg") ? "loaded" : "missing";
    skin.append(art, place(lcdFrame, L.lcd));
    for (const k of L.keys) {
      const b = place(document.createElement("button"), k);
      b.className = `key shape-${k.shape || "rect"}`;
      b.dataset.key = k.key;
      b.title = k.label || k.key;
      b.setAttribute("aria-label", b.title);
      skin.append(b);
    }
    if (L.led) {
      const led = place(document.createElement("div"), L.led);
      led.className = "led"; led.id = "led";
      skin.append(led);
    }
    for (const k of L.knobs || []) {
      const t = place(document.createElement("div"), k);
      t.className = "turn" + (k.dial ? " dial" : "");
      t.tabIndex = 0;
      t.dataset.knob = k.id;
      t.setAttribute("role", "spinbutton");
      t.setAttribute("aria-label", k.label);
      t.title = k.dial ? "Main dial: wheel or drag round ([ and ] keys)" : `${k.label}: wheel or drag up/down to turn, click to push`;
      t.innerHTML = '<span class="mark"></span>';
      skin.append(t);
    }
    root.append(skin);
    const fit = () => {
      const avail = window.innerHeight - root.getBoundingClientRect().top - 90;
      const w = Math.max(480, Math.min(root.clientWidth - 8, avail * L.width / L.height, L.width * 1.25));
      skin.style.setProperty("--skin-w", `${w}px`);
    };
    refit = fit;
    fit();
  }

  // pointer capture keeps a drag on its control; a synthetic event (tests, assistive tools) has no pointer to capture
  const capture = (el, e) => { try { el.setPointerCapture(e.pointerId); } catch (x) { /* nothing to capture */ } };

  // ------------------------------------------------------------- keys
  const held = new Map(), MIN_HOLD = 120;
  function press(key) {
    if (held.has(key) || state.phase === "off") return;
    held.set(key, performance.now());
    document.querySelectorAll(`.key[data-key="${CSS.escape(key)}"]`).forEach((b) => b.classList.add("held"));
    post("/api/key", { key, down: true });
  }
  function release(key) {
    if (!held.has(key)) return;
    const t = performance.now() - held.get(key);
    held.delete(key);
    document.querySelectorAll(`.key[data-key="${CSS.escape(key)}"]`).forEach((b) => b.classList.remove("held"));
    setTimeout(() => post("/api/key", { key, down: false }), Math.max(0, MIN_HOLD - t));
  }
  function bindKeys() {
    document.querySelectorAll(".key").forEach((b) => {
      const k = b.dataset.key;
      b.addEventListener("pointerdown", (e) => { e.preventDefault(); press(k); capture(b, e); });
      const up = () => release(k);
      b.addEventListener("pointerup", up); b.addEventListener("pointercancel", up); b.addEventListener("lostpointercapture", up);
      b.addEventListener("keydown", (e) => { if ((e.key === " " || e.key === "Enter") && !e.repeat) { e.preventDefault(); press(k); } });
      b.addEventListener("keyup", (e) => { if (e.key === " " || e.key === "Enter") release(k); });
    });
  }

  // ------------------------------------------------------------- knobs and the main dial
  // Steps are summed for 50 ms and sent at once. Knobs: one detent = 15 degrees on the drawing. Dial: 4 counts =
  // one detent (one tuning step), 1.5 degrees per count.
  function bindTurns() {
    document.querySelectorAll(".turn").forEach((t) => {
      const k = layout.knobs.find((x) => x.id === t.dataset.knob), dial = !!k.dial;
      let angle = 0, pend = 0, timer = null;
      const turn = (n) => {
        if (state.phase === "off") return;
        angle += n * (dial ? 1.5 : 15); t.style.setProperty("--a", `${angle}deg`);
        pend += n;
        if (!timer) timer = setTimeout(() => {
          if (pend) post(dial ? "/api/dial" : "/api/encoder", dial ? { counts: pend } : { enc: k.enc, steps: pend });
          pend = 0; timer = null;
        }, 50);
      };
      t.addEventListener("wheel", (e) => { e.preventDefault(); turn((e.deltaY < 0 ? 1 : -1) * (dial ? 4 : 1)); }, { passive: false });
      let last = null, acc = 0, moved = false;
      const ang = (e) => { const r = t.getBoundingClientRect(); return Math.atan2(e.clientY - r.top - r.height / 2, e.clientX - r.left - r.width / 2) * 180 / Math.PI; };
      t.addEventListener("pointerdown", (e) => { capture(t, e); t.classList.add("held"); last = dial ? ang(e) : e.clientY; acc = 0; moved = false; });
      t.addEventListener("pointermove", (e) => {
        if (last === null) return;
        if (dial) {
          const a = ang(e); let da = a - last; if (da > 180) da -= 360; if (da < -180) da += 360; last = a; acc += da;
          while (Math.abs(acc) >= 3) { const s = Math.sign(acc); turn(s); acc -= s * 3; moved = true; }
        } else {
          acc += last - e.clientY; last = e.clientY;
          while (Math.abs(acc) >= 12) { const s = Math.sign(acc); turn(s); acc -= s * 12; moved = true; }
        }
      });
      const up = () => {
        t.classList.remove("held");
        if (last !== null && !moved && k.push) { press(k.push); setTimeout(() => release(k.push), 180); }
        last = null;
      };
      t.addEventListener("pointerup", up); t.addEventListener("pointercancel", () => { t.classList.remove("held"); last = null; });
      t.addEventListener("keydown", (e) => {
        if (e.key === "ArrowUp" || e.key === "ArrowRight" || e.key === "]") { e.preventDefault(); turn(dial ? 4 : 1); }
        if (e.key === "ArrowDown" || e.key === "ArrowLeft" || e.key === "[") { e.preventDefault(); turn(dial ? -4 : -1); }
        if (e.key === "Enter" && k.push && !e.repeat) { press(k.push); setTimeout(() => release(k.push), 180); }
      });
    });
  }

  // ------------------------------------------------------------- touch screen (480 x 272)
  let touching = false, lastTouch = 0;
  const pos = (e) => {
    const r = lcd.getBoundingClientRect();
    return { x: Math.max(0, Math.min(479, Math.round((e.clientX - r.left) * 480 / r.width))),
             y: Math.max(0, Math.min(271, Math.round((e.clientY - r.top) * 272 / r.height))) };
  };
  lcd.addEventListener("pointerdown", (e) => {
    if (state.phase === "off") return;
    e.preventDefault(); touching = true; post("/api/touch", pos(e)); capture(lcd, e);
  });
  lcd.addEventListener("pointermove", (e) => {
    if (!touching || performance.now() - lastTouch < 60) return;
    lastTouch = performance.now(); post("/api/touch", pos(e));
  });
  const untouch = () => { if (touching) { touching = false; post("/api/touch", { up: true }); } };
  lcd.addEventListener("pointerup", untouch); lcd.addEventListener("pointercancel", untouch);

  // ------------------------------------------------------------- microphone keys (UP, DN, V/M on the mic)
  for (const k of ["UP", "DN", "V/M"]) {
    const b = document.createElement("button");
    b.className = "tool key-mic"; b.textContent = k; b.dataset.key = k;
    b.addEventListener("pointerdown", (e) => { e.preventDefault(); press(k); b.classList.add("on"); capture(b, e); });
    const up = () => { release(k); b.classList.remove("on"); };
    b.addEventListener("pointerup", up); b.addEventListener("lostpointercapture", up);
    $("acc").append(b);
  }

  // ------------------------------------------------------------- state, frames
  function show(s) {
    state = s;
    const sig = (s.images || []).join("\n");
    if (sig !== imagesSig) {
      imagesSig = sig;
      const cur = imageSel.value;
      imageSel.innerHTML = "";
      for (const n of s.images || []) imageSel.add(new Option(n, n));
      if (!(s.images || []).length) imageSel.add(new Option("(no image yet)", ""));
      imageSel.value = s.image || cur || (s.images || [])[0] || "";
      if (!(s.images || []).length) $("import").classList.remove("hidden");
    }
    runBtn.textContent = s.phase === "off" ? "Start" : "Stop";
    runBtn.disabled = s.phase === "off" && !(s.images || []).length;
    const mins = s.elapsed ? ` ${Math.floor(s.elapsed / 60)}:${String(Math.floor(s.elapsed % 60)).padStart(2, "0")}` : "";
    const spd = s.speed ? ` \u00b7 ${s.speed.toFixed(2)}x real time` : "";
    status.textContent = s.error ? s.error : s.phase === "off" ? "off"
      : s.phase === "booting" ? `starting${mins}: ${s.step || ""}${spd}` : `on${mins}${spd}`;
    status.className = "status" + (s.phase === "on" ? " ready" : "");
    if (s.phase === "off") { overlay.classList.remove("hidden"); overlayText.textContent = s.error || "off\npress Start"; }
    else if (s.phase === "booting" && overlay.dataset.lit !== "1") {
      overlay.classList.remove("hidden");
      overlayText.textContent = `starting the radio${mins}\n${s.step || ""}\nthe first screen takes several minutes`;
    }
  }
  async function poll() {
    try { show(await (await fetch("/api/state")).json()); } catch (e) { status.textContent = "panel server not reachable"; }
    setTimeout(poll, 1000);
  }
  async function frames() {
    for (;;) {
      try {
        const r = await fetch(`/api/frame?since=${seq}`);
        if (r.status === 200) {
          const w = +r.headers.get("X-Width"), h = +r.headers.get("X-Height"), rgb = new Uint8Array(await r.arrayBuffer());
          if (lcd.width !== w || lcd.height !== h) { lcd.width = w; lcd.height = h; }
          const img = ctx.createImageData(w, h);
          for (let i = 0, j = 0; i < w * h * 3; i += 3, j += 4) {
            img.data[j] = rgb[i]; img.data[j + 1] = rgb[i + 1]; img.data[j + 2] = rgb[i + 2]; img.data[j + 3] = 255;
          }
          ctx.putImageData(img, 0, 0);
          seq = +r.headers.get("X-Seq");
          lcd.dataset.seq = seq;
          let lit = 0;
          for (let i = 0; i < rgb.length; i += 3 * 17) if (rgb[i] + rgb[i + 1] + rgb[i + 2] > 120) lit++;
          if (lit > 300) overlay.dataset.lit = "1";
          if (state.phase !== "off" && overlay.dataset.lit === "1") overlay.classList.add("hidden");
        } else if (r.status !== 204) {
          await new Promise((ok) => setTimeout(ok, 1000));
        }
      } catch (e) { await new Promise((ok) => setTimeout(ok, 1000)); }
    }
  }

  // ------------------------------------------------------------- tool bar and import
  runBtn.addEventListener("click", () => {
    if (state.phase === "off") { seq = -1; overlay.dataset.lit = ""; post("/api/start", { image: imageSel.value }); } else post("/api/stop");
  });
  imageSel.addEventListener("change", () => { if (state.phase !== "off") { seq = -1; overlay.dataset.lit = ""; post("/api/start", { image: imageSel.value }); } });
  $("reset").addEventListener("click", () => {
    if (imageSel.value && confirm(`Factory settings for ${imageSel.value}? Its saved settings are lost.`)) post("/api/reset", { image: imageSel.value });
  });
  $("delete").addEventListener("click", () => {
    if (imageSel.value && confirm(`Delete ${imageSel.value} and its settings?`)) post("/api/delete", { image: imageSel.value });
  });
  const impFile = $("import-file"), impGo = $("import-go"), impErr = $("import-error");
  $("import-open").addEventListener("click", () => $("import").classList.remove("hidden"));
  $("import-close").addEventListener("click", () => $("import").classList.add("hidden"));
  impFile.addEventListener("change", () => { impGo.disabled = !impFile.files.length; impErr.classList.add("hidden"); });
  impGo.addEventListener("click", async () => {
    const f = impFile.files[0];
    if (!f) return;
    impGo.disabled = true; impErr.classList.add("hidden");
    try {
      const r = await (await fetch(`/api/import?name=${encodeURIComponent(f.name)}`, { method: "POST", body: f })).json();
      if (r.error) throw new Error(r.error);
      show(r);
      imageSel.value = r.image;
      $("import").classList.add("hidden");
      seq = -1; overlay.dataset.lit = ""; post("/api/start", { image: r.image });
    } catch (e) {
      impErr.textContent = e.message; impErr.classList.remove("hidden");
    }
    impGo.disabled = false;
  });

  // ------------------------------------------------------------- faces and themes (as on the TH-D74 panel)
  const model = document.documentElement.dataset.radio || "ic705", store = `radio-theme-${model}`;
  const T = await (await fetch("/art/faces/themes.json")).json();
  const themeSel = $("theme"), colorBox = $("theme-colors");
  let chosen = { id: T.default, vars: {} }, faceNow = null, shownVars = [];
  try { chosen = { ...chosen, ...JSON.parse(localStorage.getItem(store) || "{}") }; } catch (e) { /* private window */ }
  const themes = T.themes.filter((t) => !t.radio || t.radio === model);
  const faceUrl = (t) => (t.face === "radio" ? `/art/faces/${model}.json` : `/art/${t.face}`);
  async function setTheme(id, vars) {
    const t = themes.find((x) => x.id === id) || themes[0], url = faceUrl(t);
    if (url !== faceNow) {
      const L = await (await fetch(url)).json();
      const svg = await (await fetch(`/art/${L.art}`)).text();
      for (const k of [...held.keys()]) release(k);
      layout = L; faceNow = url; shownVars = [];
      buildRadio(L, svg);
      bindKeys(); bindTurns();
    }
    const skin = document.querySelector(".skin"), all = { ...(layout.vars || {}), ...(t.vars || {}), ...(vars || {}) };
    for (const v of shownVars) skin.style.removeProperty(v);
    shownVars = Object.keys(all);
    for (const v of shownVars) skin.style.setProperty(v, all[v]);
    if (t.page) document.documentElement.style.setProperty("--ink", t.page); else document.documentElement.style.removeProperty("--ink");
    chosen = { id: t.id, vars: vars || {} };
    try { localStorage.setItem(store, JSON.stringify(chosen)); } catch (e) { /* not kept */ }
    themeSel.value = t.id;
    document.body.dataset.theme = t.id;
    colorBox.innerHTML = "";
    for (const [v, name] of T.colors) {
      const l = document.createElement("label"), i = document.createElement("input");
      i.type = "color"; i.value = all[v]; i.dataset.var = v;
      i.addEventListener("input", () => { chosen.vars[v] = i.value; skin.style.setProperty(v, i.value);
        try { localStorage.setItem(store, JSON.stringify(chosen)); } catch (e) { /* not kept */ } });
      l.append(i, name); colorBox.append(l);
    }
    const b = document.createElement("button");
    b.className = "tool"; b.textContent = "Reset colours"; b.id = "theme-reset";
    b.addEventListener("click", () => setTheme(chosen.id, {}));
    colorBox.append(b);
  }
  for (const t of themes) themeSel.add(new Option(t.name, t.id));
  themeSel.addEventListener("change", () => setTheme(themeSel.value, {}));
  $("theme-edit").addEventListener("click", () => {
    const on = colorBox.classList.toggle("hidden");
    $("theme-edit").classList.toggle("on", !on); refit();
  });
  await setTheme(chosen.id, chosen.vars);

  window.ic705 = { press, release, post, setTheme, get layout() { return layout; }, state: () => state };
  try { new EventSource("/api/presence"); } catch (e) { /* the server just stays up */ }
  poll();
  frames();
})();
