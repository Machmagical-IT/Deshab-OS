// INSTALL/installer/gui/target.go —— 目标分区格式化、挂载与清理
package main

import (
	"fmt"
	"os"
)

type targetMount struct {
	role    partRole
	dev     string
	dir     string
	mounted bool
}

type TargetImage struct {
	Base   string
	Layout *TargetLayout
	root   string
	mounts [roleCount]targetMount
}

func (t *TargetImage) partPath(role partRole) string { return t.mounts[role].dir }

func prepareTarget(dev string, layout *TargetLayout, workRoot string) (_ *TargetImage, retErr error) {
	t := &TargetImage{Base: dev, Layout: layout, root: workRoot}
	defer func() {
		if retErr != nil {
			t.Close()
		}
	}()
	if err := writeGPT(dev, layout); err != nil {
		return nil, err
	}
	if commandAvailable("partx") {
		if out, err := commandRun("partx", "--update", dev); err != nil {
			// 新 GPT 与旧内核分区表差异较大时，--update 可能拒绝；删除后
			// 重新添加只影响刚被本安装器清空的目标盘。
			logf("partx --update 失败，尝试重新扫描: %v %s", err, lastLine(out))
			_, _ = commandRun("partx", "--delete", dev)
			if out, err := commandRun("partx", "--add", dev); err != nil {
				return nil, phaseErr("INSTALLER-E24", "重读分区表", err, "partx --add 失败: %s", lastLine(out))
			}
		}
	}
	for role := roleESP; role < roleCount; role++ {
		p := &layout.Parts[role]
		pdev := layout.partitionDevice(dev, role)
		if _, err := os.Stat(pdev); err != nil {
			return nil, phaseErr("INSTALLER-E24", "重读分区表", err, "目标分区节点缺失: %s", pdev)
		}
		phase := "格式化 " + p.Name
		switch role {
		case roleESP:
			spc := uint64(4) // 与打包器一致：2KiB 簇
			// FAT32 总扇区字段为 32 位。仅在必要时增大簇；64KiB 是
			// Deshab fat32 驱动支持的上限（spc<=128 时按 512B 扇区）。
			for p.Sectors/spc > uint64(0xfffffff0) && spc < 128 {
				spc *= 2
			}
			if p.Sectors/spc > uint64(0xfffffff0) {
				return nil, newErr("INSTALLER-E30", "DESHABBOOT 超出 FAT32 可寻址范围")
			}
			args := []string{"-F", "32", "-s", fmt.Sprintf("%d", spc), "-n", "DESHABBOOT", pdev}
			if err := runLogged(phase, "INSTALLER-E25", "mkfs.vfat", args...); err != nil {
				return nil, err
			}
		case roleData:
			args := []string{"-F", "-q", "-L", "DESHAB", "-U", ext4FixedUUID,
				"-m", "1", "-b", "4096", "-I", "256",
				"-O", "^has_journal,^metadata_csum,^64bit,resize_inode", pdev}
			if err := runLogged(phase, "INSTALLER-E25", "mkfs.ext4", args...); err != nil {
				return nil, err
			}
		case roleWin:
			args := []string{"-F", "-Q", "-q", "-L", "DESHABWIN",
				"-p", fmt.Sprintf("%d", p.Start), "-H", "255", "-S", "63", pdev}
			if err := runLogged(phase, "INSTALLER-E25", "mkfs.ntfs", args...); err != nil {
				return nil, err
			}
		}
	}
	return t, nil
}

func (t *TargetImage) mount(role partRole, readonly bool) error {
	m := &t.mounts[role]
	if m.mounted {
		return nil
	}
	pdev := t.Layout.partitionDevice(t.Base, role)
	dir := fmt.Sprintf("%s/target%d", t.root, role+1)
	if err := os.MkdirAll(dir, 0700); err != nil {
		return phaseErr("INSTALLER-E26", "挂载 "+partNames[role], err, "创建挂载点失败")
	}
	fs, opts := mountOptionsFor(role)
	if !readonly {
		switch role {
		case roleESP:
			fs, opts = "vfat", "rw,nosuid,nodev,iocharset=utf8"
		case roleData:
			fs, opts = "ext4", "rw,nosuid,nodev"
		case roleWin:
			fs, opts = "ntfs3", "rw,nosuid,nodev"
		}
	}
	out, err := commandRun("mount", "-t", fs, "-o", opts, pdev, dir)
	if err != nil && role == roleWin {
		fs = "ntfs-3g"
		if readonly {
			opts = "ro,nosuid,nodev"
		} else {
			opts = "rw,nosuid,nodev"
		}
		out, err = commandRun("mount", "-t", fs, "-o", opts, pdev, dir)
	}
	if err != nil {
		return phaseErr("INSTALLER-E26", "挂载 "+partNames[role], err,
			"mount(%s) 失败: %s", fs, lastLine(out))
	}
	logf("目标挂载 %s dev=%s fs=%s readonly=%v opts=%s", partNames[role], pdev, fs, readonly, opts)
	m.dev, m.dir, m.mounted = pdev, dir, true
	return nil
}

func (t *TargetImage) unmount(role partRole) error {
	m := &t.mounts[role]
	if !m.mounted {
		return nil
	}
	if out, err := commandRun("umount", m.dir); err != nil {
		return phaseErr("INSTALLER-E26", "卸载 "+partNames[role], err, "umount 失败: %s", lastLine(out))
	}
	m.mounted = false
	return nil
}

func (t *TargetImage) Close() {
	for role := roleCount - 1; ; role-- {
		if t.mounts[role].mounted {
			if _, err := commandRun("umount", t.mounts[role].dir); err != nil {
				logf("卸载目标 %s 失败", partNames[role])
			} else {
				t.mounts[role].mounted = false
			}
		}
		if role == 0 {
			break
		}
	}
}
