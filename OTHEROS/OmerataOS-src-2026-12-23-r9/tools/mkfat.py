#!/usr/bin/env python3
"""Create a 16 MiB FAT16 EFI System Partition containing BOOTX64.EFI."""
import struct, sys, os, math

TOTAL = 32768          # 512-byte sectors
SPC = 4                # 2 KiB clusters
RESERVED = 1
NFATS = 2
ROOT_ENTRIES = 512
ROOT_SEC = ROOT_ENTRIES * 32 // 512
HIDDEN = 98304
VOLID = 0x4F4D4552

# iterate FAT size
fatsz = 1
while True:
    data_sec = TOTAL - RESERVED - NFATS * fatsz - ROOT_SEC
    clusters = data_sec // SPC
    need = ((clusters + 2) * 2 + 511) // 512
    if need == fatsz:
        break
    fatsz = need

DATA_START = (RESERVED + NFATS * fatsz + ROOT_SEC) * 512
CLUSTER_BYTES = SPC * 512

def entry(name, attr, cluster, size=0, is_dir=False):
    raw = name.encode('ascii')
    assert len(raw) == 11, raw
    t = 0
    d = ((2026 - 1980) << 9) | (11 << 5) | 29
    return (raw + struct.pack('<BBBHHHHHHHI', attr, 0, 0, t, d, d,
                              cluster >> 16, t, d, cluster & 0xFFFF, size))

root = bytearray(ROOT_SEC * 512)
def put_root(idx, ent):
    root[idx*32:(idx+1)*32] = ent

put_root(0, entry('OMERATA    ', 0x08, 0))
put_root(1, entry('EFI        ', 0x10, 2, is_dir=True))

efi = bytearray(CLUSTER_BYTES)
efi[0:32] = entry('.          ', 0x10, 2, is_dir=True)
efi[32:64] = entry('..         ', 0x10, 0, is_dir=True)
efi[64:96] = entry('BOOT       ', 0x10, 3, is_dir=True)

boot = bytearray(CLUSTER_BYTES)
boot[0:32] = entry('.          ', 0x10, 3, is_dir=True)
boot[32:64] = entry('..         ', 0x10, 2, is_dir=True)
efi_file = open(sys.argv[1], 'rb').read()
efi_file = efi_file + b'\0' * ((-len(efi_file)) % CLUSTER_BYTES)
nclusters = len(efi_file) // CLUSTER_BYTES
start_cluster = 4
boot[64:96] = entry('BOOTX64 EFI', 0x20, start_cluster, len(open(sys.argv[1], 'rb').read()))

# FAT
fat = bytearray(fatsz * 512)
def setfat(c, v):
    struct.pack_into('<H', fat, c * 2, v)
setfat(0, 0xFFF8)
setfat(1, 0xFFFF)
setfat(2, 0xFFFF)
setfat(3, 0xFFFF)
for i in range(nclusters):
    c = start_cluster + i
    setfat(c, 0xFFFF if i == nclusters - 1 else c + 1)

vbr = bytearray(512)
vbr[0:3] = b'\xEB\x3C\x90'
vbr[3:11] = b'OMERATA '
struct.pack_into('<HBHBHHBHHHII', vbr, 11,
                 512, SPC, RESERVED, NFATS, ROOT_ENTRIES, TOTAL, 0xF8,
                 fatsz, 63, 16, HIDDEN, 0)
struct.pack_into('<BBBI11s8s', vbr, 36, 0x80, 0, 0x29, VOLID, b'OMERATA    ', b'FAT16   ')
vbr[510:512] = b'\x55\xAA'

out = bytearray(TOTAL * 512)
out[0:512] = vbr
for n in range(NFATS):
    off = (RESERVED + n * fatsz) * 512
    out[off:off + len(fat)] = fat
out[(RESERVED + NFATS * fatsz) * 512:(RESERVED + NFATS * fatsz) * 512 + len(root)] = root

def cluster_off(c):
    return DATA_START + (c - 2) * CLUSTER_BYTES

out[cluster_off(2):cluster_off(2) + len(efi)] = efi
out[cluster_off(3):cluster_off(3) + len(boot)] = boot
for i in range(nclusters):
    off = cluster_off(start_cluster + i)
    out[off:off + CLUSTER_BYTES] = efi_file[i*CLUSTER_BYTES:(i+1)*CLUSTER_BYTES]

open(sys.argv[2], 'wb').write(out)
print('ESP %s: %d bytes, %d clusters, fat %d sectors, file %d clusters' %
      (sys.argv[2], len(out), clusters, fatsz, nclusters))
