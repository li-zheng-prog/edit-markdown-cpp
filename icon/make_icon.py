# -*- coding: utf-8 -*-
"""Make an iOS app-icon version of the M logo.

Geometry (Apple iOS app-icon spec):
  * canvas 1024 x 1024
  * Apple "squircle" mask: superellipse |x|^5 + |y|^5 <= 1 fitted to the square.
    n = 5 gives the icon its continuous-curvature corners; measured on the
    square it is the 22.37 % corner radius (229 px at 1024) that Apple's icon
    grid is specified with.
  * the letter ink is centred exactly on the canvas and keeps the source scale
    (ink width stays 73 % of the side).
  * everything outside the squircle is transparent (alpha = 0).

Usage:
  python make_icon.py [--src logo_src.png] [--out icon_1024_ios_squircle.png]
                      [--preview icon_preview.png] [--zoom icon_corner_zoom.png]
"""
import argparse
from pathlib import Path
import numpy as np
from PIL import Image

SCRIPT_DIR = Path(__file__).resolve().parent

parser = argparse.ArgumentParser(description="Generate Apple-squircle 1024x1024 Edit Markdown app icon.")
parser.add_argument("--src", type=Path, default=SCRIPT_DIR / "logo_src.png", help="Input 1824x1824 grayscale logo PNG")
parser.add_argument("--out", type=Path, default=SCRIPT_DIR / "icon_1024_ios_squircle.png", help="Output 1024x1024 RGBA icon PNG")
parser.add_argument("--preview", type=Path, default=SCRIPT_DIR / "icon_preview.png", help="Output contact-sheet preview PNG")
parser.add_argument("--zoom", type=Path, default=SCRIPT_DIR / "icon_corner_zoom.png", help="Output corner zoom inspection PNG")
args = parser.parse_args()

SRC = args.src
OUT = args.out
PREVIEW = args.preview
ZOOM = args.zoom

S = 1024          # output side
N_EXP = 5.0       # superellipse exponent (= Apple squircle)
SS = 8            # supersampling used for the mask


def squircle_mask(size, n=N_EXP, ss=SS):
    """Anti-aliased mask of |x|^n + |y|^n <= 1 over a size x size canvas."""
    half = size / 2.0
    coords = (np.arange(ss * size) + 0.5) / ss - half
    out = np.empty((size, size), dtype=np.float32)
    for y0 in range(0, ss * size, 1024):
        y1 = min(y0 + 1024, ss * size)
        v = np.abs(coords[y0:y1])[:, None].astype(np.float32) / half
        u = np.abs(coords)[None, :].astype(np.float32) / half
        inside = (u ** n + v ** n) <= 1.0
        rows = (y1 - y0) // ss
        out[y0 // ss:y0 // ss + rows] = inside.astype(np.float32).reshape(
            rows, ss, size, ss).mean(axis=(1, 3))
    return out


# ------------------------------------------------------------------- the icon
src = Image.open(SRC).convert("L")
assert src.size == (1824, 1824), src.size
gray = np.array(src, dtype=np.float32)

ys, xs = np.nonzero(gray > 128)
bb = (int(xs.min()), int(ys.min()), int(xs.max()), int(ys.max()))
cx, cy = (bb[0] + bb[2]) / 2.0, (bb[1] + bb[3]) / 2.0
print("source ink bbox  :", bb, "w/h", bb[2] - bb[0] + 1, bb[3] - bb[1] + 1)
print("source ink centre: (%.1f, %.1f)  - canvas centre (911.5, 911.5)" % (cx, cy))

# place the ink centre on the canvas centre, keeping the source scale
BIG = S * 2                                    # 2x stage, then exact 2:1 down
sb = 1824.0 / BIG
cc = (S - 1) / 2.0                             # canvas centre, pixel-index space
placed = Image.fromarray(np.uint8(np.clip(gray, 0, 255)), "L").transform(
    (BIG, BIG), Image.AFFINE,
    (sb, 0, cx - (cc * 2.0 + 0.5) * sb, 0, sb, cy - (cc * 2.0 + 0.5) * sb),
    resample=Image.BICUBIC, fillcolor=0,
)
g = np.array(placed.resize((S, S), Image.LANCZOS), dtype=np.float32)

mask = squircle_mask(S)
alpha = np.clip(mask, 0.0, 1.0)
rgb = np.clip(g, 0, 255)
icon = Image.fromarray(
    np.dstack([rgb, rgb, rgb, alpha * 255.0]).round().astype(np.uint8), "RGBA")
icon.save(OUT)

# ------------------------------------------------------------------ self-check
o = np.array(icon)
a = o[..., 3]
ink = (a > 0) & (o[..., 0] > 128)
ys2, xs2 = np.nonzero(ink)
b2 = (int(xs2.min()), int(ys2.min()), int(xs2.max()), int(ys2.max()))
print("output ink bbox  :", b2, "w/h", b2[2] - b2[0] + 1, b2[3] - b2[1] + 1)
print("output ink centre: (%.1f, %.1f)   canvas centre (%.1f, %.1f)"
      % ((b2[0] + b2[2]) / 2.0, (b2[1] + b2[3]) / 2.0, cc, cc))
print("margins L/R/T/B  :", b2[0], S - 1 - b2[2], b2[1], S - 1 - b2[3])
print("ink width        : %.2f %% of the side" % (100.0 * (b2[2] - b2[0] + 1) / S))
print("corners alpha    :", a[0, 0], a[0, -1], a[-1, 0], a[-1, -1])
print("edge mids alpha  :", a[0, S // 2], a[-1, S // 2], a[S // 2, 0], a[S // 2, -1])
print("partial alpha px :", int(((a > 0) & (a < 255)).sum()))
print("45deg inset      :", int(np.argmax(np.diagonal(mask) > 0.5)), "px (= 229 px radius on the diagonal)")
edge = np.array([np.argmax(a[y] > 127) for y in range(0, 300)])
print("corner dx/dy     : min %.2f  max %.2f  (smooth: %s)"
      % (np.diff(edge).min(), np.diff(edge).max(), bool((np.diff(edge) <= 0).all())))

# -------------------------------------------------------------------- previews
sheet = Image.new("RGB", (1500, 620), (246, 246, 248))
for x0, bg in [(20, (255, 255, 255)), (400, (28, 28, 30)), (780, (200, 203, 208))]:
    tile = Image.new("RGB", (300, 300), bg)
    small = icon.resize((260, 260), Image.LANCZOS)
    tile.paste(small, (20, 20), small)
    sheet.paste(tile, (x0, 40))
for i, px in enumerate((180, 120, 60, 40)):
    s = icon.resize((px, px), Image.LANCZOS)
    sheet.paste(s, (40 + i * 200 + (120 - px // 2), 420), s)
sheet.save(PREVIEW)

zb = Image.new("RGB", (620, 620), (255, 255, 255))
zn = icon.crop((0, 0, 300, 300)).resize((600, 600), Image.NEAREST)
zb.paste(zn, (10, 10), zn)
zb.save(ZOOM)
print("saved", OUT)
