#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Draw the panel's lifelike IC-705 face: faces/ic705.svg + faces/ic705.json, and faces/themes.json.

    python3 host/panel/art/build_faces.py

Our own vector drawing of the IC-705 front, laid out from the radio's published front-panel description (the key
names and their places; the positions follow the emulator's earlier button panel). No photo, no maker's logo: the
model name is plain text. Every colour is a CSS variable with a default, so a theme only sets variables:
  --case body   --deck front plate   --glass screen window   --key key caps   --ink main legends
  --fn second legends   --trim dial ring   --mark knob marks   --model model name
The page (static/panel.js) puts the live screen, the clickable keys, the knobs and the main dial over the drawing
from the .json: every key's hit area, the screen rectangle (480 x 272 touch panel), the knobs and the dial.
Units: px of the drawing (1400 x 600; the real front is about 2.4 : 1).
"""
import json
import math
from pathlib import Path

HERE = Path(__file__).resolve().parent / "faces"
W, H = 1400, 600
FONT = "'Helvetica Neue',Helvetica,Arial,'Liberation Sans',sans-serif"
D = {"case": "#2a2c2f", "deck": "#1b1d20", "glass": "#050607", "key": "#26292d", "ink": "#eceef0", "fn": "#e8a33c",
     "trim": "#4a4e54", "mark": "#f2f2f2", "model": "#c9ccd0"}

# The same eight themes (ids and names) as the TH-D74/TH-D75 faces. "franken" has no own layout here: it is the
# radio drawing in FrankenVerter's flat look.
THEMES = [
    {"id": "radio", "name": "Like the radio", "face": "radio"},
    {"id": "franken", "name": "FrankenVerter", "face": "radio", "page": "#0b0c0e",
     "vars": {"--case": "#0f1113", "--deck": "#0b0c0e", "--key": "#202327", "--ink": "#fb923c", "--fn": "#2dd4bf",
              "--trim": "#f97316", "--mark": "#fb923c", "--model": "#fb923c", "--glass": "#000000"}},
    {"id": "franken-real", "name": "FrankenVerter colours", "face": "radio",
     "vars": {"--case": "#17191c", "--deck": "#101214", "--key": "#1a1d21", "--ink": "#fb923c", "--fn": "#2dd4bf",
              "--trim": "#f97316", "--mark": "#2dd4bf", "--model": "#f97316"}},
    {"id": "night", "name": "Nightred", "face": "radio", "page": "#050202",
     "vars": {"--case": "#140c0c", "--deck": "#0d0808", "--key": "#170c0c", "--ink": "#e5383b", "--fn": "#a4161a",
              "--trim": "#660708", "--mark": "#e5383b", "--model": "#ba181b", "--glass": "#050202"}},
    {"id": "olive", "name": "Olive", "face": "radio",
     "vars": {"--case": "#4b5239", "--deck": "#33382a", "--key": "#22251c", "--ink": "#f1efdc", "--fn": "#e0b04a",
              "--trim": "#8c8a63", "--mark": "#e0b04a", "--model": "#d9d6b0"}},
    {"id": "sand", "name": "Sand", "face": "radio",
     "vars": {"--case": "#b39a72", "--deck": "#7e6a4b", "--key": "#3a3226", "--ink": "#fff7e6", "--fn": "#ffc861",
              "--trim": "#5c4d36", "--mark": "#c8431f", "--model": "#f6e7c8"}},
    {"id": "arctic", "name": "Arcticwhite", "face": "radio",
     "vars": {"--case": "#d3d7db", "--deck": "#b4bac0", "--key": "#f1f3f5", "--ink": "#1b1f24", "--fn": "#1769aa",
              "--trim": "#7d8790", "--mark": "#d8372a", "--model": "#2b3138"}},
    {"id": "hiviz", "name": "Rescueorange", "face": "radio",
     "vars": {"--case": "#d9591c", "--deck": "#2a2523", "--key": "#171514", "--ink": "#ffffff", "--fn": "#ffb347",
              "--trim": "#d9591c", "--mark": "#ffffff", "--model": "#ffb347"}},
]
COLORS = [["--case", "Body"], ["--deck", "Front"], ["--key", "Keys"], ["--ink", "Main legends"],
          ["--fn", "Second legends"], ["--trim", "Dial ring"], ["--mark", "Knob marks"], ["--model", "Model name"]]


def c(v, mix=None, pct=0):
    base = f"var(--{v},{D[v]})"
    return f"color-mix(in srgb,{base} {100 - pct}%,{mix})" if mix else base


class Face:
    def __init__(self):
        self.o, self.keys, self.knobs = [], [], []

    def add(self, s):
        self.o.append(s)

    def rect(self, x, y, w, h, r=0, fill="none", stroke=None, sw=1, extra=""):
        st = f"fill:{fill};" + (f"stroke:{stroke};stroke-width:{sw};" if stroke else "")
        self.add(f'<rect x="{x:g}" y="{y:g}" width="{w:g}" height="{h:g}" rx="{r:g}" style="{st}" {extra}/>')

    def circle(self, cx, cy, r, fill="none", stroke=None, sw=1, extra=""):
        st = f"fill:{fill};" + (f"stroke:{stroke};stroke-width:{sw};" if stroke else "")
        self.add(f'<circle cx="{cx:g}" cy="{cy:g}" r="{r:g}" style="{st}" {extra}/>')

    def text(self, x, y, s, size, fill, anchor="middle", weight=700, spacing=0):
        s = s.replace("&", "&amp;")
        self.add(f'<text x="{x:g}" y="{y:g}" text-anchor="{anchor}" dominant-baseline="central" '
                 f'style="fill:{fill};font:{weight} {size:g}px {FONT};letter-spacing:{spacing:g}em">{s}</text>')

    def key(self, name, x, y, w, h, label=None, sub=None, led=False):
        """A key cap with its legend (label) and, small above it, the second legend (sub: hold / second function)."""
        self.rect(x + 1, y + 3, w, h, 7, fill="#0006")                                   # shadow
        self.rect(x, y, w, h, 7, fill="url(#keycap)", stroke=c("key", "#000", 45), sw=1.5)
        self.rect(x + 2, y + 2, w - 4, h - 4, 5, fill=c("key"), extra='opacity="0.92"')
        self.rect(x + 3, y + 3, w - 6, 3, 1.5, fill="#ffffff14")
        main = label or name
        if sub:
            self.text(x + w / 2, y + h * 0.33, main, 13, c("ink"))
            self.text(x + w / 2, y + h * 0.72, sub, 10.5, c("fn"))
        else:
            self.text(x + w / 2, y + h / 2 + 1, main, 13.5 if len(main) < 9 else 12, c("ink"))
        if led:
            self.circle(x + w - 10, y + 9, 3.2, fill="#3b1210", stroke="#000", sw=0.8)
        self.keys.append({"key": name, "x": x, "y": y, "w": w, "h": h, "shape": "rect", "drawn": True,
                          "label": main + (f" / {sub}" if sub else "")})

    def knob(self, kid, enc, push, cx, cy, r, inner=None, label=None, sub=None, ticks=True):
        """A knob (concentric when inner is given); the page lays a turnable hit area over it."""
        self.circle(cx + 2, cy + 5, r + 3, fill="#0008")
        if ticks:                                                      # scale around the knob
            for i in range(-6, 7):
                a = math.radians(-90 + i * 20)
                x1, y1 = cx + (r + 7) * math.cos(a), cy + (r + 7) * math.sin(a)
                x2, y2 = cx + (r + 12) * math.cos(a), cy + (r + 12) * math.sin(a)
                self.add(f'<line x1="{x1:.1f}" y1="{y1:.1f}" x2="{x2:.1f}" y2="{y2:.1f}" '
                         f'style="stroke:{c("ink", "#000", 45)};stroke-width:1.4"/>')
        self.circle(cx, cy, r, fill="url(#knurl)", stroke="#000", sw=1.5)
        self.circle(cx, cy, r - 4, fill="url(#knobface)")
        if inner:
            self.circle(cx, cy, inner + 2, fill="#0009")
            self.circle(cx, cy, inner, fill="url(#knurl)", stroke="#000", sw=1.2)
            self.circle(cx, cy, inner - 3, fill="url(#knobface)")
        if label:
            self.text(cx, cy - r - 22, label, 12, c("ink"))
        if sub:
            self.text(cx, cy + r + 20, sub, 11, c("fn"))
        self.knobs.append({"id": kid, "enc": enc, "push": push, "x": cx - r, "y": cy - r, "w": 2 * r, "h": 2 * r,
                           "label": label or kid})


def build():
    f = Face()
    f.add(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}">')
    f.add("<!-- SPDX-License-Identifier: MIT. Own drawing (build_faces.py); no photo, no logo. -->")
    f.add("<defs>"
          f'<linearGradient id="body" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="{c("case", "#fff", 14)}"/>'
          f'<stop offset="0.5" stop-color="{c("case")}"/><stop offset="1" stop-color="{c("case", "#000", 30)}"/></linearGradient>'
          f'<linearGradient id="deck" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="{c("deck", "#fff", 6)}"/>'
          f'<stop offset="1" stop-color="{c("deck", "#000", 18)}"/></linearGradient>'
          f'<linearGradient id="keycap" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="{c("key", "#fff", 18)}"/>'
          f'<stop offset="1" stop-color="{c("key", "#000", 30)}"/></linearGradient>'
          '<radialGradient id="knobface" cx="0.4" cy="0.32" r="0.75"><stop offset="0" stop-color="#5a5f66"/>'
          '<stop offset="0.6" stop-color="#2a2d31"/><stop offset="1" stop-color="#16181a"/></radialGradient>'
          '<radialGradient id="dialface" cx="0.42" cy="0.35" r="0.8"><stop offset="0" stop-color="#6d7278"/>'
          '<stop offset="0.55" stop-color="#34373b"/><stop offset="1" stop-color="#1a1c1f"/></radialGradient>'
          '<radialGradient id="dimple" cx="0.6" cy="0.65" r="0.7"><stop offset="0" stop-color="#4a4e54"/>'
          '<stop offset="1" stop-color="#141618"/></radialGradient>'
          '<pattern id="knurl" width="5" height="5" patternUnits="userSpaceOnUse" patternTransform="rotate(30)">'
          '<rect width="5" height="5" fill="#202326"/><rect width="2" height="5" fill="#2e3236"/></pattern>'
          '<pattern id="rubber" width="7" height="7" patternUnits="userSpaceOnUse">'
          '<rect width="7" height="7" fill="#17191b"/><rect width="3" height="7" fill="#24272a"/></pattern>'
          '<pattern id="grille" width="9" height="9" patternUnits="userSpaceOnUse">'
          f'<rect width="9" height="9" fill="{c("deck", "#000", 25)}"/><circle cx="4.5" cy="4.5" r="2.2" fill="#000"/></pattern>'
          '<linearGradient id="glare" x1="0" y1="0" x2="1" y2="1"><stop offset="0" stop-color="#ffffff10"/>'
          '<stop offset="0.4" stop-color="#ffffff00"/></linearGradient>'
          "</defs>")
    # body and front plate
    f.rect(4, 10, W - 8, H - 14, 46, fill="#0008")
    f.rect(0, 0, W, H - 8, 46, fill="url(#body)", stroke="#000", sw=2)
    f.rect(16, 14, W - 32, H - 40, 34, fill="url(#deck)", stroke=c("case", "#000", 40), sw=2)
    f.rect(18, 16, W - 36, 2, 1, fill="#ffffff12")
    # screen bezel and window: the live 480 x 272 screen is shown at 672 x 381 (1.4 x)
    lx, ly, lw, lh = 196, 50, 672, 381
    f.rect(lx - 16, ly - 16, lw + 32, lh + 32, 12, fill=c("case", "#000", 35), stroke="#000", sw=2)
    f.rect(lx - 6, ly - 6, lw + 12, lh + 12, 5, fill=c("glass"))
    f.rect(lx, ly, lw, lh, 2, fill="#000")
    # left column: TWIN PBT (top), POWER, CALL/DR, VOX/BK-IN, AF / RF-SQL (bottom)
    f.knob("pbt", 0, "TWIN PBT", 96, 104, 50, inner=32, label="TWIN PBT")
    f.key("POWER", 48, 196, 96, 40, label="POWER", led=True)
    f.key("CALL/DR", 48, 248, 96, 40, label="CALL", sub="DR")
    f.key("VOX/BK-IN", 48, 300, 96, 40, label="VOX", sub="BK-IN")
    f.knob("af", 1, "AF/RF-SQL", 96, 444, 54, inner=36, label="AF", sub="RF/SQL")
    # under the screen: MENU FUNCTION M.SCOPE QUICK EXIT
    for i, (n, lab, sub) in enumerate([("MENU", "MENU", None), ("FUNCTION", "FUNCTION", None),
                                       ("M.SCOPE", "M.SCOPE", None), ("QUICK", "QUICK", None), ("EXIT", "EXIT", None)]):
        f.key(n, 200 + i * 135, 470, 124, 44, label=lab, sub=sub)
    # right of the screen: MULTI, RIT/ΔTX, XFC, MPAD, SCAN; AUTO TUNE and SPEECH/LOCK lower
    f.knob("multi", 2, "MULTI", 958, 96, 46, label="MULTI")
    for i, (n, lab, sub) in enumerate([("RIT/ΔTX", "RIT", "ΔTX"), ("XFC", "XFC", None), ("MPAD", "MPAD", None),
                                       ("SCAN", "SCAN", None)]):
        f.key(n, 906, 172 + i * 54, 104, 42, label=lab, sub=sub)
    f.key("AUTO TUNE", 906, 412, 104, 42, label="AUTO TUNE")
    f.key("SPEECH/LOCK", 906, 466, 104, 42, label="SPEECH", sub="LOCK")
    # TX/RX lamp and speaker grille above the dial
    f.text(1066, 46, "TX/RX", 10.5, c("ink", "#000", 30))
    f.circle(1066, 66, 6, fill="#1a0a08", stroke="#000", sw=1)
    f.rect(1100, 36, 250, 70, 14, fill="url(#grille)", stroke=c("case", "#000", 40), sw=1.5)
    # main dial: rubber ring, face, finger dimple; the page turns a mark over it
    dx, dy, dr = 1216, 316, 150
    f.circle(dx + 3, dy + 7, dr + 12, fill="#000a")
    f.circle(dx, dy, dr + 12, fill=c("trim"), stroke="#000", sw=2)
    f.circle(dx, dy, dr + 2, fill="url(#rubber)", stroke="#000", sw=1.5)
    f.circle(dx, dy, dr - 22, fill="url(#dialface)", stroke="#0009", sw=2)
    f.circle(dx, dy, dr - 26, fill="none", stroke="#ffffff10", sw=1)
    f.text(dx, dy + dr + 30, "MAIN DIAL", 11, c("ink", "#000", 35))
    f.knobs.append({"id": "dial", "dial": True, "x": dx - dr, "y": dy - dr, "w": 2 * dr, "h": 2 * dr,
                    "label": "Main dial"})
    # model name, as text only
    f.text(lx + lw / 2, 556, "IC-705", 26, c("model"), weight=800, spacing=0.08)
    f.text(lx + lw - 4, 556, "EMULATOR", 11, c("model", "#000", 40), anchor="end", spacing=0.2)
    f.rect(lx - 16, ly - 16, lw + 32, lh * 0.45, 12, fill="url(#glare)", extra='pointer-events="none"')
    f.add("</svg>")
    layout = {
        "_comment": "Generated by build_faces.py. lcd: the live screen (480 x 272 touch panel). keys: hit areas "
                    "(drawn: the art shows the legend). knobs: turnable hit areas (enc = encoder 0..2, push = the key "
                    "a click sends; dial = the main dial).",
        "_license": "SPDX-License-Identifier: MIT",
        "art": "faces/ic705.svg", "width": W, "height": H,
        "lcd": {"x": lx, "y": ly, "w": lw, "h": lh, "px": [480, 272]},
        "keys": f.keys, "knobs": f.knobs,
        "led": {"x": 1060, "y": 60, "w": 12, "h": 12},
        "vars": {f"--{k}": v for k, v in D.items()},
    }
    HERE.mkdir(parents=True, exist_ok=True)
    (HERE / "ic705.svg").write_text("\n".join(f.o) + "\n")
    (HERE / "ic705.json").write_text(json.dumps(layout, indent=1, ensure_ascii=False) + "\n")
    (HERE / "themes.json").write_text(json.dumps({
        "_license": "SPDX-License-Identifier: MIT",
        "_comment": "face: radio = the drawing of the running model (faces/ic705). vars: colours of the drawing. "
                    "page: page background. Same ids and names as the TH-D74/TH-D75 themes.",
        "default": "radio", "colors": COLORS, "themes": THEMES}, indent=1, ensure_ascii=False) + "\n")
    print(f"faces/ic705.svg ({len(chr(10).join(f.o))} bytes), {len(f.keys)} keys, {len(f.knobs)} knobs")


if __name__ == "__main__":
    build()
