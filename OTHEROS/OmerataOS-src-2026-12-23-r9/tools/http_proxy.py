#!/usr/bin/env python3
"""Tiny HTTP/1.0 forward proxy for the Omerata guest.

QEMU user-net maps 10.0.2.2 to the host loopback.  The sandbox only reaches
the internet through its HTTP proxy, so the guest talks to this bridge and
this bridge uses urllib (which honours HTTP_PROXY/NO_PROXY).
"""
import socket, threading, urllib.request, urllib.error, sys, json

HOST, PORT = "0.0.0.0", 8888

def handle(c):
    try:
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = c.recv(4096)
            if not chunk: return
            data += chunk
        line = data.split(b"\r\n", 1)[0].decode("latin1")
        parts = line.split()
        if len(parts) < 2: return
        url = parts[1]
        if '/webview' in url:
            try:
                path = url.split('/webview', 1)[1] or '/'
                r = urllib.request.urlopen(urllib.request.Request('http://127.0.0.1:8889' + path,
                                             headers={'User-Agent':'Omerata/1.0'}), timeout=45)
                body = r.read()
                c.sendall(b'HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\n')
                c.sendall(('Content-Length: %d\r\nConnection: close\r\n\r\n' % len(body)).encode()); c.sendall(body)
            except Exception as e:
                c.sendall(b'HTTP/1.0 502 Bad Gateway\r\n\r\n' + str(e).encode())
            return
        if '/bili-text' in url:
            try:
                api = 'https://api.bilibili.com/x/web-interface/popular?ps=20&pn=1'
                r = urllib.request.urlopen(urllib.request.Request(api, headers={'User-Agent':'Omerata/1.0'}), timeout=15)
                d = json.loads(r.read().decode('utf-8'))
                out = ['BILIBILI TEXT', '']
                for i, v in enumerate(d.get('data',{}).get('list',[])[:20], 1):
                    dur = int(v.get('duration',0)); out.append('%d. %s' % (i, v.get('title','')))
                    out.append('   %d:%02d  %s' % (dur//60, dur%60, v.get('bvid','')))
                body = ('\n'.join(out)+'\n').encode('utf-8')
                c.sendall(b'HTTP/1.0 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n')
                c.sendall(('Content-Length: %d\r\nConnection: close\r\n\r\n' % len(body)).encode()); c.sendall(body)
            except Exception as e:
                c.sendall(b'HTTP/1.0 502 Bad Gateway\r\n\r\n' + str(e).encode())
            return
        if not (url.startswith("http://") or url.startswith("https://")):
            c.sendall(b"HTTP/1.0 400 Bad Request\r\n\r\n")
            return
        req = urllib.request.Request(url, headers={"User-Agent": "Omerata/1.0"})
        try:
            r = urllib.request.urlopen(req, timeout=15)
            body = r.read()
            c.sendall(b"HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n")
            c.sendall(("Content-Length: %d\r\nConnection: close\r\n\r\n" % len(body)).encode())
            c.sendall(body)
        except urllib.error.HTTPError as e:
            body = e.read()
            c.sendall(("HTTP/1.0 %d %s\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" %
                       (e.code, e.reason, len(body))).encode())
            c.sendall(body)
        except Exception as e:
            c.sendall(b"HTTP/1.0 502 Bad Gateway\r\n\r\n" + str(e).encode())
    finally:
        try: c.close()
        except: pass

def main():
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((HOST, PORT)); s.listen(16)
    sys.stderr.write("proxy listening on %s:%d\n" % (HOST, PORT)); sys.stderr.flush()
    while True:
        c, _ = s.accept()
        threading.Thread(target=handle, args=(c,), daemon=True).start()

if __name__ == "__main__":
    main()
