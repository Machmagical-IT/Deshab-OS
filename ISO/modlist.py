"""遍历 guest dump 的 PsLoadedModuleList，打印已加载内核模块基址表。

用法: python3 modlist.py <dump.elf> <ntoskrnl.exe> [cr3]
LDR_DATA_TABLE_ENTRY(Win10/11): DllBase@0x30, SizeOfImage@0x40,
  FullDllName@0x48, BaseDllName@0x58 (UNICODE_STRING: Len@0, Buf@8)
PsLoadedModuleList RVA=0x00ef4e70
"""
import struct, sys, mmap

DUMP = sys.argv[1]
CR3 = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x1ae000
PS_LOADED_MODULE_LIST_RVA = 0x00EF4E70

f = open(DUMP, "rb")
mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
e_phoff = struct.unpack_from("<Q", mm, 32)[0]
e_phentsize, e_phnum = struct.unpack_from("<HH", mm, 54)
segs, notes = [], None
for i in range(e_phnum):
    o = e_phoff + i * e_phentsize
    p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz = \
        struct.unpack_from("<IIQQQQQ", mm, o)
    if p_type == 1:
        segs.append((p_paddr, p_filesz, p_offset))
    elif p_type == 4:
        notes = (p_offset, p_filesz)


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


def vu64(va):
    b = va_read(va, 8)
    return struct.unpack("<Q", b)[0] if len(b) == 8 else None


# 内核基址（note RIP 向下找 MZ）
off, sz = notes
blob = mm[off:off + sz]
p, rip0 = 0, None
while p + 12 <= len(blob) and rip0 is None:
    namesz, descsz, ntype = struct.unpack_from("<III", blob, p)
    p += 12
    name = blob[p:p + namesz].rstrip(b"\0")
    p += (namesz + 3) & ~3
    desc = blob[p:p + descsz]
    p += (descsz + 3) & ~3
    if name == b"CORE" and ntype == 1 and len(desc) >= 272:
        rip0 = struct.unpack_from("<Q", desc, 112 + 16 * 8)[0]

base = None
cand = (rip0 & ~0x1FFFFF) if rip0 else 0
for _ in range(16):
    hdr = va_read(cand, 0x40)
    if hdr[:2] == b"MZ":
        lf = struct.unpack_from("<I", hdr, 0x3C)[0]
        if va_read(cand + lf, 4) == b"PE\0\0":
            base = cand
            break
    cand -= 0x200000
print("kernel base:", hex(base) if base else None)
if not base:
    sys.exit(1)


def ustr(va, ln):
    b = va_read(va, ln)
    return b.decode("utf-16-le", "replace") if b else "?"


head = base + PS_LOADED_MODULE_LIST_RVA
cur = vu64(head)
mods = []
seen = set()
while cur and cur not in seen and cur != head and 0xFFFF000000000000 <= cur < 0xFFFFFFFFFFFFF000:
    seen.add(cur)
    dllbase = vu64(cur + 0x30)
    size = vu64(cur + 0x40)
    ln = struct.unpack("<H", va_read(cur + 0x58, 2) or b"\0\0")[0]
    buf = vu64(cur + 0x58 + 8)
    nm = ustr(buf, ln) if buf and ln else "?"
    mods.append((dllbase, size, nm))
    cur = vu64(cur)  # InLoadOrderLinks@0

for b, s, n in mods:
    print("%016x %8x %s" % (b, s or 0, n))
print("total:", len(mods))

# 归属查询：命令行第 5 参起为待归属地址
for a in sys.argv[4:]:
    v = int(a, 16)
    hit = [m for m in mods if m[0] <= v < m[0] + (m[1] or 0)]
    if hit:
        b, s, n = hit[0]
        print("%s -> %s+0x%x" % (a, n, v - b))
    else:
        print("%s -> ?" % a)
