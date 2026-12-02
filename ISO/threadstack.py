"""回溯指定线程的内核栈并解析其等待对象（dispatcher header）。

用法: python3 threadstack.py <dump.elf> <ntoskrnl.exe> [cr3] [tid=8]
偏移取自 ntkrnlmp.pdb:
  ETHREAD: Tcb@0, Cid@1288, ThreadListEntry@1400
  KTHREAD: InitialStack@40, StackBase@56, WaitStatus@200, WaitBlockList@208,
           WaitBlock@320, State@388, WaitReason@643, WaitBlockCount@587
  KWAIT_BLOCK(48B): WaitListEntry@0, WaitType@16, WaitKey@18, Thread@24,
                    Object@32
  DISPATCHER_HEADER: Type@0(u8), SignalState@16(long)
"""
import struct, sys, bisect, mmap, os

DUMP = sys.argv[1]
KRNL = sys.argv[2]
CR3 = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x1ae000
TID = int(sys.argv[4], 0) if len(sys.argv) > 4 else 8

EPROC_LINKS, EPROC_TLHEAD = 472, 880
ETHREAD_TLIST, ETHREAD_CID = 1400, 1288
KT_INITSTACK, KT_STACKLIMIT, KT_STACKBASE = 40, 48, 56
KT_WAITSTATUS, KT_WBLIST, KT_WBLOCK = 200, 208, 320
KT_STATE, KT_WBLOCKCNT, KT_WAITREASON = 388, 587, 643
WB_OBJECT = 32
PS_ACTIVE_PROCESS_HEAD_RVA = 0x00F054D0

DISP_TYPE = {0: "Event Notification", 1: "Event Synchronization", 2: "Timer",
             3: "Semaphore", 4: "Thread", 5: "GateMutant", 6: "GateSemaphore",
             7: "GateTimer", 8: "Spare2", 9: "IoCompletion", 10: "IoInfo",
             11: "Spare3", 12: "Spare4", 13: "Spare5", 14: "Spare6",
             15: "Spare7", 16: "Spare8", 17: "Spare9", 18: "Symbol",
             19: "Spare10", 20: "Spare11", 21: "Spare12", 22: "Spare13",
             23: "Spare14", 24: "Spare15", 25: "Spare16", 26: "Spare17",
             27: "Spare18", 28: "Spare19", 29: "Spare20", 30: "Spare21",
             31: "Spare22", 32: "Spare23", 33: "Spare24", 34: "Spare25",
             35: "Spare26", 36: "Spare27", 37: "Spare28", 38: "Spare29",
             39: "Spare30", 40: "Spare31", 41: "Spare32", 42: "Spare33",
             43: "Spare34", 44: "Spare35", 45: "Spare36", 46: "Spare37",
             47: "Spare38", 48: "Spare39", 49: "Spare40", 50: "Spare41",
             51: "Spare42", 52: "Spare43", 53: "Spare44", 54: "Spare45",
             55: "Spare46", 56: "Spare47", 57: "Spare48", 58: "Spare49",
             59: "Spare50", 60: "Spare51", 61: "Spare52", 62: "Spare53",
             63: "Spare54", 64: "Apc", 65: "Dpc", 66: "Mutant",
             67: "Process", 68: "Queue", 69: "Spare55", 70: "Spare56",
             71: "Spare57", 72: "Thread", 73: "Spare58", 74: "Spare59",
             75: "Spare60", 76: "Spare61", 77: "Spare62", 78: "Spare63",
             79: "Spare64", 80: "Spare65", 81: "Spare66", 82: "Spare67",
             83: "Spare68", 84: "Spare69", 85: "Spare70", 86: "Spare71",
             87: "Spare72", 88: "Spare73", 89: "Spare74", 90: "Spare75",
             91: "Spare76", 92: "Spare77", 93: "Spare78", 94: "Spare79",
             95: "Spare80", 96: "Spare81", 97: "Spare82", 98: "Spare83",
             99: "Spare84", 100: "Spare85", 101: "Spare86", 102: "Spare87",
             103: "Spare88", 104: "Spare89", 105: "Spare90", 106: "Spare91",
             107: "Spare92", 108: "Spare93", 109: "Spare94", 110: "Spare95",
             111: "Spare96", 112: "Spare97", 113: "Spare98", 114: "Spare99",
             115: "Spare100", 116: "Spare101", 117: "Spare102",
             118: "Spare103", 119: "Spare104", 120: "Spare105",
             121: "Spare106", 122: "Spare107", 123: "Spare108",
             124: "Spare109", 125: "Spare110", 126: "Spare111",
             127: "Spare112", 128: "Event"}
# 上表只对 0/1/2/3/4/66/68/72/128 有信心，其余按名字打印数字兜底

f = open(DUMP, "rb")
mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
assert mm[:4] == b"\x7fELF"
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


def vu8(va):
    b = va_read(va, 1)
    return b[0] if b else None


def vi32(va):
    b = va_read(va, 4)
    return struct.unpack("<i", b)[0] if len(b) == 4 else None


# 内核基址（同 threadwalk：note RIP 向下找 MZ）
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
for guess in ([rip0 & ~0x1FFFFF] if rip0 else []) + [0xFFFFF800E0000000]:
    cand = guess
    for _ in range(16):
        hdr = va_read(cand, 0x40)
        if hdr[:2] == b"MZ":
            lf = struct.unpack_from("<I", hdr, 0x3C)[0]
            if va_read(cand + lf, 4) == b"PE\0\0":
                base = cand
                break
        cand -= 0x200000
    if base:
        break
print("kernel base:", hex(base) if base else None)
if not base:
    sys.exit(1)

sym_rvas, sym_names = [], []
sympath = os.path.join(os.path.dirname(os.path.abspath(KRNL)), "ntoskrnl.sym")
for line in open(sympath):
    parts = line.split(None, 1)
    if len(parts) == 2:
        sym_rvas.append(int(parts[0], 16))
        sym_names.append(parts[1].strip())


def symbol(rva):
    j = bisect.bisect_right(sym_rvas, rva) - 1
    if j < 0:
        return "?@%x" % rva
    d = rva - sym_rvas[j]
    return sym_names[j] if d == 0 else \
        ("%s+0x%x" % (sym_names[j], d) if d < 0x20000 else "?@%x" % rva)


def ks(v):
    if base and base <= v < base + 0x4000000:
        return symbol(v - base)
    return None  # 驱动范围或非代码，交给调用方兜底


def sane(va):
    return va and 0xFFFF000000000000 <= va < 0xFFFFFFFFFFFFF000


# 找目标线程
head = base + PS_ACTIVE_PROCESS_HEAD_RVA
cur = vu64(head)
target = None
while sane(cur) and cur != head:
    ep = cur - EPROC_LINKS
    th_head = ep + EPROC_TLHEAD
    tf = vu64(th_head)
    while sane(tf) and tf != th_head:
        tr = tf - ETHREAD_TLIST
        tid = vu64(tr + ETHREAD_CID + 8)
        if tid == TID:
            target = tr
            break
        tf = vu64(tf)
    if target:
        break
    cur = vu64(cur)
if not target:
    print("tid %d not found" % TID)
    sys.exit(1)
tr = target
print("ETHREAD=%s" % hex(tr))

st = vu8(tr + KT_STATE)
wr = vu8(tr + KT_WAITREASON)
ws = vu64(tr + KT_WAITSTATUS)
wbc = vu8(tr + KT_WBLOCKCNT)
wbl = vu64(tr + KT_WBLIST)
print("State=%d WaitReason=%d WaitStatus=%s WaitBlockCount=%d WaitBlockList=%s"
      % (st, wr, hex(ws) if ws is not None else None, wbc, hex(wbl) if wbl else None))

# 内嵌 WaitBlock[0..3]（48B 步长）
for i in range(4):
    wb = tr + KT_WBLOCK + i * 48
    wt = vu8(wb + 16)
    bs = vu8(wb + 17)
    key = struct.unpack("<H", va_read(wb + 18, 2))[0] if len(va_read(wb + 18, 2)) == 2 else None
    obj = vu64(wb + 32)
    if obj is None:
        break
    hdr = ""
    if sane(obj):
        t = vu8(obj)
        sig = vi32(obj + 4)
        hdr = " -> obj type=%s(%d) signal=%s" % (DISP_TYPE.get(t, "?"), t, sig)
    print("  WaitBlock[%d] @%s type=%d state=%d key=%s obj=%s%s"
          % (i, hex(wb), wt, bs, key, hex(obj) if obj else None, hdr))

# WaitBlockList 链上的额外 wait block
seen = set()
n = 0
wb = wbl
while sane(wb) and wb not in seen and n < 8:
    seen.add(wb)
    wt = vu8(wb + 16)
    obj = vu64(wb + 32)
    hdr = ""
    if sane(obj):
        t = vu8(obj)
        sig = vi32(obj + 4)
        hdr = " -> obj type=%s(%d) signal=%s" % (DISP_TYPE.get(t, "?"), t, sig)
    print("  WbList[%d] @%s type=%d obj=%s%s" % (n, hex(wb), wt,
                                                 hex(obj) if obj else None, hdr))
    wb = vu64(wb)  # WaitListEntry@0
    n += 1

# 栈回溯：KTHREAD 栈区间 = [StackLimit, StackBase]
stkbase = vu64(tr + KT_STACKBASE)
stklimit = vu64(tr + KT_STACKLIMIT)
initstk = vu64(tr + KT_INITSTACK)
print("InitialStack=%s StackLimit=%s StackBase=%s" % (
    hex(initstk) if initstk else None, hex(stklimit) if stklimit else None,
    hex(stkbase) if stkbase else None))
if sane(stklimit) and sane(stkbase) and stkbase > stklimit:
    blob = va_read(stklimit, stkbase - stklimit)
    print("stack bytes read: %d" % len(blob))
    hits = []
    for i in range(0, len(blob) - 7, 8):
        v = struct.unpack_from("<Q", blob, i)[0]
        s = ks(v)
        if s:
            hits.append((stklimit + i, v, s, "K"))
        elif sane(v) and not (base <= v < base + 0x4000000) and (v >> 56) >= 0xF8:
            # 疑似驱动/池地址（非 ntoskrnl 映像范围）
            hits.append((stklimit + i, v, "", "D"))
    print("stack frames (%d):" % len(hits))
    for a, v, s, k in hits:
        print("  %s: %016x %s%s" % (hex(a), v, s, "" if k == "K" else " [drv?]"))
