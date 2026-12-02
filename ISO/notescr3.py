"""打印 dump ELF note 全部内容，找 CR3 字段（一次性）。

用法: python3 notescr3.py <dump.elf>
"""
import struct, sys, mmap

DUMP = sys.argv[1]
f = open(DUMP, "rb")
mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
e_phoff = struct.unpack_from("<Q", mm, 32)[0]
e_phentsize, e_phnum = struct.unpack_from("<HH", mm, 54)
notes = None
for i in range(e_phnum):
    o = e_phoff + i * e_phentsize
    p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz = \
        struct.unpack_from("<IIQQQQQ", mm, o)
    if p_type == 4:
        notes = (p_offset, p_filesz)

off, sz = notes
blob = mm[off:off + sz]
p = 0
idx = 0
while p + 12 <= len(blob):
    namesz, descsz, ntype = struct.unpack_from("<III", blob, p)
    p += 12
    name = blob[p:p + namesz].rstrip(b"\0")
    p += (namesz + 3) & ~3
    desc = blob[p:p + descsz]
    p += (descsz + 3) & ~3
    print("note[%d] name=%r type=%d size=%d" % (idx, name, ntype, descsz))
    if name == b"QEMU":
        # 8B 对齐打印全部 qword
        for i in range(0, len(desc) - 7, 8):
            v = struct.unpack_from("<Q", desc, i)[0]
            print("  +%03d: %016x" % (i, v))
    idx += 1
