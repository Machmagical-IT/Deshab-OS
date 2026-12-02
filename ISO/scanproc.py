"""在 guest RAM 转储里查用户态进程标记（ASCII/UTF-16）。

用法: python3 scanproc.py <dump.elf>
"""
import mmap, os, sys

path = sys.argv[1]
pats = [b"Registry\x00", b"smss.exe\x00", b"Memory Compression",
        b"Secure System", "smss.exe".encode("utf-16-le"),
        "winlogon.exe".encode("utf-16-le"),
        b"System\x00\x00", b"oobe", b"windeploy",
        b"/SETUP", b"SetupType", b"/SOS", b"Bootmenupolicy",
        b"ntoskrnl.exe", b"windeploy.exe", b"setupcl.exe"]
size = os.path.getsize(path)
res = {p: 0 for p in pats}
with open(path, "rb") as f:
    mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    for off in range(0, size, 32 << 20):
        buf = mm[off:off + (32 << 20) + 64]
        for p in pats:
            res[p] += buf.count(p)
    mm.close()
for p, c in res.items():
    print("%-30r %d" % (p, c))
