"""把 guest RAM 转储里的 ntoskrnl 栈帧映射成符号（.pdata 函数起始 + 导出表）。

用法: python3 walk.py <dump.elf> <ntoskrnl.exe> [cr3]
依赖: dump 由 QEMU dump-guest-memory 生成（ELF PT_LOAD，note QEMU 中含各
vCPU 的 RIP/RSP/CR3）。CR3 缺省取 note 里第一个 CPU 的（QEMU 记录的是
vCPU 的 CR3? 不——note 不含 CR3，缺省 0x1ae000 是 OVMF 常用值，可用第 4
参覆盖）。
"""
import struct, sys, bisect, mmap

DUMP = sys.argv[1]
KRNL = sys.argv[2]
CR3 = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x1ae000

f = open(DUMP, "rb")
mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
assert mm[:4] == b"\x7fELF"
e_phoff = struct.unpack_from("<Q", mm, 32)[0]
e_phentsize, e_phnum = struct.unpack_from("<HH", mm, 54)
segs = []
notes = None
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


def get_cpus():
    off, sz = notes
    blob = mm[off:off + sz]
    p = 0
    cpus = []
    while p + 12 <= len(blob):
        namesz, descsz, ntype = struct.unpack_from("<III", blob, p)
        p += 12
        name = blob[p:p + namesz].rstrip(b"\0")
        p += (namesz + 3) & ~3
        desc = blob[p:p + descsz]
        p += (descsz + 3) & ~3
        print("  note name=%r type=%d size=%d" % (name, ntype, descsz))
        if name == b"QEMU" and len(desc) >= 160:
            vals = struct.unpack_from("<20Q", desc, 0)
            # 字段序: size, rev, rax..rbp, rsp, r8..r15, rip, rflags
            cpus.append({"rip": vals[18], "rsp": vals[9]})
        elif name == b"CORE" and ntype == 1 and len(desc) >= 272:
            # elf_prstatus: pr_reg @112（x86_64 gregset），rip=reg[16], rsp=reg[19]
            rip, rsp = struct.unpack_from("<QQ", desc, 112 + 16 * 8)[0], \
                struct.unpack_from("<Q", desc, 112 + 19 * 8)[0]
            cpus.append({"rip": rip, "rsp": rsp})
    return cpus


cpus = get_cpus()
print("cpus:", cpus)


def find_base(rip):
    cand = rip & ~0x1FFFFF
    for _ in range(16):
        hdr = va_read(cand, 0x40)
        if hdr[:2] == b"MZ":
            lf = struct.unpack_from("<I", hdr, 0x3C)[0]
            if va_read(cand + lf, 4) == b"PE\0\0":
                return cand
        cand -= 0x200000
    return None


base = find_base(cpus[0]["rip"]) if cpus else None
print("kernel base:", hex(base) if base else None)
# QEMU note 的寄存器布局假设不可靠，只保留落在内核映像范围的 CPU
if base:
    cpus = [c for c in cpus if base <= c["rip"] < base + 0x1000000]

d = open(KRNL, "rb").read()
e = struct.unpack_from("<I", d, 0x3C)[0]
coff = e + 4
_, nsec, _, _, _, optsz, _ = struct.unpack_from("<HHIIIHH", d, coff)
opt = coff + 20
plus = struct.unpack_from("<H", d, opt)[0] == 0x20B
dd = opt + (112 if plus else 96)
secs = []
sb = opt + optsz
for i in range(nsec):
    vsz, va, rawsz, rawptr = struct.unpack_from("<IIII", d, sb + i * 40 + 8)
    secs.append((va, vsz, rawptr, rawsz))


def off(rva):
    for va, vsz, rawptr, rawsz in secs:
        if va <= rva < va + max(vsz, rawsz):
            return rawptr + (rva - va)
    return None


exp_rva, _ = struct.unpack_from("<II", d, dd + 0)
o = off(exp_rva)
nfun, nnam = struct.unpack_from("<II", d, o + 20)
afun, anam, aord = struct.unpack_from("<III", d, o + 28)
funcs = [struct.unpack_from("<I", d, off(afun) + i * 4)[0] for i in range(nfun)]
exp = {}
for i in range(nnam):
    nr = struct.unpack_from("<I", d, off(anam) + i * 4)[0]
    oi = struct.unpack_from("<H", d, off(aord) + i * 2)[0]
    no = off(nr)
    nm = d[no:d.index(b"\0", no)].decode("latin1")
    if oi < nfun:
        exp[funcs[oi]] = nm
exp_rvas = sorted(exp)

pd_rva, pd_sz = struct.unpack_from("<II", d, dd + 24)
pdo = off(pd_rva)
rt = []
for i in range(pd_sz // 12):
    b, en, u = struct.unpack_from("<III", d, pdo + i * 12)
    if b:
        rt.append(b)
rt.sort()

# 完整公共符号表（pdb2sym.py 产出，48k 条）优先于 .pdata+导出近似
import os
sym_rvas, sym_names = [], []
sympath = os.path.join(os.path.dirname(os.path.abspath(KRNL)), "ntoskrnl.sym")
if os.path.exists(sympath):
    for line in open(sympath):
        parts = line.split(None, 1)
        if len(parts) == 2:
            sym_rvas.append(int(parts[0], 16))
            sym_names.append(parts[1].strip())
    print("sym map:", len(sym_rvas))


def symbol(rva):
    if sym_rvas:
        j = bisect.bisect_right(sym_rvas, rva) - 1
        if j >= 0:
            dlt = rva - sym_rvas[j]
            if dlt == 0:
                return sym_names[j]
            if dlt < 0x10000:  # 同函数体内（跨函数时 delta 会很大）
                return "%s+0x%x" % (sym_names[j], dlt)
            return "?@%x" % rva
    ex = exp.get(rva)
    if ex:
        return ex
    i = bisect.bisect_right(rt, rva) - 1
    start = rt[i] if i >= 0 else 0
    k = bisect.bisect_right(exp_rvas, start) - 1
    near = exp[exp_rvas[k]] if k >= 0 else "?"
    return "%s+0x%x (func@0x%x)" % (near, rva - start, start)


if not base:
    print("kernel base not found")
    sys.exit(1)
for c in cpus:
    rsp = c["rsp"]
    print("=== CPU rip=%016x rsp=%016x" % (c["rip"], rsp))
    if c["rip"] >= base:
        print("   RIP -> %s" % symbol(c["rip"] - base))
    stack = va_read(rsp, 8 * 80)
    for i in range(0, len(stack), 8):
        v = struct.unpack_from("<Q", stack, i)[0]
        if base <= v < base + 0xE00000:
            print("   +%03x %016x %s" % (i, v, symbol(v - base)))
