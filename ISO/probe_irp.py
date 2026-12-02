"""一次性探针：解析挂起 IRP → DeviceObject → DriverObject → 驱动名。

用法: python3 probe_irp.py <dump.elf> x <cr3> <irp_va_hex>
_IRP(sizeof208): Type@0(u8=6), IoStatus@48(Status i32), UserEvent@80,
  Overlay@88 (DeviceObject@+0, OriginalFileObject@+8)
_DEVICE_OBJECT: Type@0(u16=3), DriverObject@8
_DRIVER_OBJECT: DriverName UNICODE_STRING@56 (Len@0, Buf@8)
"""
import struct, sys, mmap

DUMP = sys.argv[1]
CR3 = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x1ae000
CANDS = [int(a, 16) for a in sys.argv[4:]]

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


def u64(va):
    b = va_read(va, 8)
    return struct.unpack("<Q", b)[0] if len(b) == 8 else None


def u32(va):
    b = va_read(va, 4)
    return struct.unpack("<I", b)[0] if len(b) == 4 else None


def u16(va):
    b = va_read(va, 2)
    return struct.unpack("<H", b)[0] if len(b) == 2 else None


def ustr(va, ln):
    b = va_read(va, ln)
    return b.decode("utf-16-le", "replace") if b else "?"


def driver_name(dobj):
    drv = u64(dobj + 8)
    if not drv:
        return None, None
    ln = u16(drv + 56) or 0
    buf = u64(drv + 56 + 8)
    return drv, (ustr(buf, ln) if buf and ln else "?")


for va in CANDS:
    print("=== candidate %s ===" % hex(va))
    typ = u16(va)
    print("u16@0=%s u8@0=%s" % (typ, va_read(va, 1).hex() if va_read(va, 1) else "?"))
    # IRP 解读
    st = u32(va + 48)
    uev = u64(va + 80)
    dev0 = u64(va + 88)
    fob = u64(va + 88 + 8)
    print("as IRP: IoStatus.Status=%s (0x103=Pending) UserEvent=%s DevObj=%s FileObj=%s"
          % (hex(st) if st is not None else None, hex(uev) if uev else None,
             hex(dev0) if dev0 else None, hex(fob) if fob else None))
    # DeviceObject 解读（IRP+88 或候选本身是 device）
    for dobj in (dev0, va):
        if not dobj:
            continue
        dt = u16(dobj)
        drv, nm = driver_name(dobj)
        if dt in (2, 3, 4) and drv:
            print("as DeviceObject @%s: Type=%d DriverObject=%s name=%r"
                  % (hex(dobj), dt, hex(drv), nm))
            break
