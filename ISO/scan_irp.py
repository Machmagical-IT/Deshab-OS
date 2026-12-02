"""全 dump 扫描搜索 UserEvent=0xffffaa0fbcf75348 的挂起 IRP。

用法: python3 scan_irp.py <dump.elf>
命中后按 IRP 布局解读: IoStatus@48, UserEvent@80, Overlay.DeviceObject@88。
"""
import struct, sys, mmap

DUMP = sys.argv[1]
NEEDLE = struct.pack("<Q", int(sys.argv[2], 16) if len(sys.argv) > 2
                     else 0xFFFFAA0FBCF75348)

f = open(DUMP, "rb")
mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
e_phoff = struct.unpack_from("<Q", mm, 32)[0]
e_phentsize, e_phnum = struct.unpack_from("<HH", mm, 54)
segs = []
for i in range(e_phnum):
    o = e_phoff + i * e_phentsize
    p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz = \
        struct.unpack_from("<IIQQQQQ", mm, o)
    if p_type == 1:
        segs.append((p_paddr, p_filesz, p_offset))

print("needle:", NEEDLE.hex())
hits = []
for phys, sz, off in segs:
    pos = 0
    view = memoryview(mm)[off:off + sz]
    while True:
        i = view.tobytes().find(NEEDLE, pos) if False else -1
        break
    # 用 mmap 自身 find 更省内存
    i = mm.find(NEEDLE, off, off + sz)
    while i != -1 and i < off + sz:
        hits.append(phys + (i - off))
        i = mm.find(NEEDLE, i + 1, off + sz)

print("hits:", len(hits))


def phys_read(pa, n):
    for phys, sz, off in segs:
        if phys <= pa < phys + sz:
            avail = min(n, phys + sz - pa)
            return bytes(mm[off + (pa - phys): off + (pa - phys) + avail])
    return b""


def pu64(pa):
    b = phys_read(pa, 8)
    return struct.unpack("<Q", b)[0] if len(b) == 8 else None


def pu32(pa):
    b = phys_read(pa, 4)
    return struct.unpack("<I", b)[0] if len(b) == 4 else None


for h in hits[:60]:
    print("phys=%s" % hex(h))
    # 假设该命中=IRP.UserEvent@80 → IRP 起点=h-80
    irp = h - 80
    t = phys_read(irp, 1)
    if t and t[0] == 6:
        st = pu32(irp + 48)
        dev = pu64(irp + 88)
        fob = pu64(irp + 96)
        stk = phys_read(irp + 66, 1)
        print("  -> IRP@phys %s: Status=%s DevObj=%s FileObj=%s StackCount=%s"
              % (hex(irp), hex(st) if st is not None else None,
                 hex(dev) if dev else None, hex(fob) if fob else None,
                 stk[0] if stk else None))
    else:
        print("  -> not IRP (u8@-80=%s)" % (t.hex() if t else "?"))
