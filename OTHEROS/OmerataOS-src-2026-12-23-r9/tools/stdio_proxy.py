#!/usr/bin/env python3
"""stdio HTTP bridge used with QEMU 'guestfwd'. One request per process."""
import sys, urllib.request, urllib.error
data = b""
while b"\r\n\r\n" not in data:
    line = sys.stdin.buffer.readline()
    if not line: break
    data += line
if not data:
    sys.exit(0)
open("/tmp/stdio_proxy.log","a").write("REQ %r\n" % data[:200])
parts = data.split(b"\r\n",1)[0].decode("latin1").split()
url = parts[1] if len(parts) > 1 else ""
try:
    req = urllib.request.Request(url, headers={"User-Agent": "Omerata/1.0"})
    r = urllib.request.urlopen(req, timeout=15)
    body = r.read()
    out = b"HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
    out += ("Content-Length: %d\r\nConnection: close\r\n\r\n" % len(body)).encode() + body
except urllib.error.HTTPError as e:
    body = e.read()
    out = ("HTTP/1.0 %d %s\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" % (e.code, e.reason, len(body))).encode() + body
except Exception as e:
    open("/tmp/stdio_proxy.log","a").write("ERR %s %r\n" % (url, e))
    out = b"HTTP/1.0 502 Bad Gateway\r\n\r\n" + str(e).encode()
sys.stdout.buffer.write(out)
sys.stdout.buffer.flush()
