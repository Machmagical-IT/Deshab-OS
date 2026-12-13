#!/usr/bin/env python3
"""Convert the repository root ohMyLogo.png into the bootloader RGBA format.

Output layout (little-endian):
    magic[8] = b"DESHLOGO"
    width u32
    height u32
    background RGB u32 (0x00RRGGBB)
    reserved u32
    width * height * 4 bytes, R,G,B,A top-to-bottom

The source image is not resized or recompressed. The UEFI loader scales the
RGBA output to the current GOP mode with integer bilinear interpolation.
"""

import struct
import sys
from pathlib import Path

try:
    from PIL import Image
except ImportError:
    print("Pillow required: python -m pip install pillow", file=sys.stderr)
    sys.exit(1)

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SRC = ROOT / "ohMyLogo.png"
DEFAULT_DST = ROOT / "SYSTEM" / "ESP" / "system" / "boot-logo.rgba"
MAGIC = b"DESHLOGO"
HEADER_SIZE = 24


def corner_background(image: Image.Image) -> int:
    """Average four 5x5 corner patches to match the source backdrop."""
    pixels = image.load()
    width, height = image.size
    red = green = blue = count = 0
    for cx, cy in ((2, 2), (width - 3, 2), (2, height - 3), (width - 3, height - 3)):
        for dy in range(-2, 3):
            for dx in range(-2, 3):
                x = min(width - 1, max(0, cx + dx))
                y = min(height - 1, max(0, cy + dy))
                r, g, b, _ = pixels[x, y]
                red += r
                green += g
                blue += b
                count += 1
    return ((red // count) << 16) | ((green // count) << 8) | (blue // count)


def convert(src: Path, dst: Path) -> None:
    if not src.is_file():
        raise FileNotFoundError(f"boot logo source not found: {src}")

    with Image.open(src) as opened:
        image = opened.convert("RGBA")
        width, height = image.size
        if width < 1 or height < 1 or width > 4096 or height > 4096:
            raise ValueError(f"unsupported boot logo dimensions: {width}x{height}")
        background = corner_background(image)
        pixels = image.tobytes()

    expected = width * height * 4
    if len(pixels) != expected:
        raise ValueError(f"RGBA byte length mismatch: {len(pixels)} != {expected}")

    dst.parent.mkdir(parents=True, exist_ok=True)
    header = struct.pack("<8sIIII", MAGIC, width, height, background, 0)
    if len(header) != HEADER_SIZE:
        raise AssertionError("invalid boot logo header size")

    tmp = dst.with_name(dst.name + ".tmp")
    tmp.write_bytes(header + pixels)
    tmp.replace(dst)
    print(
        f"[gen_boot_logo] {src.name} -> {dst}: "
        f"{width}x{height}, {HEADER_SIZE + len(pixels)} bytes"
    )


def main() -> int:
    src = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else DEFAULT_SRC
    dst = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else DEFAULT_DST
    try:
        convert(src, dst)
    except Exception as exc:
        print(f"[gen_boot_logo] ERROR: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
