"""直读 PDB(MSF7) PublicsStream，生成 RVA→符号名映射。

llvm-pdbutil-19/21 的 dump 不打印 S_PUB32 的 segment:offset，这里自己解析：
  MSF7 superblock → directory → stream 4 → 扫描 S_PUB32(0x110E) 记录
  segment 号 = PE section 序号（1-based），RVA = section.VA + offset。

用法: pdb2sym.py <pdb> <pe> <out.sym>
输出: 每行 "<RVA小写hex> <name>"，按 RVA 升序（供 walk.py 二分）。
"""
import struct, sys


def msf_streams(data):
    assert data[:32].startswith(b"Microsoft C/C++ MSF 7.00"), "not MSF7"
    block = struct.unpack_from("<I", data, 32)[0]
    ndir = struct.unpack_from("<I", data, 44)[0]
    bmap = struct.unpack_from("<I", data, 52)[0]
    n = (ndir + block - 1) // block
    dirblocks = struct.unpack_from("<%dI" % (block // 4), data, bmap * block)
    dirdata = b"".join(data[b * block:(b + 1) * block]
                       for b in dirblocks[:n])[:ndir]
    nstream = struct.unpack_from("<I", dirdata, 0)[0]
    sizes = struct.unpack_from("<%dI" % nstream, dirdata, 4)
    pos = 4 + 4 * nstream
    out = []
    for sz in sizes:
        if sz in (0, 0xFFFFFFFF):
            out.append(b"")
            continue
        nb = (sz + block - 1) // block
        blks = struct.unpack_from("<%dI" % nb, dirdata, pos)
        pos += 4 * nb
        out.append(b"".join(data[b * block:(b + 1) * block]
                            for b in blks)[:sz])
    return out


def pe_sections(path):
    d = open(path, "rb").read(0x1000)
    e = struct.unpack_from("<I", d, 0x3C)[0]
    _, nsec, _, _, _, optsz, _ = struct.unpack_from("<HHIIIHH", d, e + 4)
    base = e + 4 + 20 + optsz
    secs = []
    for i in range(nsec):
        va = struct.unpack_from("<I", d, base + i * 40 + 12)[0]
        secs.append(va)
    return secs


def main():
    pdb, pe, out = sys.argv[1], sys.argv[2], sys.argv[3]
    data = open(pdb, "rb").read()
    streams = msf_streams(data)
    if len(sys.argv) > 4 and sys.argv[4] == "-v":
        print("streams:", [(i, len(s)) for i, s in enumerate(streams) if s])
    # publics 可能不在 stream4（各工具链索引有出入），按内容找：命中最多的流
    best, besthits = b"", -1
    besti = -1
    for idx, s in enumerate(streams):
        if len(s) < 1024:
            continue
        c = s.count(b"\x0e\x11")
        if c > besthits:
            best, besthits, besti = s, c, idx
    print("candidate stream:", besti, "kind-pattern count:", besthits)
    pub = best
    print("publics stream bytes:", len(pub))
    secs = pe_sections(pe)
    print("pe sections:", len(secs))
    syms = []
    i = 0
    hits = 0
    dbg = 3
    while True:
        p = pub.find(b"\x0e\x11", i)  # S_PUB32 kind (LE 0x110E)
        if p < 2:
            break
        i = p + 2
        # 布局: [u16 length][u16 kind][u32 flags][u32 off][u16 seg][name\0][pad4]
        # length = 整条记录(含自身2B) 4 对齐后的字节数 - 2 = align4(11+namelen)+2
        length = struct.unpack_from("<H", pub, p - 2)[0]
        flags = struct.unpack_from("<I", pub, p + 2)[0]
        off = struct.unpack_from("<I", pub, p + 6)[0]
        seg = struct.unpack_from("<H", pub, p + 10)[0]
        z = pub.find(b"\x00", p + 12)
        namelen = (z - (p + 12)) if 0 <= z < p + 256 else -1
        if dbg > 0:
            dbg -= 1
            print("dbg p=%d len=%d flags=0x%x off=0x%x seg=%d namelen=%d name=%r"
                  % (p, length, flags, off, seg, namelen,
                     pub[p + 12:p + 12 + max(namelen, 0)][:40]))
        if flags > 0xF or seg == 0 or seg > len(secs) or off > 0x04000000:
            continue
        if namelen < 1 or namelen > 240:
            continue
        if length != (((11 + namelen) + 3) & ~3) + 2:
            continue
        name = pub[p + 12:p + 12 + namelen].decode("latin1")
        if not all(32 <= ord(c) < 127 for c in name):
            continue
        hits += 1
        rva = secs[seg - 1] + off
        if rva < 0x10000000:
            syms.append((rva, name))
    print("records accepted:", hits)
    syms.sort()
    with open(out, "w") as f:
        for rva, name in syms:
            f.write("%08x %s\n" % (rva, name))
    print("wrote", out, len(syms))


main()
