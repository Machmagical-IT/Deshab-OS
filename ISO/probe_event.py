"""一次性探针：验证 PnpBootDeviceWait 等待的 event 对象归属与池头。

用法: python3 probe_event.py <dump.elf> x <cr3>
检查:
  A. tid0x14c ETHREAD=0xffffaa0fbcf753040 的 Cid.UniqueThread@1288 是否=0x14c
  B. event=0xffffaa0fbcf75348 前后池头（POOL_HEADER: PrevSize@-16, Size@-8）
  C. event 的 DISPATCHER_HEADER(Type@0, SignalState@4) 与 WaitListHead@8
"""
import struct, sys, mmap

DUMP = sys.argv[1]
CR3 = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x1ae000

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
            return mm[off + (pa - phys): off + (pa - phys) + avail]
    return b""


def read_u64(pa):
    b = phys_read(pa, 8)
    return struct.unpack("<Q", b)[0] if len(b) == 8 else None


def va2pa(va):
    pml4e = read_u64(CR3 + 8 * ((va >> 39) & 0x1FF))
    if not pml4e or not (pml4e & 1):
        return None
    pdpte = read_u64((pml4e & 0x000FFFFFFFFFF000) + 8 * ((va >> 30) & 0x1FF))
    if not pdpte or not (pdpte & 1):
        return None
    if pdpte & 0x80:
        return (pdpte & 0x000FFFFFC0000000) + (va & 0x3FFFFFFF)
    pde = read_u64((pdpte & 0x000FFFFFFFFFF000) + 8 * ((va >> 21) & 0x1FF))
    if not pde or not (pde & 1):
        return None
    if pde & 0x80:
        return (pde & 0x000FFFFFFFE00000) + (va & 0x1FFFFF)
    pte = read_u64((pde & 0x000FFFFFFFFFF000) + 8 * ((va >> 12) & 0x1FF))
    if not pte or not (pte & 1):
        return None
    return (pte & 0x000FFFFFFFFFF000) + (va & 0xFFF)


def va_read(va, n):
    out = b""
    while n > 0:
        pa = va2pa(va)
        if pa is None:
            break
        chunk = min(n, 0x1000 - (va & 0xFFF))
        out += phys_read(pa, chunk)
        va += chunk
        n -= chunk
    return out


def hx(va, n, tag):
    b = va_read(va, n)
    print("%s @%s: %s" % (tag, hex(va), b.hex() if b else "<unmapped>"))
    return b


# A. tid0x14c ETHREAD 验证
ETHREAD = 0xFFFFAA0FBCF753040
tid = va_read(ETHREAD + 1288 + 8, 8)
if len(tid) == 8:
    print("A. ETHREAD 0x...753040 Cid.UniqueThread = %s (want 0x14c)"
          % hex(struct.unpack("<Q", tid)[0]))
else:
    print("A. ETHREAD unmapped!")

# B/C. event
EV = 0xFFFFAA0FBCF75348
hx(EV - 16, 32, "B. event-16..+16")
ev = va_read(EV, 24)
if len(ev) == 24:
    typ = ev[0]
    sig = struct.unpack("<i", ev[4:8])[0]
    fl = struct.unpack("<Q", ev[8:16])[0]
    bl = struct.unpack("<Q", ev[16:24])[0]
    print("C. event Type=%d SignalState=%d WaitListHead flink=%s blink=%s"
          % (typ, sig, hex(fl), hex(bl)))

# 池头语义: 块起始-16 处 u64: prevsize(低8) | (size<<8 含 flags)
# BlockSize 单位=16B。判断 event 是否落在 ETHREAD 的池块内:
hdr = va_read(ETHREAD - 16, 16)
if len(hdr) == 16:
    prev, szw = struct.unpack("<QQ", hdr)
    blocksize16 = (szw >> 8) & 0xFFFFFF
    print("D. ETHREAD pool hdr: prev=%d size16=%d (%d bytes) -> block %s..%s"
          % (prev, blocksize16, blocksize16 * 16, hex(ETHREAD - 16),
             hex(ETHREAD - 16 + blocksize16 * 16)))

# tid0x14c 线程链节点处再看一眼（ETHREAD+1400 的 flink/blink）
lk = va_read(ETHREAD + 1400, 16)
if len(lk) == 16:
    fl, bl = struct.unpack("<QQ", lk)
    print("E. ThreadListEntry flink=%s blink=%s" % (hex(fl), hex(bl)))
