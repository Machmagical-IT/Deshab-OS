#!/usr/bin/env python3
"""Build the 18x18 anti-aliased GB2312 level-1 glyph atlas used by the
text-mode Bilibili viewer.  Format: 'CJ18', u32 count, u32 cell, then
entries of u32 codepoint + cell*cell alpha bytes, sorted by codepoint."""
import struct
from PIL import Image, ImageDraw, ImageFont
import os

FONT = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
CELL = 18
SIZE = 17
OUT = os.path.join(os.path.dirname(__file__), "rootfs", "www", "cjk16.bin")

chars = []
for hi in range(0xB0, 0xD8):
    for lo in range(0xA1, 0xFF):
        try:
            ch = bytes((hi, lo)).decode("gb2312")
        except UnicodeDecodeError:
            continue
        if len(ch) == 1:
            chars.append(ch)
chars = sorted(set(chars), key=ord)

font = ImageFont.truetype(FONT, SIZE, index=0)
glyphs = []
for ch in chars:
    im = Image.new("L", (CELL, CELL), 0)
    d = ImageDraw.Draw(im)
    d.text((CELL / 2, CELL / 2 - 1), ch, font=font, fill=255, anchor="mm")
    glyphs.append((ord(ch), im.tobytes()))

with open(OUT, "wb") as f:
    f.write(b"CJ18" + struct.pack("<II", len(glyphs), CELL))
    for cp, bmp in glyphs:
        f.write(struct.pack("<I", cp) + bmp)

# preview strip
prev = Image.new("RGB", (CELL * 60, CELL), (246, 248, 252))
p = prev.load()
for i, (cp, bmp) in enumerate(glyphs[:60]):
    for y in range(CELL):
        for x in range(CELL):
            a = bmp[y * CELL + x]
            base = 246
            v = (255 - base) * a // 255 + base
            p[i * CELL + x, y] = (v, v, v)
prev.save(os.path.join(os.path.dirname(__file__), "..", "docs", "cjk-preview.png"))
print("glyphs=%d bytes=%d" % (len(glyphs), os.path.getsize(OUT)))
