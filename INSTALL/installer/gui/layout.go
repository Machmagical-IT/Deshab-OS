// INSTALL/installer/gui/layout.go —— Deshab 三分区 GPT 解析与比例布局
package main

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"io"
	"math"
	"math/bits"
	"os"
	"strings"
	"unicode/utf16"
)

const (
	deshabSectorSize = uint64(512)
	layoutAlign      = uint64(2048) // 1 MiB
	gptFirstLBA      = uint64(2048)
	gptBackReserve   = uint64(2048)
	ext4FixedUUID    = "64657368-6162-4000-8000-000000000002"

	guidESP  = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
	guidData = "0fc63daf-8483-4772-8e79-3d69d8477de4"
	guidWin  = "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7"
)

type partRole int

const (
	roleESP partRole = iota
	roleData
	roleWin
	roleCount
)

var partNames = [roleCount]string{"DESHABBOOT", "DESHAB", "DESHABWIN"}
var partTypes = [roleCount]string{guidESP, guidData, guidWin}

type Partition struct {
	Index      int // GPT 条目序号 + 1，用于源设备节点名
	Start      uint64
	Sectors    uint64
	TypeGUID   string
	PartGUID   string
	Name       string
	FileSystem string
}

type ImageLayout struct {
	DiskSectors uint64
	DiskGUID    string
	Parts       [roleCount]Partition
}

type TargetLayout struct {
	DiskSectors uint64
	DiskGUID    string
	Parts       [roleCount]Partition
}

func (l *TargetLayout) applySourceIdentity(src *ImageLayout) {
	l.DiskGUID = src.DiskGUID
	for role := roleESP; role < roleCount; role++ {
		l.Parts[role].PartGUID = src.Parts[role].PartGUID
	}
}

func alignDown(v, a uint64) uint64 { return v / a * a }
func alignUp(v, a uint64) uint64   { return (v + a - 1) / a * a }

func gptGUID(raw []byte) string {
	if len(raw) != 16 {
		return ""
	}
	return fmt.Sprintf("%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		raw[3], raw[2], raw[1], raw[0], raw[5], raw[4], raw[7], raw[6],
		raw[8], raw[9], raw[10], raw[11], raw[12], raw[13], raw[14], raw[15])
}

func gptName(raw []byte) string {
	u := make([]uint16, len(raw)/2)
	for i := range u {
		u[i] = binary.LittleEndian.Uint16(raw[i*2:])
	}
	return strings.TrimRight(string(utf16.Decode(u)), "\x00")
}

func readAtFull(r io.ReaderAt, off int64, buf []byte) error {
	n, err := r.ReadAt(buf, off)
	if err == io.EOF && n == len(buf) {
		err = nil
	}
	if err != nil {
		return err
	}
	if n != len(buf) {
		return io.ErrUnexpectedEOF
	}
	return nil
}

// ParseGPT 读取并校验主 GPT。只接受 Deshab 的三个固定名称/类型，且不允许
// 重复角色。它不挂载文件系统，也不向磁盘写入任何内容。
func ParseGPT(r io.ReaderAt, diskBytes int64) (*ImageLayout, error) {
	if diskBytes <= 0 || diskBytes%int64(deshabSectorSize) != 0 {
		return nil, fmt.Errorf("镜像长度不是 512 字节扇区的整数倍: %d", diskBytes)
	}
	hdr := make([]byte, deshabSectorSize)
	if err := readAtFull(r, int64(deshabSectorSize), hdr); err != nil {
		return nil, fmt.Errorf("读取 GPT 头: %w", err)
	}
	if string(hdr[0:8]) != "EFI PART" {
		return nil, fmt.Errorf("缺少 EFI PART 签名")
	}
	hdrSize := binary.LittleEndian.Uint32(hdr[12:16])
	if hdrSize < 92 || hdrSize > 512 {
		return nil, fmt.Errorf("GPT 头大小无效: %d", hdrSize)
	}
	wantHeaderCRC := binary.LittleEndian.Uint32(hdr[16:20])
	hc := make([]byte, hdrSize)
	copy(hc, hdr[:hdrSize])
	binary.LittleEndian.PutUint32(hc[16:20], 0)
	if got := crc32.ChecksumIEEE(hc); got != wantHeaderCRC {
		return nil, fmt.Errorf("GPT 头 CRC 不匹配: got %08x want %08x", got, wantHeaderCRC)
	}
	num := binary.LittleEndian.Uint32(hdr[80:84])
	entSize := binary.LittleEndian.Uint32(hdr[84:88])
	if num == 0 || num > 128 || entSize != 128 {
		return nil, fmt.Errorf("不支持的 GPT 条目数/大小: %d/%d", num, entSize)
	}
	entLBA := binary.LittleEndian.Uint64(hdr[72:80])
	entBytes := uint64(num) * uint64(entSize)
	if entLBA < 2 || entBytes > 32*deshabSectorSize {
		return nil, fmt.Errorf("GPT 条目区越界或过大")
	}
	entries := make([]byte, entBytes)
	if err := readAtFull(r, int64(entLBA*deshabSectorSize), entries); err != nil {
		return nil, fmt.Errorf("读取 GPT 条目: %w", err)
	}
	wantEntriesCRC := binary.LittleEndian.Uint32(hdr[88:92])
	if got := crc32.ChecksumIEEE(entries); got != wantEntriesCRC {
		return nil, fmt.Errorf("GPT 条目 CRC 不匹配: got %08x want %08x", got, wantEntriesCRC)
	}
	l := &ImageLayout{DiskSectors: uint64(diskBytes) / deshabSectorSize, DiskGUID: gptGUID(hdr[56:72])}
	if l.DiskSectors < gptBackReserve+gptFirstLBA {
		return nil, fmt.Errorf("磁盘容量不足以容纳 GPT")
	}
	seen := [roleCount]bool{}
	for i := uint32(0); i < num; i++ {
		e := entries[uint64(i)*uint64(entSize):]
		start := binary.LittleEndian.Uint64(e[32:40])
		end := binary.LittleEndian.Uint64(e[40:48])
		if start == 0 || end < start {
			continue
		}
		name := gptName(e[56:128])
		typ := gptGUID(e[0:16])
		role := roleCount
		for j := roleESP; j < roleCount; j++ {
			if name == partNames[j] {
				role = j
				break
			}
		}
		if role == roleCount {
			continue
		}
		if seen[role] {
			return nil, fmt.Errorf("分区 %s 重复", name)
		}
		if typ != partTypes[role] {
			return nil, fmt.Errorf("分区 %s 类型不符: %s", name, typ)
		}
		sectors := end - start + 1
		if start < gptFirstLBA || start+sectors > l.DiskSectors {
			return nil, fmt.Errorf("分区 %s 地址越界", name)
		}
		l.Parts[role] = Partition{
			Index:    int(i) + 1,
			Start:    start,
			Sectors:  sectors,
			TypeGUID: typ,
			PartGUID: gptGUID(e[16:32]),
			Name:     name,
		}
		seen[role] = true
	}
	for role := roleESP; role < roleCount; role++ {
		if !seen[role] || l.Parts[role].Sectors == 0 {
			return nil, fmt.Errorf("缺少分区 %s", partNames[role])
		}
	}
	return l, nil
}

func ParseGPTFile(path string) (*ImageLayout, *os.File, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, nil, err
	}
	st, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, nil, err
	}
	l, err := ParseGPT(f, st.Size())
	if err != nil {
		f.Close()
		return nil, nil, err
	}
	return l, f, nil
}

// SourceWeight 返回源分区大小权重。真实镜像远小于该上限；显式检查避免
// 三个 u64 相加溢出。
func sourceWeight(l *ImageLayout) (uint64, error) {
	var sum uint64
	for role := roleESP; role < roleCount; role++ {
		n := l.Parts[role].Sectors
		if n == 0 || n > 1<<40 { // 单分区 512TiB，已远超当前驱动能力
			return 0, fmt.Errorf("源分区 %s 大小不受支持: %d", partNames[role], n)
		}
		if math.MaxUint64-sum < n {
			return 0, fmt.Errorf("源分区权重之和溢出")
		}
		sum += n
	}
	return sum, nil
}

func mulDivDown(a, b, c uint64) uint64 {
	hi, lo := bits.Mul64(a, b)
	if hi == 0 {
		return lo / c
	}
	// 本项目 a<=2^40、b<=2^40、c>=2^40，因此商一定适合 u64。
	// 用 bits.Div64 完成 (hi:lo)/c；若 hi>=c，则商溢出并拒绝布局。
	if hi >= c {
		return math.MaxUint64
	}
	q, _ := bits.Div64(hi, lo, c)
	return q
}

// ComputeTargetLayout 按源 p1:p2:p3 的扇区数等比分配。p1/p2 向下取整到
// 1MiB，p3 取得其余全部可用扇区并位于备份 GPT 前。所有起始 LBA 均 1MiB
// 对齐；p3 的结束位置由磁盘尾部保留区决定。
func ComputeTargetLayout(src *ImageLayout, targetSectors uint64) (*TargetLayout, error) {
	if src == nil {
		return nil, fmt.Errorf("源布局为空")
	}
	if targetSectors < src.DiskSectors {
		return nil, fmt.Errorf("目标盘 %d 扇区小于源镜像 %d 扇区", targetSectors, src.DiskSectors)
	}
	if targetSectors > 1<<40 {
		return nil, fmt.Errorf("目标盘超过当前安装器支持范围: %d 扇区", targetSectors)
	}
	weight, err := sourceWeight(src)
	if err != nil {
		return nil, err
	}
	if targetSectors <= gptFirstLBA+gptBackReserve {
		return nil, fmt.Errorf("目标盘没有可用分区空间")
	}
	avail := targetSectors - gptFirstLBA - gptBackReserve
	want := [roleCount]uint64{}
	want[roleESP] = alignDown(mulDivDown(avail, src.Parts[roleESP].Sectors, weight), layoutAlign)
	want[roleData] = alignDown(mulDivDown(avail, src.Parts[roleData].Sectors, weight), layoutAlign)
	if want[roleESP] < src.Parts[roleESP].Sectors || want[roleData] < src.Parts[roleData].Sectors {
		return nil, fmt.Errorf("按比例取整后的 ESP/DATA 小于源分区，拒绝生成重叠布局")
	}
	want[roleWin] = avail - want[roleESP] - want[roleData]
	if want[roleWin] < src.Parts[roleWin].Sectors || want[roleWin] < layoutAlign {
		return nil, fmt.Errorf("目标盘容纳不下源 WIN 分区")
	}
	// 当前 Deshab FAT32 驱动使用 32 位总扇区字段；FAT32 数据簇号还必须
	// 小于 2^28（保留高 4 位）。与 prepareTarget 一样在必要时增大簇。
	if want[roleESP] > math.MaxUint32-1 {
		return nil, fmt.Errorf("DESHABBOOT 超过 FAT32 32 位扇区上限")
	}
	fatSPC := uint64(4)
	for fatSPC < 128 && (want[roleESP]-2048)/fatSPC >= 1<<28 {
		fatSPC *= 2
	}
	if (want[roleESP]-2048)/fatSPC >= 1<<28 {
		return nil, fmt.Errorf("DESHABBOOT 超过 FAT32 28 位簇号上限")
	}
	if want[roleData] > 16<<30 { // 4K blocks × 2^32，保守上限 16TiB
		return nil, fmt.Errorf("DESHAB 超过无 64bit ext4 的支持范围")
	}
	out := &TargetLayout{DiskSectors: targetSectors, DiskGUID: src.DiskGUID}
	start := gptFirstLBA
	for role := roleESP; role < roleCount; role++ {
		p := Partition{
			Index:    int(role) + 1,
			Start:    start,
			Sectors:  want[role],
			TypeGUID: partTypes[role],
			PartGUID: src.Parts[role].PartGUID,
			Name:     partNames[role],
		}
		if role == roleData {
			p.FileSystem = "ext4:" + ext4FixedUUID
		}
		out.Parts[role] = p
		start += want[role]
	}
	if start != targetSectors-gptBackReserve {
		return nil, fmt.Errorf("内部布局结束 LBA 错误: %d != %d", start, targetSectors-gptBackReserve)
	}
	return out, nil
}

func (l *TargetLayout) partitionDevice(base string, role partRole) string {
	return partitionDevice(base, l.Parts[role].Index)
}

func partitionDevice(base string, index int) string {
	base = strings.TrimPrefix(base, "/dev/")
	prefix := ""
	if strings.HasPrefix(base, "nvme") || strings.HasPrefix(base, "mmcblk") || strings.HasPrefix(base, "loop") {
		prefix = "p"
	}
	return fmt.Sprintf("/dev/%s%s%d", base, prefix, index)
}
