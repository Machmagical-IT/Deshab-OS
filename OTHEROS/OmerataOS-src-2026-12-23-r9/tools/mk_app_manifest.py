#!/usr/bin/env python3
"""Generate /bin/apps.sha256 for the ring-3 app trust manifest."""
import hashlib, os, sys

root = sys.argv[1] if len(sys.argv) > 1 else "tools/rootfs/bin"
out = os.path.join(root, "apps.sha256")
lines = []
for name in sorted(os.listdir(root)):
    if not name.endswith(".app"):
        continue
    path = os.path.join(root, name)
    with open(path, "rb") as f:
        h = hashlib.sha256(f.read()).hexdigest()
    lines.append("%s  /bin/%s" % (h, name))
with open(out, "w", encoding="utf-8", newline="\n") as f:
    f.write("\n".join(lines) + ("\n" if lines else ""))
print("apps.sha256: %d images" % len(lines))
