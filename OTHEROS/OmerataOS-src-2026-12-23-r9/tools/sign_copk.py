#!/usr/bin/env python3
"""Re-sign an existing OMERATAPKG1 file with the Omerata demo publisher key."""
import hashlib, hmac, os, sys

KEY = bytes([
    0x4F,0x6D,0x65,0x72,0x61,0x74,0x61,0x2D,0x50,0x6B,0x67,0x2D,0x4B,0x65,0x79,
    0x2D,0x32,0x30,0x32,0x36,0x2D,0x53,0x65,0x63,0x2D,0x41,0x75,0x74,0x68,0x2D,0x76
])

def canonical(text):
    lines = []
    for line in text.replace("\r\n", "\n").split("\n"):
        if line.startswith("sha256=") or line.startswith("sig=") or line.startswith("crc="):
            continue
        lines.append(line)
    body = "\n".join(lines).rstrip("\n") + "\n"
    return body.encode("utf-8")

def sign_file(path):
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    if not text.startswith("OMERATAPKG1") and not text.startswith("OMERATAAPP1"):
        raise SystemExit("not a package: " + path)
    body = canonical(text)
    sha = hashlib.sha256(body).hexdigest()
    sig = hmac.new(KEY, bytes.fromhex(sha), hashlib.sha256).hexdigest()
    data = body + ("sha256=%s\nsig=%s\n" % (sha, sig)).encode()
    with open(path, "wb") as f:
        f.write(data)
    print("signed %s (%d bytes)" % (path, len(data)))

if __name__ == "__main__":
    for p in sys.argv[1:]:
        sign_file(p)
