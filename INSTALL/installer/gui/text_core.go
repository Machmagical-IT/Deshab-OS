// INSTALL/installer/gui/text_core.go —— 与 GUI 共用核心的文本安装入口
package main

import (
	"bufio"
	"fmt"
	"os"
	"path/filepath"
	"strings"
)

func textLine(format string, args ...any) {
	line := fmt.Sprintf(format, args...)
	fmt.Fprintln(os.Stdout, line)
	logf("%s", line)
}

func runTextInstaller(cfg Config) int {
	textLine("Deshab 文件化安装器")
	textLine("警告：目标盘的分区表和全部数据将被删除。")
	sources, err := listSources()
	if err != nil {
		textLine("INSTALLER-E17 枚举镜像源失败: %v", err)
		return 17
	}
	var src *SrcFile
	if cfg.Source != "" {
		for i := range sources {
			if sources[i].Path == cfg.Source || sources[i].Name == cfg.Source ||
				strings.EqualFold(strings.TrimSuffix(sources[i].Name, ".img")+".img", cfg.Source) {
				src = &sources[i]
				break
			}
		}
		if src == nil {
			// /dev/disk/by-id 或 sysfs serial 均可能携带 QEMU 设置的文件名。
			want := strings.TrimSuffix(filepath.Base(cfg.Source), ".img")
			for i := range sources {
				if strings.Contains(sources[i].Name, want) {
					src = &sources[i]
					break
				}
			}
		}
		if src == nil {
			// 允许显式普通文件路径，但它仍必须位于只读挂载的安装介质上，
			// 后续 targetSourceDisk 会阻止把该介质选为目标。
			if st, err := os.Stat(cfg.Source); err == nil && st.Mode().IsRegular() {
				sources = append(sources, SrcFile{Name: cfg.Source, Path: cfg.Source, Size: st.Size()})
				src = &sources[len(sources)-1]
			}
		}
		if src == nil {
			textLine("INSTALLER-E18 未找到指定镜像源: %s", cfg.Source)
			return 18
		}
	} else if len(sources) == 1 {
		src = &sources[0]
	} else {
		for i, s := range sources {
			textLine("[%d] %s  %s  %s", i, s.Name, s.Path, fmtBytes(s.Size))
		}
		fmt.Print("选择镜像编号: ")
		sc := bufio.NewScanner(os.Stdin)
		if !sc.Scan() {
			textLine("未读取到选择，取消。")
			return 1
		}
		var n int
		if _, err := fmt.Sscanf(strings.TrimSpace(sc.Text()), "%d", &n); err != nil || n < 0 || n >= len(sources) {
			textLine("选择无效，未写盘。")
			return 1
		}
		src = &sources[n]
	}

	disks := listDisks()
	var target *Disk
	if cfg.Target != "" {
		name := strings.TrimPrefix(cfg.Target, "/dev/")
		for i := range disks {
			if disks[i].Name == name || disks[i].Serial == cfg.Target ||
				strings.HasPrefix(cfg.Target, "serial:") && disks[i].Serial == strings.TrimPrefix(cfg.Target, "serial:") {
				target = &disks[i]
				break
			}
		}
		if target == nil {
			textLine("INSTALLER-E06 目标不可写、不存在、已挂载或为源盘: %s", cfg.Target)
			return 6
		}
	} else {
		if len(disks) == 0 {
			textLine("INSTALLER-E06 没有可用目标磁盘")
			return 6
		}
		for i, d := range disks {
			textLine("[%d] /dev/%s  %s  %s  %s", i, d.Name, fmtBytes(d.Size), d.Model, d.Serial)
		}
		fmt.Print("选择目标磁盘编号: ")
		sc := bufio.NewScanner(os.Stdin)
		if !sc.Scan() {
			textLine("未读取到选择，取消。")
			return 1
		}
		var n int
		if _, err := fmt.Sscanf(strings.TrimSpace(sc.Text()), "%d", &n); err != nil || n < 0 || n >= len(disks) {
			textLine("选择无效，未写盘。")
			return 1
		}
		target = &disks[n]
	}

	if targetSourceDisk(*src) == target.Name || mountedSourceDisks()[target.Name] {
		textLine("INSTALLER-E06 拒绝把镜像源/安装介质作为目标")
		return 6
	}
	_, layout, err := PrepareLayout(*src, target.Size)
	if err != nil {
		textLine("%v", err)
		return 30
	}
	textLine("源镜像: %s (%s)", src.Name, fmtBytes(src.Size))
	textLine("目标磁盘: /dev/%s (%s) %s %s", target.Name, fmtBytes(target.Size), target.Model, target.Serial)
	for role := roleESP; role < roleCount; role++ {
		p := layout.Parts[role]
		textLine("  %-10s start=%-10d sectors=%-12d %s", p.Name, p.Start, p.Sectors, fmtBytes(int64(p.Sectors*512)))
	}
	if !cfg.Yes {
		fmt.Print("输入 YES 清除目标盘并安装，其他输入取消: ")
		sc := bufio.NewScanner(os.Stdin)
		if !sc.Scan() || strings.TrimSpace(sc.Text()) != "YES" {
			textLine("未输入 YES，已取消，未写盘。")
			return 1
		}
	}

	lastPhase := -1
	err = installFiles(InstallOptions{Source: *src, Expected: *target, Progress: func(p InstallProgress) {
		if p.Phase != lastPhase {
			textLine("阶段 %d: %s %s", p.Phase, p.Partition, p.Current)
			lastPhase = p.Phase
		}
		if p.Total > 0 && p.Files != 0 && p.Files%250 == 0 {
			textLine("  %s %d/%d 文件，%s/%s", p.Partition, p.Files, p.FileCount,
				fmtBytes(p.Got), fmtBytes(p.Total))
		}
	}})
	if err != nil {
		textLine("安装失败: %v", err)
		textLine("DESHAB-INSTALL-FAILED")
		textLine("目标盘可能已不可引导；可重新运行安装器并再次确认清除。日志: /tmp/installer-gui.log")
		if ie, ok := err.(*installError); ok {
			var code int
			if _, scanErr := fmt.Sscanf(ie.Code, "INSTALLER-E%d", &code); scanErr == nil {
				return code
			}
		}
		return 1
	}
	textLine("安装完成：三个分区的文件内容、链接和关键启动文件均已校验。")
	textLine("请移除安装介质后重启；本版本不会在首次启动时扩盘或搬移分区。")
	textLine("DESHAB-INSTALL-OK")
	return 0
}
