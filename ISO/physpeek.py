"""读指定物理地址内容判定 0x0d000000 段性质（一次性）。"""
import struct, sys, mmap

DUMP = sys.argv[1]
ADDRS = [int(a, 16) for a in sys.argv[2:]]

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


for a in ADDRS:
    b = phys_read(a, 48)
    print("phys %s: %s" % (hex(a), b.hex() if b else "<unmapped>"))

# VA 模式：页表翻译后读
CR3 = 0x1AE000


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


print("--- VA mode ---")
for a in ADDRS:
    va = a | 0xFFFF000000000000
    pa = va2pa(va)
    if pa is None:
        print("VA %s: unmapped" % hex(va))
        continue
    b = phys_read(pa, 48)
    print("VA %s -> pa %s: %s" % (hex(va), hex(pa), b.hex() if b else "?"))
