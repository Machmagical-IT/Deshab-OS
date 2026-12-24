#!/usr/bin/env python3
"""Build a Omerata .copk package.

The .copk format is deliberately plain text: a manifest with a CRC32 trailer.
No compression and no binary payload.  The same bytes are what App Installer
verifies and copies into /bin.
"""
import argparse, os, re, sys, zlib

ID_RE = re.compile(r"^[a-z0-9][a-z0-9-]{0,19}$")
HEX = "0123456789ABCDEF"

def build(args):
    if not ID_RE.match(args.id):
        raise SystemExit("package id must be 1-20 chars: a-z, 0-9, '-'")
    fields = [
        ("id", args.id),
        ("name", args.name),
        ("version", args.version),
        ("author", args.author),
        ("icon", str(args.icon)),
        ("width", str(args.width)),
        ("height", str(args.height)),
        ("button", args.button),
        ("body", args.body),
    ]
    head = "OMERATAPKG1\n" + "".join("%s=%s\n" % (k, v) for k, v in fields)
    crc = zlib.crc32(head.encode("utf-8")) & 0xFFFFFFFF
    text = head + "crc=%08X\n" % crc
    out = args.out or os.path.join("tools", "packages", args.id + ".copk")
    os.makedirs(os.path.dirname(out) or ".", exist_ok=True)
    with open(out, "wb") as f:
        f.write(text.encode("utf-8"))
    print("%s  id=%s  crc=%08X  bytes=%d" % (out, args.id, crc, len(text)))

def verify(path):
    data = open(path, "rb").read()
    if not data.startswith(b"OMERATAPKG1\n"):
        raise SystemExit("missing OMERATAPKG1 header")
    idx = data.rfind(b"crc=")
    if idx < 0:
        raise SystemExit("missing crc= trailer")
    want = int(data[idx+4:idx+12], 16)
    got = zlib.crc32(data[:idx]) & 0xFFFFFFFF
    if want != got:
        raise SystemExit("CRC32 mismatch: want %08X got %08X" % (want, got))
    print("%s  crc=%08X  OK" % (path, got))

if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--verify", metavar="FILE")
    ap.add_argument("--id", default="hello")
    ap.add_argument("--name", default="Hello World")
    ap.add_argument("--version", default="1.0")
    ap.add_argument("--author", default="Omerata")
    ap.add_argument("--icon", type=int, default=3)
    ap.add_argument("--width", type=int, default=460)
    ap.add_argument("--height", type=int, default=320)
    ap.add_argument("--button", default="Say hello")
    ap.add_argument("--body", default="This app was written in Omerata Dev and installed by App Installer.")
    ap.add_argument("--out")
    a = ap.parse_args()
    if a.verify:
        verify(a.verify)
    else:
        build(a)
