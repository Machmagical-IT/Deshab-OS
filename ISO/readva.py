"""按 VA（页表翻译）或 PA 读 dump 内存，输出 hex + UTF-16 解码。

用法: python3 readva.py <dump.elf> <addr> [len] [cr3]
addr 支持 0xffff...（VA）或纯物理值（显式 pa:0x... 前缀走物理直读）。
"""
import struct, sys, mmap

DUMP = sys.argv[1]
FORCE_PA = str(sys.argv[2]).startswith("pa:")
ADDR = int(str(sys.argv[2])[3:] if FORCE_PA else sys.argv[2], 0)
LN = int(sys.argv[3], 0) if len(sys.argv) > 3 else 96
CR3 = int(sys.argv[4], 0) if len(sys.argv) > 4 else 0x1AE000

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


if FORCE_PA:
    data = phys_read(ADDR, LN)
    base = "phys"
else:
    data = va_read(ADDR, LN)
    base = "va"

print("%s %s len=%d" % (base, hex(ADDR), len(data)))
for i in range(0, len(data), 16):
    chunk = data[i:i + 16]
    print("  +%04x: %s" % (i, chunk.hex()))

# UTF-16LE 解码尝试（前 256 字节内 printable 比例高则输出）
if len(data) >= 4:
    try:
        s = data.decode("utf-16-le", "replace")
        vis = sum(1 for c in s if c.isprintable() or c in "\r\n\t")
        if vis >= len(s) * 0.7:
            print("utf16: %r" % s)
    except Exception:
        pass
