"""打印 PE CodeView RSDS 的 PDB GUID/age 与符号服务器下载 URL。

用法: python3 pdb_guid.py <pe-file>
"""
import struct, sys

d = open(sys.argv[1], "rb").read()
e = struct.unpack_from("<I", d, 0x3C)[0]
coff = e + 4
_, _, _, _, _, optsz, _ = struct.unpack_from("<HHIIIHH", d, coff)
opt = coff + 20
plus = struct.unpack_from("<H", d, opt)[0] == 0x20B
dd = opt + (112 if plus else 96)
rva, sz = struct.unpack_from("<II", d, dd + 6 * 8)  # debug directory
_, nsec, _, _, _, _, _ = struct.unpack_from("<HHIIIHH", d, coff)
secs = []
sb = opt + optsz
for i in range(nsec):
    vsz, va, rawsz, rawptr = struct.unpack_from("<IIII", d, sb + i * 40 + 8)
    secs.append((va, vsz, rawptr, rawsz))


def off(rva_):
    for va, vsz, rawptr, rawsz in secs:
        if va <= rva_ < va + max(vsz, rawsz):
            return rawptr + (rva_ - va)
    return None


o = off(rva)
for i in range(sz // 28):
    # IMAGE_DEBUG_DIRECTORY: Characteristics+0, TimeDateStamp+4, Major+8,
    # Minor+10, Type+12, SizeOfData+16, AddressOfRawData+20, PointerToRawData+24
    _, _, _, _, dtype, _, arva, prow = struct.unpack_from("<IIHHIIII", d, o + i * 28)
    if dtype != 2:  # CODEVIEW
        continue
    p = prow or off(arva)
    if p is None or p + 24 > len(d):
        continue
    if d[p:p + 4] != b"RSDS":
        continue
    g = d[p + 4:p + 20]
    age = struct.unpack_from("<I", d, p + 20)[0]
    name = d[p + 24:d.index(b"\0", p + 24)].decode("latin1")
    guid = g[::-1].hex().upper()  # 全反转（备选）
    guid_le = __import__("uuid").UUID(bytes_le=g).hex.upper()  # 标准 UUID 文本
    print("pdb:", name)
    print("guid_le:", guid_le, "age:", age)
    print("guid_full:", guid, "age:", age)
    print("url_le: https://msdl.microsoft.com/download/symbols/%s/%s%d/%s"
          % (name, guid_le, age, name))
    print("url_full: https://msdl.microsoft.com/download/symbols/%s/%s%d/%s"
          % (name, guid, age, name))
    break
