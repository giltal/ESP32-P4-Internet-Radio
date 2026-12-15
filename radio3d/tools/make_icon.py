#!/usr/bin/env python3
"""python radio3d/tools/make_icon.py -> radio3d/icon.png (88x88): a vinyl record on a night sky.
Drawn at 4x and scaled down for smooth edges. Needs Pillow (the system Python has it)."""
import math
import os
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(os.path.dirname(HERE), "icon.png")
S = 88 * 4

img = Image.new("RGBA", (S, S))
px = img.load()
for y in range(S):                                   # sky: deep blue at the top to purple
    t = y / (S - 1)
    r, g, b = int(14 + 60 * t), int(16 + 10 * t), int(48 + 50 * t)
    for x in range(S):
        px[x, y] = (r, g, b, 255)
d = ImageDraw.Draw(img)

for i, (sx, sy) in enumerate([(40, 36), (300, 50), (250, 20), (70, 300), (320, 290), (24, 180)]):
    rr = 3 if i % 2 else 2
    d.ellipse((sx - rr, sy - rr, sx + rr, sy + rr), fill=(230, 230, 255, 220))

cx, cy, R = S / 2, S / 2 + 6, S * 0.40
d.ellipse((cx - R + 10, cy - R + 26, cx + R + 10, cy + R + 26), fill=(0, 0, 0, 90))    # shadow
d.ellipse((cx - R, cy - R, cx + R, cy + R), fill=(18, 18, 22, 255))
for k in range(9):                                   # grooves
    rr = R * (0.94 - k * 0.06)
    shade = 40 if k % 2 else 30
    d.ellipse((cx - rr, cy - rr, cx + rr, cy + rr), outline=(shade, shade, shade + 6, 255), width=3)
for a0 in (200, 20):                                 # light catching the grooves
    d.arc((cx - R * 0.9, cy - R * 0.9, cx + R * 0.9, cy + R * 0.9), a0, a0 + 40, fill=(120, 120, 140, 160), width=10)
L = R * 0.36
d.ellipse((cx - L, cy - L, cx + L, cy + L), fill=(245, 166, 35, 255))                 # amber label
d.ellipse((cx - L * 0.55, cy - L * 0.85, cx + L * 0.15, cy - L * 0.35), fill=(255, 214, 140, 255))
h = 9
d.ellipse((cx - h, cy - h, cx + h, cy + h), fill=(20, 20, 24, 255))

for i in range(5):                                   # spectrum bars along the bottom
    bh = [60, 100, 76, 120, 50][i]
    x0 = 30 + i * 64
    col = [(60, 200, 220), (110, 150, 240), (170, 110, 240), (220, 90, 200), (240, 90, 140)][i]
    d.rounded_rectangle((x0, S - 14 - bh * 0.5, x0 + 40, S - 14), radius=8, fill=col + (150,))

img.resize((88, 88), Image.LANCZOS).save(OUT)
print("icon:", OUT)
