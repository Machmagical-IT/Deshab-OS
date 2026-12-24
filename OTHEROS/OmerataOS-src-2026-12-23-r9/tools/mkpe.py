#!/usr/bin/env python3
"""Wrap build/uefi.bin into a PE32+ EFI application (BOOTX64.EFI)."""
import struct, sys, os

src = sys.argv[1] if len(sys.argv) > 1 else 'build/uefi.bin'
dst = sys.argv[2] if len(sys.argv) > 2 else 'build/BOOTX64.EFI'
code = open(src, 'rb').read()

FA = 0x200
SA = 0x1000
BASE = 0x10000000
TEXT_RVA = 0x1000
TEXT_RAW = 0x200
TEXT_SIZE = (len(code) + FA - 1) & ~(FA - 1)
RELOC_RVA = TEXT_RVA + ((len(code) + SA - 1) & ~(SA - 1))
RELOC_RAW = TEXT_RAW + TEXT_SIZE
reloc = struct.pack('<IIHH', TEXT_RVA, 12, 0, 0)  # empty block, page RVA 0x1000
RELOC_SIZE = 0x200
IMG_SIZE = (RELOC_RVA + SA + SA - 1) & ~(SA - 1)

hdr = bytearray(0x200)
# DOS header + stub
hdr[0:2] = b'MZ'
struct.pack_into('<I', hdr, 0x3C, 0x80)
stub = (b'\x0e\x1f\xb4\x09\xcd\x21\xb8\x01\x4c\xcd\x21'
        b'This program cannot be run in DOS mode.\r\r\n$')
hdr[0x40:0x40 + len(stub)] = stub
# PE signature
struct.pack_into('<I', hdr, 0x80, 0x00004550)
coff = 0x84
struct.pack_into('<HHIIIHH', hdr, coff, 0x8664, 2, 0, 0, 0, 240, 0x22)
# 0x22 = EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE | DEBUG_STRIPPED
opt = coff + 20
struct.pack_into('<HBBIIIII', hdr, opt,
                 0x20B, 0, 0,
                 TEXT_SIZE, 0, 0,
                 TEXT_RVA, TEXT_RVA)
struct.pack_into('<QIIHHHHHHIIIIHHQQQQII', hdr, opt + 24,
                 BASE, SA, FA, 0, 0, 0, 0, 0, 0, 0,
                 IMG_SIZE, 0x200, 0, 10, 0,
                 0x400000, 0x1000, 0x400000, 0x1000,
                 0, 16)
# data directories
for i in range(16):
    struct.pack_into('<II', hdr, opt + 112 + i * 8, 0, 0)
struct.pack_into('<II', hdr, opt + 112 + 5 * 8, RELOC_RVA, len(reloc))

# section headers at 0x188
sec = opt + 240
struct.pack_into('<8sIIIIIIHHI', hdr, sec,
                 b'.text', len(code), TEXT_RVA, TEXT_SIZE, TEXT_RAW, 0, 0, 0, 0, 0x60000020)
struct.pack_into('<8sIIIIIIHHI', hdr, sec + 40,
                 b'.reloc', len(reloc), RELOC_RVA, RELOC_SIZE, RELOC_RAW, 0, 0, 0, 0, 0x42000040)

out = bytearray(hdr)
out += code
out += b'\0' * (TEXT_SIZE - len(code))
out += reloc
out += b'\0' * (RELOC_SIZE - len(reloc))
open(dst, 'wb').write(out)
print('PE %s: code=%d text_raw=%d reloc_rva=0x%x image=%d bytes' %
      (dst, len(code), TEXT_SIZE, RELOC_RVA, len(out)))
