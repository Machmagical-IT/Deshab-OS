#!/bin/sh
# Start the host-side Chromium bridge used by OmerataOS browser.app.
#   8889: webview.py (headless Chromium, 760x432 RGB565 frames)
#   8888: http_proxy.py (/webview/* relay, guest talks to 10.0.2.2:8888)
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
port_up() { python3 - "$1" <<'PY' >/dev/null 2>&1
import socket, sys
s = socket.socket(); s.settimeout(0.5)
s.connect(("127.0.0.1", int(sys.argv[1]))); s.close()
PY
}
if ! port_up 8889; then
    nohup python3 "$ROOT/tools/webview.py" >/tmp/omerata-webview.log 2>&1 &
    echo "started webview.py (pid $!) on :8889"
fi
if ! port_up 8888; then
    nohup python3 "$ROOT/tools/http_proxy.py" >/tmp/omerata-proxy.log 2>&1 &
    echo "started http_proxy.py (pid $!) on :8888"
fi
python3 - <<'PY'
import socket, time, sys
for _ in range(40):
    ok = True
    for port in (8889, 8888):
        try:
            s = socket.socket(); s.settimeout(0.3); s.connect(("127.0.0.1", port)); s.close()
        except Exception:
            ok = False
    if ok:
        print("webview bridge ready: guest -> http://10.0.2.2:8888/webview/view?url=...")
        sys.exit(0)
    time.sleep(0.25)
print("webview bridge did not become ready in time"); sys.exit(1)
PY
