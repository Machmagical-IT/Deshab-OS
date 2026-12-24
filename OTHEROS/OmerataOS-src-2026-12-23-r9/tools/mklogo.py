#!/usr/bin/env python3
"""Convert the OmerataOS boot logo PNG into the kernel's compact RLE blob.

Usage: python3 tools/mklogo.py kernel/bootlogo.png kernel/embed_logo.bin [size]

The PNG keeps its alpha channel; fully transparent pixels are normalised to
(0,0,0,0) so the RLE encoder can merge them into long runs.  Output format:

    4 bytes   magic "OLOG"
    u16 LE    width
    u16 LE    height
    per row   repeated: u16 LE run_length, u8 r, g, b, a
"""
import struct
import sys

from PIL import Image


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    src, dst = sys.argv[1], sys.argv[2]
    size = int(sys.argv[3]) if len(sys.argv) > 3 else 384
    im = Image.open(src).convert("RGBA")
    if im.size != (size, size):
        im = im.resize((size, size), Image.LANCZOS)
    px = im.load()
    runs = []
    total = 0
    for y in range(size):
        x = 0
        while x < size:
            r, g, b, a = px[x, y]
            if a == 0:
                r = g = b = 0
            j = x + 1
            while j < size:
                r2, g2, b2, a2 = px[j, y]
                if a2 == 0:
                    r2 = g2 = b2 = 0
                if (r2, g2, b2, a2) != (r, g, b, a):
                    break
                j += 1
            n = j - x
            runs.append(struct.pack("<HBBBB", n, r, g, b, a))
            total += n
            x = j
    assert total == size * size
    blob = b"OLOG" + struct.pack("<HH", size, size) + b"".join(runs)
    with open(dst, "wb") as f:
        f.write(blob)
    print("logo %dx%d: %d runs, %d bytes -> %s" % (size, size, len(runs), len(blob), dst))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())