// INSTALL/installer/gui/source.go —— 镜像源发现（宿主机只读磁盘直通）
//
// 安装器不联网。宿主机（ISO/run_installer.bat）把本文件夹里的每个
// deshab-*.img 以**只读 virtio-blk 磁盘**直通进 guest，并把文件名写进
// 磁盘 serial（-device virtio-blk-pci,serial=<文件名>）。安装器扫描
// /sys/block，用 serial 还原文件名，再把该磁盘直接复制到目标盘。
//
// 之所以不用 9p/virtio-fs 共享目录：Windows 版 QEMU 11.0.0 编译时未启用
// fsdev（-fsdev local 直接报 "fsdev support is disabled"），9p 设备也不存在。
package main

import (
	"os"
	"sort"
	"strconv"
	"strings"
)

// targetImageName 是 run_installer.bat 的虚拟目标盘文件名，不能当镜像源。
const targetImageName = "deshab-target.img"

// Config 来自内核 cmdline。
type Config struct {
	Console string // serial = 转文本安装器
}

func parseConfig() Config {
	raw, _ := os.ReadFile("/proc/cmdline")
	return Config{Console: cmdlineArg(string(raw), "installer.console")}
}

// SrcFile 是一个可安装的镜像源。Name 是宿主机文件名（来自磁盘 serial），
// Path 是 guest 内的块设备节点。
type SrcFile struct {
	Name string
	Path string
	Size int64
}

// readSerial 读 virtio-blk 磁盘的 serial（宿主机写入的文件名）。
func readSerial(base string) string {
	for _, p := range []string{"/serial", "/device/serial"} {
		if raw, err := os.ReadFile(base + p); err == nil {
			if s := strings.TrimSpace(string(raw)); s != "" {
				return s
			}
		}
	}
	return ""
}

// readOnly 报告磁盘是否只读（宿主机以 readonly=on 接入的镜像源）。
func readOnly(base string) bool {
	raw, err := os.ReadFile(base + "/ro")
	return err == nil && strings.TrimSpace(string(raw)) == "1"
}

func diskBytes(base string) int64 {
	raw, err := os.ReadFile(base + "/size")
	if err != nil {
		return 0
	}
	sectors, err := strconv.ParseInt(strings.TrimSpace(string(raw)), 10, 64)
	if err != nil || sectors <= 0 {
		return 0
	}
	return sectors * 512
}

// listSources 列出所有镜像源磁盘：virtio 磁盘、只读、serial 是 *.img。
func listSources() ([]SrcFile, error) {
	ents, err := os.ReadDir("/sys/block")
	if err != nil {
		return nil, err
	}
	var out []SrcFile
	for _, e := range ents {
		name := e.Name()
		if !strings.HasPrefix(name, "vd") {
			continue
		}
		base := "/sys/block/" + name
		if !readOnly(base) {
			continue
		}
		ser := readSerial(base)
		if !strings.HasSuffix(strings.ToLower(ser), ".img") || ser == targetImageName {
			continue
		}
		size := diskBytes(base)
		if size <= 0 {
			continue
		}
		if _, err := os.Stat("/dev/" + name); err != nil {
			continue
		}
		out = append(out, SrcFile{Name: ser, Path: "/dev/" + name, Size: size})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Name < out[j].Name })
	return out, nil
}
