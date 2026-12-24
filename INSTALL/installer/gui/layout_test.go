package main

import (
	"bytes"
	"encoding/binary"
	"hash/crc32"
	"math"
	"strings"
	"testing"
)

func testGUIDBytes(s string) []byte {
	raw := strings.ReplaceAll(s, "-", "")
	out := make([]byte, 16)
	for i := range out {
		var v byte
		for j := 0; j < 2; j++ {
			c := raw[i*2+j]
			v <<= 4
			switch {
			case c >= '0' && c <= '9':
				v |= c - '0'
			case c >= 'a' && c <= 'f':
				v |= c - 'a' + 10
			}
		}
		out[i] = v
	}
	// UEFI GUID 的前三个字段以 little-endian 存储。
	for _, r := range [][2]int{{0, 3}, {4, 5}, {6, 7}} {
		for i, j := r[0], r[1]; i < j; i, j = i+1, j-1 {
			out[i], out[j] = out[j], out[i]
		}
	}
	return out
}

func testNameUTF16(name string) []byte {
	out := make([]byte, 72)
	for i, r := range name {
		if i >= 36 {
			break
		}
		binary.LittleEndian.PutUint16(out[i*2:], uint16(r))
	}
	return out
}

func makeTestGPT(t *testing.T, diskSectors uint64, sizes [3]uint64, corrupt string) []byte {
	t.Helper()
	// ParseGPT 只读取 LBA1 的头和 LBA2 的条目；测试无需分配整盘。
	img := make([]byte, 32768)
	entries := make([]byte, 128*128)
	start := uint64(2048)
	for role := roleESP; role < roleCount; role++ {
		e := entries[role*128:]
		copy(e[0:16], testGUIDBytes(partTypes[role]))
		copy(e[16:32], testGUIDBytes("64657368-6162-4000-8000-0000000000b1"))
		binary.LittleEndian.PutUint64(e[32:40], start)
		binary.LittleEndian.PutUint64(e[40:48], start+sizes[role]-1)
		copy(e[56:128], testNameUTF16(partNames[role]))
		start += sizes[role]
	}
	copy(img[2*512:], entries)
	h := img[512:1024]
	copy(h[0:8], "EFI PART")
	binary.LittleEndian.PutUint32(h[8:12], 0x00010000)
	binary.LittleEndian.PutUint32(h[12:16], 92)
	binary.LittleEndian.PutUint64(h[24:32], 1)
	binary.LittleEndian.PutUint64(h[32:40], diskSectors-1)
	binary.LittleEndian.PutUint64(h[40:48], 2048)
	binary.LittleEndian.PutUint64(h[48:56], diskSectors-2049)
	copy(h[56:72], testGUIDBytes("64657368-6162-4000-8000-000000000001"))
	binary.LittleEndian.PutUint64(h[72:80], 2)
	binary.LittleEndian.PutUint32(h[80:84], 128)
	binary.LittleEndian.PutUint32(h[84:88], 128)
	binary.LittleEndian.PutUint32(h[88:92], crc32.ChecksumIEEE(entries))
	binary.LittleEndian.PutUint32(h[16:20], 0)
	binary.LittleEndian.PutUint32(h[16:20], crc32.ChecksumIEEE(h[:92]))
	switch corrupt {
	case "header-crc":
		binary.LittleEndian.PutUint64(h[40:48], 4096)
	case "entry-crc":
		img[2*512+128+32] ^= 0xff
	}
	return img
}

func test25GiB(t *testing.T) (*ImageLayout, []byte) {
	t.Helper()
	const gib = uint64(2 * 1024 * 1024) // 1GiB 的扇区数
	disk := 25 * gib
	sizes := [3]uint64{7 * gib, 3 * gib, disk - 4096 - 10*gib}
	img := makeTestGPT(t, disk, sizes, "")
	l, err := ParseGPT(bytes.NewReader(img), int64(disk*512))
	if err != nil {
		t.Fatalf("ParseGPT valid image: %v", err)
	}
	for role := roleESP; role < roleCount; role++ {
		if l.Parts[role].Sectors != sizes[role] {
			t.Fatalf("role %d sectors=%d want %d", role, l.Parts[role].Sectors, sizes[role])
		}
	}
	return l, img
}

func TestParseGPTRejectsCorruption(t *testing.T) {
	src, _ := test25GiB(t)
	cases := []string{"header-crc", "entry-crc"}
	for _, c := range cases {
		disk := src.DiskSectors
		sizes := [3]uint64{src.Parts[0].Sectors, src.Parts[1].Sectors, src.Parts[2].Sectors}
		img := makeTestGPT(t, disk, sizes, c)
		if _, err := ParseGPT(bytes.NewReader(img), int64(disk*512)); err == nil {
			t.Fatalf("%s: expected CRC failure", c)
		} else if !strings.Contains(err.Error(), "CRC") {
			t.Fatalf("%s: unexpected error: %v", c, err)
		}
	}
}

func TestComputeTargetLayout64GiB(t *testing.T) {
	src, _ := test25GiB(t)
	const gib = uint64(2 * 1024 * 1024)
	target := 64 * gib
	got, err := ComputeTargetLayout(src, target)
	if err != nil {
		t.Fatal(err)
	}
	if got.Parts[roleESP].Start != 2048 {
		t.Fatalf("ESP start=%d", got.Parts[roleESP].Start)
	}
	if got.Parts[roleData].Start != 2048+got.Parts[roleESP].Sectors {
		t.Fatalf("DATA does not follow ESP")
	}
	if got.Parts[roleWin].Start != got.Parts[roleData].Start+got.Parts[roleData].Sectors {
		t.Fatalf("WIN does not follow DATA")
	}
	for role := roleESP; role < roleCount; role++ {
		p := got.Parts[role]
		if p.Start%layoutAlign != 0 {
			t.Fatalf("role %d unaligned start %d", role, p.Start)
		}
		if p.Sectors < src.Parts[role].Sectors {
			t.Fatalf("role %d shrank: %d < %d", role, p.Sectors, src.Parts[role].Sectors)
		}
		if p.Name != partNames[role] || p.TypeGUID != partTypes[role] {
			t.Fatalf("role %d identity changed: %+v", role, p)
		}
		t.Logf("role=%s start=%d sectors=%d GiB=%.3f", p.Name, p.Start, p.Sectors,
			float64(p.Sectors)*512/(1<<30))
	}
	end := got.Parts[roleWin].Start + got.Parts[roleWin].Sectors
	if end != target-gptBackReserve {
		t.Fatalf("WIN end=%d want %d", end, target-gptBackReserve)
	}
	if got.Parts[roleData].FileSystem != "ext4:"+ext4FixedUUID {
		t.Fatalf("ext4 identity=%q", got.Parts[roleData].FileSystem)
	}
}

func TestComputeTargetLayoutNonIntegralDisk(t *testing.T) {
	src, _ := test25GiB(t)
	const gib = uint64(2 * 1024 * 1024)
	for _, extra := range []uint64{1, 12345, 2047, 2048, 4097} {
		target := 64*gib + extra
		got, err := ComputeTargetLayout(src, target)
		if err != nil {
			t.Fatalf("extra=%d: %v", extra, err)
		}
		for role := roleESP; role < roleCount; role++ {
			if got.Parts[role].Start%layoutAlign != 0 {
				t.Fatalf("extra=%d role=%d start unaligned", extra, role)
			}
		}
		if got.Parts[roleWin].Start+got.Parts[roleWin].Sectors != target-gptBackReserve {
			t.Fatalf("extra=%d: WIN does not absorb remainder", extra)
		}
	}
}

func TestComputeTargetLayoutMinimumAndOverflow(t *testing.T) {
	src, _ := test25GiB(t)
	if _, err := ComputeTargetLayout(src, src.DiskSectors-1); err == nil {
		t.Fatal("smaller target must fail")
	}
	got, err := ComputeTargetLayout(src, src.DiskSectors)
	if err != nil {
		t.Fatalf("same-size target should be accepted: %v", err)
	}
	for role := roleESP; role < roleCount; role++ {
		if got.Parts[role].Sectors != src.Parts[role].Sectors {
			t.Fatalf("same-size role %d=%d want %d", role, got.Parts[role].Sectors, src.Parts[role].Sectors)
		}
	}
	if _, err := ComputeTargetLayout(src, 1<<41); err == nil {
		t.Fatal("unsupported huge target must fail")
	}
	if q := mulDivDown(1<<40, 1<<40, 1<<40); q != 1<<40 {
		t.Fatalf("mulDivDown 128-bit path=%d", q)
	}
	if q := mulDivDown(math.MaxUint64, 1, 1); q != math.MaxUint64 {
		t.Fatalf("mulDivDown identity=%d", q)
	}
}
