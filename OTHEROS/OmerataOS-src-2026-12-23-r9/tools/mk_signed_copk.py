#!/usr/bin/env python3
"""Create a signed OMERATAPKG1 .copk package with the kernel demo key."""
import hashlib, hmac, os, sys

KEY = bytes([
    0x4F,0x6D,0x65,0x72,0x61,0x74,0x61,0x2D,0x50,0x6B,0x67,0x2D,0x4B,0x65,0x79,
    0x2D,0x32,0x30,0x32,0x36,0x2D,0x53,0x65,0x63,0x2D,0x41,0x75,0x74,0x68,0x2D,0x76
])

BODY = """OMERATAPKG1
id=hello
name=Hello World
version=1.0.0
author=Omerata
icon=3
width=460
height=320
button=Say hello
caps=ui
body=This app was written in Omerata Dev and installed by AppInstaller.
"""

body = BODY.encode("utf-8")
if not body.endswith(b"\n"):
    body += b"\n"
sha = hashlib.sha256(body).hexdigest()
sig = hmac.new(KEY, bytes.fromhex(sha), hashlib.sha256).hexdigest()
data = body + ("sha256=%s\nsig=%s\n" % (sha, sig)).encode()
out = sys.argv[1] if len(sys.argv) > 1 else "tools/rootfs/home/user/Apps/hello.copk"
os.makedirs(os.path.dirname(out), exist_ok=True)
with open(out, "wb") as f:
    f.write(data)
print("%s: %d bytes sha256=%s" % (out, len(data), sha))

# An explicitly unsigned package used by the installer's detection demo.
if len(sys.argv) > 2:
    bad = BODY.replace("id=hello", "id=unsigned").replace("name=Hello World", "name=Unsigned Demo")
    bad = bad.encode("utf-8")
    if not bad.endswith(b"\n"):
        bad += b"\n"
    with open(sys.argv[2], "wb") as f:
        f.write(bad)
    print("%s: %d bytes (unsigned)" % (sys.argv[2], len(bad)))
