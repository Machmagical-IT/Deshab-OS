"""dump event 指针三个命中的上下文（一次性）。"""
import struct, sys, mmap

DUMP = sys.argv[1]
HITS = [int(a, 16) for a in sys.argv[2:]]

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


def phys_read(pa, n):
    for phys, sz, off in segs:
        if phys <= pa < phys + sz:
            avail = min(n, phys + sz - pa)
            return bytes(mm[off + (pa - phys): off + (pa - phys) + avail])
    return b""


for h in HITS:
    print("=== phys %s ===" % hex(h))
    b = phys_read(h - 96, 224)
    if len(b) < 224:
        print("  short read %d" % len(b))
        continue
    for i in range(0, len(b), 8):
        v = struct.unpack_from("<Q", b, i)[0]
        pa = h - 96 + i
        mark = " <== event" if v == 0xFFFFAA0FBCF75348 else ""
        # 标注可识别的小值
        extra = ""
        if v < 0x100:
            extra = " (small=%d)" % v
        print("  %s: %016x%s%s" % (hex(pa), v, extra, mark))
