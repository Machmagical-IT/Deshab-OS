#!/usr/bin/env python3
"""Headless Chromium view for the Omerata browser.

The guest is a thin client: this bridge owns a real browser, so modern
JavaScript, cookies, TLS and media are handled by Chromium.  The guest gets
760x432 RGB565 frames over plain HTTP and forwards mouse/key events back.

Run:  python3 tools/webview.py
"""
import io, json, os, queue, sys, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from playwright.sync_api import sync_playwright
from PIL import Image

HOST, PORT = "0.0.0.0", 8889
VW, VH = 760, 432
CHROME = "/usr/local/bin/chromium"

class Job:
    def __init__(self, kind, **kw):
        self.kind, self.kw = kind, kw
        self.done = threading.Event()
        self.result = None

jobs = queue.Queue()

def worker():
    p = sync_playwright().start()
    browser = p.chromium.launch(headless=True, executable_path=CHROME,
                                args=["--no-sandbox", "--disable-dev-shm-usage",
                                      "--autoplay-policy=no-user-gesture-required",
                                      "--disable-gpu"])
    ua = ("Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
          "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36")
    context = browser.new_context(viewport={"width": VW, "height": VH},
                                  device_scale_factor=1,
                                  user_agent=ua,
                                  locale="zh-CN",
                                  extra_http_headers={"Accept-Language": "zh-CN,zh;q=0.9"})
    page = context.new_page()
    page.goto("about:blank")
    current = None

    def shot():
        buf = page.screenshot(type="png")
        im = Image.open(io.BytesIO(buf)).convert("RGB")
        im.save("/tmp/source_last.png")
        raw = im.tobytes()
        out = bytearray(VW * VH * 2)
        j = 0
        for i in range(0, len(raw), 3):
            r, g, b = raw[i], raw[i + 1], raw[i + 2]
            g6 = g >> 2
            out[j] = ((g6 & 0x07) << 5) | (b >> 3)              # low byte: G low 3 + B 5
            out[j + 1] = ((r >> 3) << 3) | (g6 >> 3)           # high byte: R 5 + G high 3
            j += 2
        # little-endian RGB565: low byte = (g<<3)|b, high byte = (r<<3)|(g>>3)
        return bytes(out)

    while True:
        job = jobs.get()
        try:
            if job.kind == "navigate":
                url = job.kw["url"]
                # Always reload on an explicit navigation.  Baidu's landing
                # script rewrites https:// to http:// and can briefly leave
                # the page on a white intermediate document; reusing the old
                # page made the guest capture that blank frame.
                page.goto(url, wait_until="load", timeout=30000)
                time.sleep(3.5)
                current = url
                job.result = shot()
            elif job.kind == "click":
                old_url = page.url
                page.mouse.click(job.kw["x"], job.kw["y"])
                changed = False
                t0 = time.time()
                while time.time() - t0 < 2.5:
                    page.wait_for_timeout(150)
                    if page.url != old_url:
                        changed = True
                        break
                if changed:
                    try:
                        page.wait_for_load_state("domcontentloaded", timeout=6000)
                    except Exception:
                        pass
                    time.sleep(2.0)
                else:
                    time.sleep(0.6)
                current = page.url
                job.result = shot()
            elif job.kind == "scroll":
                page.mouse.wheel(0, job.kw["dy"])
                time.sleep(0.6)
                job.result = shot()
            elif job.kind == "key":
                text = job.kw["text"]
                if text == "{BS}":
                    page.keyboard.press("Backspace")
                    time.sleep(0.4)
                elif text == "{ENTER}":
                    old_url = page.url
                    page.keyboard.press("Enter")
                    changed = False
                    t0 = time.time()
                    while time.time() - t0 < 8:
                        page.wait_for_timeout(150)
                        if page.url != old_url:
                            changed = True
                            break
                    if changed:
                        try:
                            page.wait_for_load_state("domcontentloaded", timeout=6000)
                        except Exception:
                            pass
                        time.sleep(2.5)
                    else:
                        time.sleep(0.5)
                    current = page.url
                else:
                    page.keyboard.type(text)
                    time.sleep(0.4)
                job.result = shot()
            elif job.kind == "video":
                page.goto(job.kw["url"], wait_until="domcontentloaded", timeout=25000)
                time.sleep(2.0)
                try:
                    page.mouse.click(VW // 2, VH // 2)
                except Exception:
                    pass
                time.sleep(1.0)
                current = job.kw["url"]
                job.result = shot()
            elif job.kind == "info":
                job.result = {"title": page.title(), "url": page.url}
        except Exception as e:
            job.result = e
        job.done.set()

def run(kind, timeout=40, **kw):
    job = Job(kind, **kw)
    jobs.put(job)
    if not job.done.wait(timeout):
        return None
    return job.result

def rgb565_png(data):
    # not used; kept for debugging a frame if needed
    return data

def parse_url(raw):
    if raw.startswith("/view?") or raw.startswith("/click?") or raw.startswith("/scroll?") or raw.startswith("/key?"):
        qs = urllib.parse.parse_qs(urllib.parse.urlparse(raw).query)
        return {k: v[0] for k, v in qs.items()}
    return {}

class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"
    def log_message(self, fmt, *args):
        sys.stderr.write("webview: " + (fmt % args) + "\n")

    def _send(self, code, body, ctype="application/octet-stream"):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        # The guest proxy sends an absolute-form request line.
        path = self.path
        if path.startswith("http://") or path.startswith("https://"):
            path = urllib.parse.urlparse(path).path + ("?" + urllib.parse.urlparse(path).query if urllib.parse.urlparse(path).query else "")
        try:
            if path.startswith("/view"):
                q = parse_url(path)
                url = q.get("url", "")
                if not url:
                    self._send(400, b"missing url"); return
                data = run("navigate", url=url)
                if isinstance(data, Exception) or data is None:
                    self._send(502, str(data).encode()); return
                self._send(200, data)
            elif path.startswith("/click"):
                q = parse_url(path)
                data = run("click", x=int(float(q.get("x", "0"))), y=int(float(q.get("y", "0"))))
                self._send(502, str(data).encode()) if (data is None or isinstance(data, Exception)) else self._send(200, data)
            elif path.startswith("/scroll"):
                q = parse_url(path)
                data = run("scroll", dy=int(float(q.get("dy", "0"))))
                self._send(502, str(data).encode()) if (data is None or isinstance(data, Exception)) else self._send(200, data)
            elif path.startswith("/key"):
                q = parse_url(path)
                data = run("key", text=q.get("k", ""))
                self._send(502, str(data).encode()) if (data is None or isinstance(data, Exception)) else self._send(200, data)
            elif path.startswith("/info"):
                self._send(200, json.dumps(run("info") or {}).encode(), "application/json")
            else:
                self._send(404, b"not found")
        except Exception as e:
            try: self._send(502, str(e).encode())
            except Exception: pass

def main():
    threading.Thread(target=worker, daemon=True).start()
    s = ThreadingHTTPServer((HOST, PORT), Handler)
    s.daemon_threads = True
    sys.stderr.write("webview listening on %s:%d (%dx%d)\n" % (HOST, PORT, VW, VH))
    sys.stderr.flush()
    s.serve_forever()

if __name__ == "__main__":
    main()
