"""Seal a freshly linked x86-64 login ELF using its first PT_LOAD file bytes."""
import hashlib
import struct
import sys
from pathlib import Path


def patch(path):
    data = bytearray(path.read_bytes())
    if data[:6] != b"\x7fELF\x02\x01":
        raise ValueError("expected a little-endian ELF64 image")
    phoff, shoff = struct.unpack_from("<QQ", data, 32)
    phsize, phnum, shsize, shnum, names_idx = struct.unpack_from("<5H", data, 54)
    headers = (struct.unpack_from("<II6Q", data, phoff + i * phsize) for i in range(phnum))
    load = next(h for h in headers if h[0] == 1)
    start, end = load[2], load[2] + load[5]
    sections = [struct.unpack_from("<II4Q", data, shoff + i * shsize) for i in range(shnum)]
    names_off, names_size = sections[names_idx][4:6]
    names = data[names_off:names_off + names_size]
    slot = next(s for s in sections if names[s[0]:].split(b"\0", 1)[0] == b".hashseg")
    dest, size = slot[4:6]
    if not (0 <= start < end <= len(data) and size >= 32 and dest + size <= len(data)
            and (dest >= end or dest + 32 <= start)):
        raise ValueError("invalid PT_LOAD or .hashseg range")
    data[dest:dest + 32] = hashlib.sha256(data[start:end]).digest()
    path.write_bytes(data)


if __name__ == "__main__":
    patch(Path(sys.argv[1]))
