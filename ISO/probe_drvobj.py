"""读 volmgr DriverObject 的 MajorFunction 表（一次性）。

用法: python3 probe_drvobj.py <dump.elf> x <cr3> <drvobj_va>
_DRIVER_OBJECT: MajorFunction@224 (112+16=228? 实际 224+0x38+0x10=...) —— 按 PDB:
  Type@0 Size@2 pad@4 DeviceObject@8 Flags@16 DriverStart@24 DriverSize@32
  DriverSection@40 DriverExtension@48 DriverName@56(16B) DriverInit@72
  DriverStartIo@80 DriverUnload@88 MajorFunction@96? —— 用两种布局都打印。
"""
import struct, sys, mmap

DUMP = sys.argv[1]
CR3 = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x1ae000
DRV = int(sys.argv[4], 16)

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


def vu64(va):
    pa = va2pa(va)
    if pa is None:
        return None
    b = phys_read(pa, 8)
    return struct.unpack("<Q", b)[0] if len(b) == 8 else None


# MajorFunction 起点探测：从 +96 到 +256 找一段连续函数指针（在 volmgr 映像范围）
print("DriverObject=%s" % hex(DRV))
for off in range(96, 260, 8):
    v = vu64(DRV + off)
    if v:
        print("  +%d: %s" % (off, hex(v)))
