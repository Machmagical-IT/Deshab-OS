#!/usr/bin/env python3
"""Build the Omerata OS CJK atlases.

  /system/cjk.dat   16x16  4bpp  full GB2312 level-1 + punctuation + UI chars
  /system/cjk32.dat 32x32  4bpp  only the characters used in UI headings

Glyphs come from an outline face rendered large, optionally given one pixel of
weight, then downsampled with Lanczos so the stored 4-bit alpha keeps a real
grey ramp rather than a hard bitmap edge.
"""
import os, re, struct, glob
from PIL import Image, ImageDraw, ImageFont, ImageFilter

FONT  = "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc"
INDEX = 0
ROOT  = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

PUNCT = "，。、；：？！…—·（）【】《》〈〉「」『』“”‘’％＋－＝／＼＠＃＆＊＞＜～｜↑↓←→"

def gb2312_level1():
    out = []
    for hi in range(0xB0, 0xF8):
        for lo in range(0xA1, 0xFF):
            try:
                ch = bytes((hi, lo)).decode("gb2312")
            except UnicodeDecodeError:
                continue
            if len(ch) == 1 and '\u4e00' <= ch <= '\u9fff':
                out.append(ch)
    return out

def ui_chars():
    chars = set()
    paths = glob.glob(os.path.join(ROOT, "kernel", "*.c")) + \
            glob.glob(os.path.join(ROOT, "kernel", "*.h")) + \
            glob.glob(os.path.join(ROOT, "apps", "*.c")) + \
            glob.glob(os.path.join(ROOT, "apps", "*.h")) + \
            glob.glob(os.path.join(ROOT, "tools", "rootfs", "www", "*.html"))
    for path in paths:
        for ch in open(path, encoding="utf-8", errors="ignore").read():
            if '\u4e00' <= ch <= '\u9fff' or ch in PUNCT:
                chars.add(ch)
    return chars

font = ImageFont.truetype(FONT, 40, index=INDEX)

def render(ch, size, weight):
    src = 40
    im = Image.new("L", (src, src), 0)
    d = ImageDraw.Draw(im)
    d.text((src // 2, src // 2 - 1), ch, font=font, fill=255, anchor="mm")
    if weight:
        im = im.filter(ImageFilter.MaxFilter(3))
    return im.resize((size, size), Image.LANCZOS)

def quantize(im):
    b = bytearray()
    px = im.load()
    n = im.size[0]
    for y in range(n):
        for x in range(0, n, 2):
            hi = px[x, y] // 17
            lo = px[x + 1, y] // 17 if x + 1 < n else 0
            b.append((hi << 4) | lo)
    return bytes(b)

def atlas(path, magic, cell, chars, weight):
    glyphs = []
    missing = []
    for ch in chars:
        im = render(ch, cell, weight)
        if im.getbbox() is None and ch not in "　":
            missing.append(ch)
            continue
        glyphs.append((ord(ch), quantize(im)))
    glyphs.sort(key=lambda t: t[0])
    order = [cp for cp, _ in glyphs]
    idx = {}
    for i, cp in enumerate(order):
        idx[cp] = i
    with open(path, "wb") as f:
        f.write(magic.encode())
        f.write(struct.pack("<HHBB", len(glyphs), cell, cell, 4))
        for cp, _ in glyphs:                     # index in unicode order
            f.write(struct.pack("<HH", cp, idx[cp]))
        for cp, bmp in glyphs:                   # glyph bodies in slot order
            f.write(bmp)
    print("%s: %d glyphs, %d bytes%s" % (path, len(glyphs), os.path.getsize(path),
          ("  missing=" + "".join(missing)) if missing else ""))
    return glyphs

def main():
    base = sorted(set(PUNCT) | set(gb2312_level1()) | ui_chars(), key=ord)
    asc16 = atlas(os.path.join(ROOT, "tools", "rootfs", "system", "cjk.dat"),
                  "CJK1", 16, base, False)
    ui = sorted(ui_chars(), key=ord)
    asc32 = atlas(os.path.join(ROOT, "tools", "rootfs", "system", "cjk32.dat"),
                  "CJK2", 32, ui, False)

    # contact sheet: rows of the characters that matter most
    sample = "中文系统界面设置文件终端显示器网络声音存储日期通知用户锁定应用关于电源快捷键"
    cols, cell = 30, 40
    rows = (len(sample) + cols - 1) // cols
    sheet = Image.new("RGB", (cols * cell, rows * cell), (246, 248, 252))
    d = ImageDraw.Draw(sheet)
    layer = Image.new("L", (cols * cell, rows * cell), 0)
    ld = ImageDraw.Draw(layer)
    for i, ch in enumerate(sample):
        ld.text(((i % cols) * cell + cell // 2, (i // cols) * cell + cell // 2), ch,
                font=ImageFont.truetype(FONT, 34, index=INDEX), fill=255, anchor="mm")
    sheet.paste((20, 28, 44), (0, 0), layer)
    sheet.save(os.path.join(ROOT, "out", "cjk-sheet.png"))
    print("sheet ok")

if __name__ == "__main__":
    main()
