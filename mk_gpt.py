import struct, sys, zlib

path = sys.argv[1]
ESP_LBA = 2048
ESP_SECTORS = 534528
OS_LBA = ESP_LBA + ESP_SECTORS
OS_SECTORS = 31453184
TOTAL = OS_LBA + OS_SECTORS + 33
DISK_SIG = 0x3144A9AA

ESP_TYPE = bytes.fromhex("28732ac11ff8d211ba4b00a0c93ec93b")
ESP_GUID = bytes.fromhex("170b53d32e5f8a4c9a1b0f1f6c1e2a70")
OS_TYPE = bytes.fromhex("a2a0d0ebb9e5334487c068b6b72699c7")
OS_GUID = bytes.fromhex("ee1bf05d4e8b3045ae20e06e0848fcf1")
DISK_GUID = bytes.fromhex("55cf0e0fd8a81e43a18c6296ea4d422e")


def entry(ptype, pguid, first, last, name):
    e = bytearray(128)
    e[0:16] = ptype
    e[16:32] = pguid
    struct.pack_into("<QQQ", e, 32, first, last, 0)
    nm = name.encode("utf-16-le")
    e[56:56 + len(nm)] = nm
    return bytes(e)


entries = bytearray(128 * 128)
entries[0:128] = entry(ESP_TYPE, ESP_GUID, ESP_LBA,
                       ESP_LBA + ESP_SECTORS - 1, "DESHABBOOT")
entries[128:256] = entry(OS_TYPE, OS_GUID, OS_LBA,
                         OS_LBA + OS_SECTORS - 1, "DESHABWIN")
ent_crc = zlib.crc32(bytes(entries)) & 0xFFFFFFFF

mbr = bytearray(512)
mbr[0x1BE + 0] = 0
mbr[0x1BE + 1] = 0xFE
mbr[0x1BE + 2] = 0xFF
mbr[0x1BE + 3] = 0xFF
mbr[0x1BE + 4] = 0xEE
mbr[0x1BE + 5] = 0xFE
mbr[0x1BE + 6] = 0xFF
mbr[0x1BE + 7] = 0xFF
struct.pack_into("<II", mbr, 0x1BE + 8, 1, min(TOTAL, 0xFFFFFFFF))
mbr[510] = 0x55
mbr[511] = 0xAA
struct.pack_into("<I", mbr, 0x1B8, DISK_SIG)


def header(my_lba, alt_lba, ent_lba):
    h = bytearray(512)
    h[0:8] = b"EFI PART"
    struct.pack_into("<IIII", h, 8, 0x00010000, 92, 0, 0)
    struct.pack_into("<QQQQ", h, 24, my_lba, alt_lba, 34, TOTAL - 34)
    h[56:72] = DISK_GUID
    struct.pack_into("<QIII", h, 72, ent_lba, 128, 128, ent_crc)
    struct.pack_into("<I", h, 16, zlib.crc32(bytes(h[:92])) & 0xFFFFFFFF)
    return bytes(h)


primary = header(1, TOTAL - 1, 2)
backup = header(TOTAL - 1, 1, TOTAL - 33)

with open(path, "r+b") as f:
    f.seek(0)
    f.write(mbr)
    f.write(primary[:512])
    f.write(bytes(entries))
    f.seek((TOTAL - 33) * 512)
    f.write(bytes(entries))
    f.seek((TOTAL - 1) * 512)
    f.write(backup[:512])
print("gpt ok, total sectors", TOTAL)
