// INSTALL/installer/gui/gpt_write.go —— 固定三分区 GPT 写入
package main

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"os"
)

func putGUID(dst []byte, text string) error {
	raw := make([]byte, 16)
	if len(text) != 36 || text[8] != '-' || text[13] != '-' || text[18] != '-' || text[23] != '-' {
		return fmt.Errorf("GUID 格式错误: %q", text)
	}
	hex := text[0:8] + text[9:13] + text[14:18] + text[19:23] + text[24:36]
	for i := range raw {
		var v byte
		for j := 0; j < 2; j++ {
			c := hex[i*2+j]
			v <<= 4
			switch {
			case c >= '0' && c <= '9':
				v |= c - '0'
			case c >= 'a' && c <= 'f':
				v |= c - 'a' + 10
			case c >= 'A' && c <= 'F':
				v |= c - 'A' + 10
			default:
				return fmt.Errorf("GUID 含非法字符: %q", text)
			}
		}
		raw[i] = v
	}
	for _, r := range [][2]int{{0, 3}, {4, 5}, {6, 7}} {
		for i, j := r[0], r[1]; i < j; i, j = i+1, j-1 {
			raw[i], raw[j] = raw[j], raw[i]
		}
	}
	copy(dst, raw)
	return nil
}

func putGPTName(dst []byte, name string) {
	for i := range dst {
		dst[i] = 0
	}
	for i, r := range name {
		if i >= 36 {
			break
		}
		binary.LittleEndian.PutUint16(dst[i*2:], uint16(r))
	}
}

type gptImage struct {
	protective [512]byte
	primary    [512]byte
	entries    [16384]byte // 128 × 128，32 扇区
	backupHdr  [512]byte
}

func buildGPTImage(l *TargetLayout) (*gptImage, error) {
	g := &gptImage{}
	mbr := g.protective[:]
	mbr[510], mbr[511] = 0x55, 0xaa
	// 一个覆盖整盘的保护性 GPT 分区；不引导，仅阻止旧式工具误识别。
	mbr[446+4] = 0xee
	binary.LittleEndian.PutUint32(mbr[446+8:], 1)
	sectors := uint32(l.DiskSectors - 1)
	if l.DiskSectors-1 > 0xffffffff {
		sectors = 0xffffffff
	}
	binary.LittleEndian.PutUint32(mbr[446+12:], sectors)

	for role := roleESP; role < roleCount; role++ {
		p := &l.Parts[role]
		e := g.entries[role*128:]
		if err := putGUID(e[0:16], p.TypeGUID); err != nil {
			return nil, err
		}
		if err := putGUID(e[16:32], p.PartGUID); err != nil {
			return nil, err
		}
		binary.LittleEndian.PutUint64(e[32:40], p.Start)
		binary.LittleEndian.PutUint64(e[40:48], p.Start+p.Sectors-1)
		binary.LittleEndian.PutUint64(e[48:56], 0)
		putGPTName(e[56:128], p.Name)
	}
	entriesCRC := crc32.ChecksumIEEE(g.entries[:])
	makeHeader := func(h []byte, myLBA, altLBA, entriesLBA uint64) error {
		for i := range h {
			h[i] = 0
		}
		copy(h[0:8], "EFI PART")
		binary.LittleEndian.PutUint32(h[8:12], 0x00010000)
		binary.LittleEndian.PutUint32(h[12:16], 92)
		binary.LittleEndian.PutUint64(h[24:32], myLBA)
		binary.LittleEndian.PutUint64(h[32:40], altLBA)
		binary.LittleEndian.PutUint64(h[40:48], gptFirstLBA)
		binary.LittleEndian.PutUint64(h[48:56], l.DiskSectors-gptBackReserve-1)
		if err := putGUID(h[56:72], l.DiskGUID); err != nil {
			return err
		}
		binary.LittleEndian.PutUint64(h[72:80], entriesLBA)
		binary.LittleEndian.PutUint32(h[80:84], 128)
		binary.LittleEndian.PutUint32(h[84:88], 128)
		binary.LittleEndian.PutUint32(h[88:92], entriesCRC)
		binary.LittleEndian.PutUint32(h[16:20], 0)
		binary.LittleEndian.PutUint32(h[16:20], crc32.ChecksumIEEE(h[:92]))
		return nil
	}
	if err := makeHeader(g.primary[:], 1, l.DiskSectors-1, 2); err != nil {
		return nil, err
	}
	if err := makeHeader(g.backupHdr[:], l.DiskSectors-1, 1, l.DiskSectors-33); err != nil {
		return nil, err
	}
	return g, nil
}

func writeGPT(dev string, l *TargetLayout) error {
	g, err := buildGPTImage(l)
	if err != nil {
		return phaseErr("INSTALLER-E23", "写 GPT", err, "生成 GPT 失败")
	}
	f, err := os.OpenFile(dev, os.O_WRONLY, 0)
	if err != nil {
		return phaseErr("INSTALLER-E23", "写 GPT", err, "打开目标盘失败")
	}
	defer f.Close()
	writeAt := func(buf []byte, lba uint64) error {
		if _, err := f.WriteAt(buf, int64(lba*512)); err != nil {
			return err
		}
		return nil
	}
	// 先写备用条目和备份头，再写主条目和主头。崩溃留下的旧主 GPT 仍可
	// 由恢复工具识别；安装器失败后不会自动启动这个半成品系统。
	if err := writeAt(g.entries[:], l.DiskSectors-33); err != nil {
		return phaseErr("INSTALLER-E23", "写备份 GPT", err, "写入备份条目失败")
	}
	if err := writeAt(g.backupHdr[:], l.DiskSectors-1); err != nil {
		return phaseErr("INSTALLER-E23", "写备份 GPT", err, "写入备份头失败")
	}
	if err := writeAt(g.entries[:], 2); err != nil {
		return phaseErr("INSTALLER-E23", "写主 GPT", err, "写入主条目失败")
	}
	if err := writeAt(g.primary[:], 1); err != nil {
		return phaseErr("INSTALLER-E23", "写主 GPT", err, "写入主头失败")
	}
	if err := writeAt(g.protective[:], 0); err != nil {
		return phaseErr("INSTALLER-E23", "写保护 MBR", err, "写入失败")
	}
	if err := f.Sync(); err != nil {
		return phaseErr("INSTALLER-E23", "同步 GPT", err, "fsync 失败")
	}
	return nil
}
