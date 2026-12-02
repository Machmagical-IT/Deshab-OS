"""扫描 dump 中 STATUS_PENDING(0x103) 的挂起 IRP，解析其 DeviceObject→驱动名。

用法: python3 scan_pending.py <dump.elf> <ntoskrnl.exe> [cr3]
_IRP: Type@0(u8=6), Size@1(u8=0xd0), IoStatus.Status@48(u32), UserEvent@80,
  Overlay.DeviceObject@88
_DEVICE_OBJECT: Type@0(u16=3), DriverObject@8
_DRIVER_OBJECT: DriverName UNICODE_STRING@56
"""
import struct, sys, mmap, bisect

DUMP = sys.argv[1]
CR3 = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x1AE000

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


def vu64(va):
    b = va_read(va, 8)
    return struct.unpack("<Q", b)[0] if len(b) == 8 else None


def ustr(va, ln):
    b = va_read(va, ln)
    return b.decode("utf-16-le", "replace") if b else "?"


def drv_name(dobj):
    drv = vu64(dobj + 8)
    if not drv:
        return "?"
    ln = struct.unpack("<H", va_read(drv + 56, 2) or b"\0\0")[0]
    buf = vu64(drv + 56 + 8)
    return ustr(buf, ln) if buf and ln else "?"


# 结构扫描: Type=6, Size=0xd0, Status=0x103 @+48
found = 0
for phys, sz, off in segs:
    i = 0
    while True:
        i = mm.find(b"\x06\xd0", off + i, off + sz)
        if i == -1 or i >= off + sz:
            break
        rel = i - off
        if rel + 96 <= sz:
            st = struct.unpack_from("<I", mm, i + 48)[0]
            if st == 0x103:
                dobj = struct.unpack_from("<Q", mm, i + 88)[0]
                uev = struct.unpack_from("<Q", mm, i + 80)[0]
                irp_va_guess = None
                print("PENDING IRP phys=%s Size=%d DeviceObj=%s UserEvent=%s"
                      % (hex(phys + rel), mm[i + 1], hex(dobj), hex(uev)))
                if 0xFFFF000000000000 <= dobj < 0xFFFFFFFFFFFFF000:
                    print("   driver: %s (dobj=%s)" % (drv_name(dobj), hex(dobj)))
                found += 1
                if found >= 40:
                    print("...(cap 40)")
                    sys.exit(0)
        i += 1
print("total pending:", found)
