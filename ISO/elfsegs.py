"""列出 dump ELF 的 PT_LOAD 段（paddr/size），检查指定 phys 是否被覆盖。

用法: python3 elfsegs.py <dump.elf> [phys...]
"""
import struct, sys, mmap

DUMP = sys.argv[1]
CHK = [int(a, 0) for a in sys.argv[2:]]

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
        segs.append((p_paddr, p_filesz, p_memsz, p_offset))
        print("LOAD paddr=%016x filesz=%x memsz=%x off=%x" %
              (p_paddr, p_filesz, p_memsz, p_offset))
print("total loads:", len(segs))

for a in CHK:
    hit = [s for s in segs if s[0] <= a < s[0] + s[1]]
    if hit:
        p, fs, ms, off = hit[0]
        b = mm[off + (a - p): off + (a - p) + 32]
        print("%s covered by %016x, first32=%s" % (hex(a), p, b.hex()))
    else:
        print("%s NOT covered (memsz check: %s)" %
              (hex(a),
               any(s[0] <= a < s[0] + s[2] for s in segs)))
