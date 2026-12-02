"""遍历 guest RAM 转储里的 Windows 进程/线程表，打印状态与等待源。

用法: python3 threadwalk.py <dump.elf> <ntoskrnl.exe> [cr3]
偏移全部取自 ntkrnlmp.pdb（llvm-pdbutil dump -types，Win11 26xxx）:
  EPROCESS: Pcb@0, UniqueProcessId@464, ActiveProcessLinks@472,
            ImageFileName@824, ThreadListHead@880
  ETHREAD:  Tcb(KTHREAD)@0, StartAddress@1248, Cid@1288,
            Win32StartAddress@1376, ThreadListEntry@1400
  KTHREAD:  State@388, WaitReason@643, Process@544, WaitBlock@320
  数据符号: PsActiveProcessHead RVA=0x00f054d0（ntoskrnl.sym）
"""
import struct, sys, bisect, mmap, os

DUMP = sys.argv[1]
KRNL = sys.argv[2]
CR3 = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x1ae000

# 结构偏移（pdb types dump）
EPROC_PID, EPROC_LINKS, EPROC_IMG, EPROC_TLHEAD = 464, 472, 824, 880
ETHREAD_TLIST, ETHREAD_CID = 1400, 1288
ETHREAD_START, ETHREAD_W32START = 1248, 1376
KTHREAD_STATE, KTHREAD_WAITREASON = 388, 643
PS_ACTIVE_PROCESS_HEAD_RVA = 0x00F054D0

STATE = {0: "Initialized", 1: "Ready", 2: "Running", 3: "Standby",
         4: "Terminated", 5: "Waiting", 6: "Transition", 7: "DeferredReady",
         8: "GateWait", 9: "WaitProcSwap"}
REASON = {0: "Executive", 1: "FreePage", 2: "PageIn", 3: "PoolAlloc",
          4: "DelayExec", 5: "Suspended", 6: "UserRequest", 7: "WrExecutive",
          8: "WrFreePage", 9: "WrPageIn", 10: "WrPoolAlloc",
          11: "WrDelayExec", 12: "WrSuspended", 13: "WrUserRequest",
          14: "WrEventPair", 15: "WrQueue", 16: "WrLpcReceive",
          17: "WrLpcReply", 18: "WrVirtualMemory", 19: "WrPageOut",
          20: "WrRendezvous", 21: "WrKeyedEvent", 22: "WrTerminated",
          23: "WrProcessInSwap", 24: "WrCpuRateCtrl", 25: "WrCalloutStack",
          26: "WrKernel", 27: "WrResource", 28: "WrPushLock",
          29: "WrMutex", 30: "WrQuantumEnd", 31: "WrDispatchInt"}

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


def read_u8(pa):
    b = phys_read(pa, 1)
    return b[0] if b else None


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


def vstr(va, n):
    b = va_read(va, n)
    return b.split(b"\0")[0].decode("latin1", "replace")


# ---- 内核基址：note 里第一个落在内核范围的 RIP 向下 2MB 对齐找 MZ ----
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
if rip0:
    cand = rip0 & ~0x1FFFFF
    for _ in range(16):
        hdr = va_read(cand, 0x40)
        if hdr[:2] == b"MZ":
            lf = struct.unpack_from("<I", hdr, 0x3C)[0]
            if va_read(cand + lf, 4) == b"PE\0\0":
                base = cand
                break
        cand -= 0x200000
if not base:
    # 兜底：rip0 高 24 位清零再试（probe 观察 RIP=fffff800e1c9a87f）
    for guess in ([rip0 & ~0xFFFFFF] if rip0 else []) + [0xFFFFF800E0000000]:
        cand = guess
        for _ in range(8):
            hdr = va_read(cand, 0x40)
            if hdr[:2] == b"MZ":
                lf = struct.unpack_from("<I", hdr, 0x3C)[0]
                if va_read(cand + lf, 4) == b"PE\0\0":
                    base = cand
                    break
            cand -= 0x200000
print("kernel base: %s (rip0=%s)" % (hex(base) if base else None,
                                     hex(rip0) if rip0 else None))
if not base:
    sys.exit(1)

# ---- 符号表 ----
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
        ("%s+0x%x" % (sym_names[j], d) if d < 0x10000 else "?@%x" % rva)


def sane(va):
    return va and 0xFFFF000000000000 <= va < 0xFFFFFFFFFFFFF000


# ---- 进程/线程遍历 ----
head = base + PS_ACTIVE_PROCESS_HEAD_RVA
flink = vu64(head)
print("PsActiveProcessHead @ %s flink=%s" % (hex(head), hex(flink) if flink else None))
nproc = 0
seen = set()
cur = flink
while sane(cur) and cur != head and nproc < 512:
    if cur in seen:
        print("!! link loop at %s" % hex(cur))
        break
    seen.add(cur)
    ep = cur - EPROC_LINKS
    pid = vu64(ep + EPROC_PID)
    img = vstr(ep + EPROC_IMG, 16)
    print("\n[%d] EPROCESS=%s pid=%s img=%r" % (nproc, hex(ep),
                                                hex(pid) if pid else pid, img))
    # 线程链（EPROCESS.ThreadListHead@880）
    th_head = ep + EPROC_TLHEAD
    tf = vu64(th_head)
    ntr = 0
    s2 = set()
    while sane(tf) and tf != th_head and ntr < 256:
        if tf in s2:
            print("  !! thread link loop")
            break
        s2.add(tf)
        tr = tf - ETHREAD_TLIST
        tid = vu64(tr + ETHREAD_CID + 8)
        st = vu8(tr + KTHREAD_STATE)
        wr = vu8(tr + KTHREAD_WAITREASON)
        start = vu64(tr + ETHREAD_START)
        w32 = vu64(tr + ETHREAD_W32START)
        print("  ETHREAD=%s tid=%s state=%s(%s) reason=%s(%s) start=%s w32=%s" % (
            hex(tr), hex(tid) if tid else tid, st, STATE.get(st, "?"),
            wr, REASON.get(wr, "?"),
            symbol(start - base) if start and base <= start < base + 0x1000000 else hex(start) if start else None,
            symbol(w32 - base) if w32 and base <= w32 < base + 0x1000000 else hex(w32) if w32 else None))
        tf = vu64(tf)
        ntr += 1
    cur = vu64(cur)
    nproc += 1
print("\ntotal processes: %d" % nproc)
