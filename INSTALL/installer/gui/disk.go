// INSTALL/installer/gui/disk.go —— 目标磁盘枚举与镜像复制写盘
package main

import (
	"fmt"
	"io"
	"os"
	"strings"
	"time"
)

// Disk 是 /sys/block 里的一块可写磁盘。
type Disk struct {
	Name      string
	Size      int64
	Model     string
	Removable bool
}

func listDisks() []Disk {
	ents, err := os.ReadDir("/sys/block")
	if err != nil {
		return nil
	}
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
		if skip {
			continue
		}
		base := "/sys/block/" + name
		// 只读磁盘是宿主机接入的镜像源，不能当写入目标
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
		d := Disk{Name: name, Size: size}
		if m, err := os.ReadFile(base + "/device/model"); err == nil {
			d.Model = strings.TrimSpace(string(m))
		}
		if r, err := os.ReadFile(base + "/removable"); err == nil {
			d.Removable = strings.TrimSpace(string(r)) == "1"
		}
		out = append(out, d)
	}
	return out
}

// installError 携带 INSTALLER-E## 错误码。
type installError struct {
	Code string
	Msg  string
}

func (e *installError) Error() string { return e.Code + " " + e.Msg }

func newErr(code, format string, args ...any) error {
	return &installError{Code: code, Msg: fmt.Sprintf(format, args...)}
}

// InstallProgress 是复制线程推给 UI 的快照。
type InstallProgress struct {
	Name    string
	Phase   int // 0 准备 1 复制
	Got     int64
	Total   int64
	Written int64
}

// copyImage 把源镜像磁盘（/dev/vdX）顺序复制到 target（如 "sda"）。
func copyImage(src SrcFile, target string, report func(InstallProgress)) error {
	in, err := os.Open(src.Path)
	if err != nil {
		return newErr("INSTALLER-E19", "无法打开镜像磁盘 %s: %v", src.Path, err)
	}
	defer in.Close()
	dst, err := os.OpenFile("/dev/"+target, os.O_WRONLY, 0)
	if err != nil {
		return newErr("INSTALLER-E12", "打开 /dev/%s 失败: %v", target, err)
	}
	defer dst.Close()

	logf("安装开始: %s (%d 字节) -> /dev/%s", src.Path, src.Size, target)

	buf := make([]byte, 4*1024*1024)
	var got, written int64
	last := time.Now()
	if report != nil {
		report(InstallProgress{Name: src.Name, Phase: 0, Total: src.Size})
	}
	for {
		n, rerr := in.Read(buf)
		if n > 0 {
			if _, werr := dst.Write(buf[:n]); werr != nil {
				logf("写盘失败: %v", werr)
				return newErr("INSTALLER-E12", "写盘失败: %v", werr)
			}
			got += int64(n)
			written += int64(n)
			if report != nil && time.Since(last) > 150*time.Millisecond {
				report(InstallProgress{Name: src.Name, Phase: 1, Got: got, Total: src.Size, Written: written})
				last = time.Now()
			}
		}
		if rerr == io.EOF {
			break
		}
		if rerr != nil {
			logf("读取镜像失败: %v", rerr)
			return newErr("INSTALLER-E19", "读取镜像失败: %v", rerr)
		}
	}
	if src.Size > 0 && got != src.Size {
		return newErr("INSTALLER-E19", "读取长度不符: %d/%d", got, src.Size)
	}
	if err := dst.Sync(); err != nil {
		return newErr("INSTALLER-E12", "fsync 失败: %v", err)
	}
	logf("写盘完成: %d 字节", written)
	if report != nil {
		report(InstallProgress{Name: src.Name, Phase: 1, Got: got, Total: src.Size, Written: written})
	}
	return nil
}
