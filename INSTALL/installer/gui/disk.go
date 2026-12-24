// INSTALL/installer/gui/disk.go —— 目标磁盘枚举与写入前身份检查
package main

import (
	"fmt"
	"math"
	"os"
	"strconv"
	"strings"
)

// Disk 是 /sys/block 里的一块可写整盘。
type Disk struct {
	Name      string
	Size      int64
	Model     string
	Serial    string
	Removable bool
	DevID     string
}

func readSys(path string) string {
	raw, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(raw))
}

// diskOf 把分区名归并到整盘：sda2 -> sda，nvme0n1p2 -> nvme0n1，
// mmcblk0p2 -> mmcblk0，loop0p1 -> loop0。
func diskOf(part string) string {
	base := strings.TrimPrefix(part, "/dev/")
	if i := strings.LastIndex(base, "/"); i >= 0 {
		base = base[i+1:]
	}
	if strings.HasPrefix(base, "nvme") || strings.HasPrefix(base, "mmcblk") {
		if i := strings.LastIndex(base, "p"); i > 0 {
			return base[:i]
		}
		return base
	}
	if strings.HasPrefix(base, "loop") {
		if i := strings.LastIndex(base, "p"); i > len("loop") {
			return base[:i]
		}
		return base
	}
	return strings.TrimRight(base, "0123456789")
}

func mountedDisks() map[string]bool {
	out := map[string]bool{}
	raw, err := os.ReadFile("/proc/mounts")
	if err != nil {
		return out
	}
	for _, line := range strings.Split(string(raw), "\n") {
		f := strings.Fields(line)
		if len(f) < 2 || !strings.HasPrefix(f[0], "/dev/") {
			continue
		}
		out[diskOf(f[0])] = true
	}
	return out
}

// mountedSourceDisks 返回承载镜像源（挂载在 /mnt/usbN）的整盘名。
func mountedSourceDisks() map[string]bool {
	out := map[string]bool{}
	raw, err := os.ReadFile("/proc/mounts")
	if err == nil {
		for _, line := range strings.Split(string(raw), "\n") {
			f := strings.Fields(line)
			if len(f) < 2 || !strings.HasPrefix(f[1], "/mnt/usb") {
				continue
			}
			out[diskOf(f[0])] = true
		}
	}
	// DD/Rufus 安装 U 盘通常没有挂载在 /mnt/usb，甚至不含任何 .img。
	// 卷标和 ISO9660 类型可在不挂载的情况下识别其所在整盘。
	if commandAvailable("blkid") {
		if text, err := commandRun("blkid", "-c", "/dev/null", "-o", "export"); err == nil {
			for name := range installerMediaFromBlkid(text) {
				out[name] = true
			}
		}
	}
	return out
}

func installerMediaFromBlkid(text string) map[string]bool {
	out := map[string]bool{}
	var dev, label, fsType string
	flush := func() {
		if dev != "" && (label == "DESHAB_INSTALL" || fsType == "iso9660") {
			out[diskOf(dev)] = true
		}
		dev, label, fsType = "", "", ""
	}
	for _, line := range strings.Split(text, "\n") {
		line = strings.TrimSpace(line)
		if line == "" {
			flush()
			continue
		}
		k, v, ok := strings.Cut(line, "=")
		if !ok {
			continue
		}
		switch k {
		case "DEVNAME":
			dev = v
		case "LABEL":
			label = v
		case "TYPE":
			fsType = v
		}
	}
	flush()
	return out
}

func readDiskIdentity(name string) (model, serial, devID string) {
	base := "/sys/block/" + name
	serial = readSys(base + "/device/serial")
	if serial == "" {
		serial = readSys(base + "/serial")
	}
	return readSys(base + "/device/model"), serial, readSys(base + "/dev")
}

func listDisks() []Disk {
	ents, err := os.ReadDir("/sys/block")
	if err != nil {
		return nil
	}
	srcDisks := mountedSourceDisks()
	mounted := mountedDisks()
	var out []Disk
	for _, e := range ents {
		name := e.Name()
		skip := false
		for _, p := range []string{"loop", "ram", "zram", "sr", "dm-", "md", "fd"} {
			if strings.HasPrefix(name, p) {
				skip = true
				break
			}
		}
		if skip || srcDisks[name] || mounted[name] {
			continue
		}
		base := "/sys/block/" + name
		if readOnly(base) {
			continue
		}
		if _, err := os.Stat("/dev/" + name); err != nil {
			continue
		}
		size := diskBytes(base)
		if size <= 0 {
			continue
		}
		model, serial, devID := readDiskIdentity(name)
		d := Disk{Name: name, Size: size, DevID: devID, Serial: serial, Model: model}
		d.Removable = readSys(base+"/removable") == "1"
		out = append(out, d)
	}
	return out
}

// targetSourceDisk 返回普通镜像文件所在后备盘，或直通源整盘。
func targetSourceDisk(src SrcFile) string {
	if strings.HasPrefix(src.Path, "/dev/") {
		return diskOf(src.Path)
	}
	raw, err := os.ReadFile("/proc/mounts")
	if err != nil {
		return ""
	}
	best := ""
	bestDev := ""
	for _, line := range strings.Split(string(raw), "\n") {
		f := strings.Fields(line)
		if len(f) < 2 || !strings.HasPrefix(f[0], "/dev/") {
			continue
		}
		mp := strings.ReplaceAll(f[1], `\040`, " ")
		if !strings.HasPrefix(src.Path, mp) {
			continue
		}
		if len(mp) > len(best) {
			best, bestDev = mp, f[0]
		}
	}
	return diskOf(bestDev)
}

// validateTarget 在真正写 GPT 前重新读取设备，防止扫描后换盘、设备名漂移
// 或自动挂载。expected 是用户在确认页看到的磁盘快照。
func validateTarget(src SrcFile, expected Disk) (Disk, uint64, error) {
	name := expected.Name
	base := "/sys/block/" + name
	if name == "" || strings.ContainsAny(name, "/.") {
		return Disk{}, 0, newErr("INSTALLER-E28", "目标磁盘名无效: %q", name)
	}
	if _, err := os.Stat("/dev/" + name); err != nil {
		return Disk{}, 0, newErr("INSTALLER-E28", "目标设备 /dev/%s 已消失: %v", name, err)
	}
	if readOnly(base) {
		return Disk{}, 0, newErr("INSTALLER-E28", "/dev/%s 变为只读", name)
	}
	lbs := readSys(base + "/queue/logical_block_size")
	if lbs == "" {
		return Disk{}, 0, newErr("INSTALLER-E28", "无法确认 /dev/%s 逻辑扇区大小，拒绝写入", name)
	}
	if lbs != "512" {
		return Disk{}, 0, newErr("INSTALLER-E30", "/dev/%s 逻辑扇区为 %s 字节，当前仅支持 512", name, lbs)
	}
	sectors, err := strconv.ParseUint(readSys(base+"/size"), 10, 64)
	if err != nil || sectors == 0 {
		return Disk{}, 0, newErr("INSTALLER-E28", "无法重读 /dev/%s 容量", name)
	}
	if sectors > math.MaxInt64/512 {
		return Disk{}, 0, newErr("INSTALLER-E30", "/dev/%s 容量超过可表示范围", name)
	}
	actualBytes := int64(sectors * 512)
	if actualBytes != expected.Size {
		return Disk{}, 0, newErr("INSTALLER-E28", "目标容量在确认后发生变化: %d != %d", actualBytes, expected.Size)
	}
	model, serial, devID := readDiskIdentity(name)
	if devID == "" {
		return Disk{}, 0, newErr("INSTALLER-E28", "无法确认 /dev/%s 的设备号，拒绝写入", name)
	}
	if expected.DevID == "" {
		return Disk{}, 0, newErr("INSTALLER-E28", "确认页缺少 /dev/%s 设备号，拒绝写入", name)
	}
	if devID != expected.DevID {
		return Disk{}, 0, newErr("INSTALLER-E28", "目标设备身份发生变化: dev %s != %s", devID, expected.DevID)
	}
	// 型号和序列号可能在某些 virtio/USB 桥接路径为空；只有确认时可读的
	// 字段才强制保持一致。两者都为空时，dev + 容量 + 节点名是当前可用的
	// 最强身份，第二次检查紧邻写 GPT，避免解析/扫描期间换盘。
	if expected.Model != "" && model != expected.Model {
		return Disk{}, 0, newErr("INSTALLER-E28", "目标型号发生变化: %q != %q", model, expected.Model)
	}
	if expected.Serial != "" && serial != expected.Serial {
		return Disk{}, 0, newErr("INSTALLER-E28", "目标序列号发生变化: %q != %q", serial, expected.Serial)
	}
	if source := targetSourceDisk(src); source != "" && source == name {
		return Disk{}, 0, newErr("INSTALLER-E06", "拒绝写入提供镜像的源磁盘 /dev/%s", name)
	}
	// 写 GPT 前再次识别安装介质，覆盖扫描后重新枚举/手动输入路径。
	if mountedSourceDisks()[name] {
		return Disk{}, 0, newErr("INSTALLER-E06", "拒绝写入安装介质或镜像源磁盘 /dev/%s", name)
	}
	if mountedDisks()[name] {
		return Disk{}, 0, newErr("INSTALLER-E06", "目标磁盘或其分区已被挂载，拒绝写入 /dev/%s", name)
	}
	return Disk{
		Name: name, Size: int64(sectors * 512), DevID: devID,
		Model: model, Serial: serial,
	}, sectors, nil
}

// installError 携带 INSTALLER-E## 错误码。
type installError struct {
	Code  string
	Phase string
	Msg   string
}

func (e *installError) Error() string {
	if e.Phase != "" {
		return fmt.Sprintf("%s [%s] %s", e.Code, e.Phase, e.Msg)
	}
	return e.Code + " " + e.Msg
}

func newErr(code, format string, args ...any) error {
	return &installError{Code: code, Msg: fmt.Sprintf(format, args...)}
}

func phaseErr(code, phase string, err error, format string, args ...any) error {
	ie := &installError{Code: code, Phase: phase, Msg: fmt.Sprintf(format, args...)}
	if err != nil {
		ie.Msg += ": " + err.Error()
	}
	return ie
}
