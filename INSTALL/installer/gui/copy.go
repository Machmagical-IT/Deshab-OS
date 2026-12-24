// INSTALL/installer/gui/copy.go —— 逐文件复制、硬链接保留与全量 SHA-256 校验
package main

import (
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"time"
)

type fileKind int

const (
	kindDir fileKind = iota
	kindRegular
	kindSymlink
)

// 只复制普通 DOS 元数据位。REPARSE_POINT/DIRECTORY/SPARSE/COMPRESSED/
// ENCRYPTED 等由目标文件系统按新建对象的实际状态维护，不能从源照搬。
const dosPreserveMask uint32 = 0x00002127 // READONLY|HIDDEN|SYSTEM|ARCHIVE|TEMP|NOT_CONTENT_INDEXED

type fileMeta struct {
	Rel         string
	Kind        fileKind
	Size        int64
	Mode        os.FileMode
	ModNS       int64
	UID         uint32
	GID         uint32
	Dev         uint64
	Ino         uint64
	NLink       uint64
	Link        string
	DOSAttr     uint32
	DOSAttrName string
}

type inodeKey struct{ dev, ino uint64 }

type treeState struct {
	Root        string
	Role        partRole
	Entries     map[string]*fileMeta
	Order       []string
	Bytes       int64 // 唯一 inode 内容字节，用于容量/复制进度
	EntryBytes  int64 // 所有普通文件目录项大小之和，用于逐目录项校验进度
	Files       int64
	Hashes      map[string]string // 相对路径 -> 内容 SHA-256
	DOSAttrName string            // 非空表示该树支持并读取 NTFS DOS 属性
	RootDOSAttr uint32            // 挂载根单独保存；根的 POSIX 时间/权限不由挂载点复制
}

func statMeta(rel string, info os.FileInfo) (*fileMeta, error) {
	m := &fileMeta{Rel: rel, Size: info.Size(), Mode: info.Mode(), ModNS: info.ModTime().UnixNano()}
	if info.Mode()&os.ModeSymlink != 0 {
		m.Size = 0 // Lstat 的 size 是链接字符串长度，不是目标文件长度
	}
	st, ok := info.Sys().(*syscall.Stat_t)
	if !ok {
		return nil, fmt.Errorf("无法读取 inode 信息: %s", rel)
	}
	m.UID, m.GID = st.Uid, st.Gid
	m.Dev, m.Ino, m.NLink = uint64(st.Dev), uint64(st.Ino), uint64(st.Nlink)
	switch {
	case info.IsDir():
		m.Kind = kindDir
	case info.Mode().IsRegular():
		m.Kind = kindRegular
	case info.Mode()&os.ModeSymlink != 0:
		m.Kind = kindSymlink
	default:
		return nil, fmt.Errorf("不支持的特殊文件: %s (%v)", rel, info.Mode())
	}
	return m, nil
}

func snapshotTree(root string, role partRole) (*treeState, error) {
	t := &treeState{Root: root, Role: role, Entries: map[string]*fileMeta{}, Hashes: map[string]string{}}
	if role == roleWin {
		if rootAttr, supported, name, err := probeDOSAttr(root); err != nil {
			return nil, fmt.Errorf("探测 NTFS DOS 属性失败: %w", err)
		} else if supported {
			t.DOSAttrName = name
			t.RootDOSAttr = rootAttr
			logf("NTFS DOS 属性保留启用 root=%s xattr=%s", root, name)
		} else {
			logf("NTFS DOS 属性不可用，跳过属性复制 root=%s", root)
		}
	}
	seenInodes := map[inodeKey]string{}
	err := filepath.WalkDir(root, func(path string, d fs.DirEntry, walkErr error) error {
		if walkErr != nil {
			return walkErr
		}
		rel, err := filepath.Rel(root, path)
		if err != nil {
			return err
		}
		rel = filepath.ToSlash(rel)
		if rel == "." {
			return nil
		}
		info, err := os.Lstat(path)
		if err != nil {
			return err
		}
		m, err := statMeta(rel, info)
		if err != nil {
			return err
		}
		if t.DOSAttrName != "" {
			attr, err := readDOSAttrNamed(path, t.DOSAttrName)
			if err != nil {
				return fmt.Errorf("读取 NTFS DOS 属性失败 %s: %w", rel, err)
			}
			m.DOSAttr = attr
			m.DOSAttrName = t.DOSAttrName
		}
		if m.Kind == kindSymlink {
			m.Link, err = os.Readlink(path)
			if err != nil {
				return err
			}
		}
		t.Entries[rel] = m
		t.Order = append(t.Order, rel)
		if m.Kind == kindRegular {
			t.EntryBytes += m.Size
			// 硬链接的多个目录项共享同一份内容。Bytes 表示实际需要复制的
			// 唯一内容字节，Files 仍统计全部目录项供清单校验使用。
			if m.NLink <= 1 || m.Ino == 0 {
				t.Bytes += m.Size
			} else if first, ok := seenInodes[inodeKey{m.Dev, m.Ino}]; !ok {
				seenInodes[inodeKey{m.Dev, m.Ino}] = rel
				t.Bytes += m.Size
			} else if first == "" {
				return fmt.Errorf("硬链接清单内部错误: %s", rel)
			}
			t.Files++
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	sort.Strings(t.Order)
	return t, nil
}

type copyStats struct {
	Files int64
	Bytes int64
	Links int64
	Dirs  int64
}

type InstallProgress struct {
	Name      string
	Phase     int // 0=准备/格式化，1=复制，2=校验，3=完成
	Partition string
	Got       int64
	Total     int64
	Written   int64
	Files     int64
	FileCount int64
	Current   string
}

type progressFunc func(InstallProgress)

func preserveHardlinks(role partRole) bool {
	return role == roleData || role == roleWin
}

func samePath(a, b string) bool {
	if runtimeGOOS == "linux" {
		// ext4 区分大小写；FAT/NTFS 在 Linux 下通常保留大小写但不区分查找。
		// 调用方按 role 选择，这里仅用于启动关键文件的宽松匹配。
		return strings.EqualFold(a, b)
	}
	return a == b
}

var runtimeGOOS = "linux"

func ensureNoSymlink(path string) error {
	if st, err := os.Lstat(path); err == nil && st.Mode()&os.ModeSymlink != 0 {
		return fmt.Errorf("目标路径出现意外符号链接: %s", path)
	} else if err != nil && !os.IsNotExist(err) {
		return err
	}
	return nil
}

func copyTree(src, dst string, role partRole, report progressFunc, base InstallProgress) (*treeState, *copyStats, error) {
	source, err := snapshotTree(src, role)
	if err != nil {
		return nil, nil, phaseErr("INSTALLER-E27", "读取源 "+partNames[role], err, "扫描源目录失败")
	}
	targetDOSName := ""
	if role == roleWin && source.DOSAttrName != "" {
		_, supported, name, err := probeDOSAttr(dst)
		if err != nil {
			return nil, nil, phaseErr("INSTALLER-E27", "探测目标 NTFS 属性", err, "%s", partNames[role])
		}
		if !supported {
			return nil, nil, newErr("INSTALLER-E27", "源 NTFS 提供 DOS 属性，但目标不支持，拒绝静默丢失: %s", partNames[role])
		}
		targetDOSName = name
		logf("NTFS DOS 属性复制 %s -> %s", source.DOSAttrName, targetDOSName)
	}
	stats := &copyStats{}
	doneBytes := int64(0)
	lastReport := time.Now()
	hardlinks := map[inodeKey]string{}
	var dirTimes []*fileMeta

	reportNow := func(force bool, current string) {
		if report == nil || (!force && time.Since(lastReport) < 150*time.Millisecond) {
			return
		}
		p := base
		p.Phase = 1
		p.Partition = partNames[role]
		p.Got, p.Total = doneBytes, source.Bytes
		p.Written = doneBytes
		p.Files, p.FileCount = stats.Files, source.Files
		p.Current = current
		report(p)
		lastReport = time.Now()
	}
	reportNow(true, "扫描完成")

	for _, rel := range source.Order {
		m := source.Entries[rel]
		sp := filepath.Join(src, filepath.FromSlash(rel))
		dp := filepath.Join(dst, filepath.FromSlash(rel))
		if err := ensureNoSymlink(dp); err != nil {
			return nil, nil, phaseErr("INSTALLER-E27", "复制 "+partNames[role], err, "%s", rel)
		}
		switch m.Kind {
		case kindDir:
			if err := os.Mkdir(dp, 0700); err != nil && !os.IsExist(err) {
				return nil, nil, phaseErr("INSTALLER-E27", "复制 "+partNames[role], err, "创建目录 %s", rel)
			}
			stats.Dirs++
			dirTimes = append(dirTimes, m)
		case kindSymlink:
			if err := os.Symlink(m.Link, dp); err != nil {
				return nil, nil, phaseErr("INSTALLER-E27", "复制 "+partNames[role], err,
					"创建符号链接 %s -> %s", rel, m.Link)
			}
		case kindRegular:
			key := inodeKey{m.Dev, m.Ino}
			canLink := preserveHardlinks(role) && m.NLink > 1
			if canLink && m.Ino == 0 {
				return nil, nil, newErr("INSTALLER-E27",
					"%s 报告 NLink=%d 但 inode=0，无法可靠保留硬链接: %s", partNames[role], m.NLink, rel)
			}
			if first, ok := hardlinks[key]; ok && canLink {
				if err := os.Link(filepath.Join(dst, filepath.FromSlash(first)), dp); err != nil {
					return nil, nil, phaseErr("INSTALLER-E27", "保留硬链接 "+partNames[role], err,
						"%s -> %s", rel, first)
				}
				h := source.Hashes[first]
				if h == "" {
					return nil, nil, newErr("INSTALLER-E27", "内部错误：硬链接缺少哈希 %s", first)
				}
				source.Hashes[rel] = h
				stats.Links++
			} else {
				h, err := copyOneFile(sp, dp, &doneBytes, reportNow, rel)
				if err != nil {
					return nil, nil, err
				}
				source.Hashes[rel] = h
				if canLink {
					hardlinks[key] = rel
				}
				stats.Files++
				stats.Bytes += m.Size
			}
			if err := applyMetadata(dp, m, role, targetDOSName); err != nil {
				return nil, nil, phaseErr("INSTALLER-E27", "设置属性 "+partNames[role], err, "%s", rel)
			}
		}
		// 目录必须等全部子项创建后再恢复时间/只读等元数据；符号链接没有
		// 后续子项，可立即设置（DOS xattr 使用 L* 版本，作用于链接本身）。
		if m.Kind == kindSymlink || (m.Kind == kindDir && role == roleData) {
			if err := applyMetadata(dp, m, role, targetDOSName); err != nil {
				return nil, nil, phaseErr("INSTALLER-E27", "设置属性 "+partNames[role], err, "%s", rel)
			}
		}
	}
	// 目录时间在全部子项创建后逆序恢复，避免创建子项时改写父目录 mtime。
	for i := len(dirTimes) - 1; i >= 0; i-- {
		m := dirTimes[i]
		dp := filepath.Join(dst, filepath.FromSlash(m.Rel))
		if err := applyMetadata(dp, m, role, targetDOSName); err != nil {
			return nil, nil, phaseErr("INSTALLER-E27", "设置目录时间", err, "%s", m.Rel)
		}
	}
	if role == roleWin && source.DOSAttrName != "" {
		// 根目录不进入 Entries（避免把挂载根的时间/POSIX 权限当成普通目录
		// 项），但其普通 DOS 位仍须在所有子项完成后单独保留。
		if err := applyDOSAttr(dst, targetDOSName, source.RootDOSAttr); err != nil {
			return nil, nil, phaseErr("INSTALLER-E27", "设置根目录 DOS 属性", err, "%s", dst)
		}
	}
	reportNow(true, "复制完成")
	return source, stats, nil
}

func copyOneFile(src, dst string, done *int64, report func(bool, string), rel string) (string, error) {
	in, err := os.Open(src)
	if err != nil {
		return "", phaseErr("INSTALLER-E27", "读取源文件", err, "%s", rel)
	}
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		return "", phaseErr("INSTALLER-E27", "创建目标文件", err, "%s", rel)
	}
	h := sha256.New()
	buf := make([]byte, 1024*1024)
	for {
		n, rerr := in.Read(buf)
		if n > 0 {
			h.Write(buf[:n])
			wn, werr := out.Write(buf[:n])
			if werr != nil {
				out.Close()
				return "", phaseErr("INSTALLER-E28", "写入目标文件", werr, "%s", rel)
			}
			if wn != n {
				out.Close()
				return "", phaseErr("INSTALLER-E28", "写入目标文件", io.ErrShortWrite, "%s", rel)
			}
			*done += int64(n)
			report(false, rel)
		}
		if rerr == io.EOF {
			break
		}
		if rerr != nil {
			out.Close()
			return "", phaseErr("INSTALLER-E27", "读取源文件", rerr, "%s", rel)
		}
	}
	// 不在每个文件上 fsync；每个分区复制结束后统一 sync，兼顾大量小文件。
	if err := out.Close(); err != nil {
		return "", phaseErr("INSTALLER-E28", "关闭目标文件", err, "%s", rel)
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

func applyMetadata(path string, m *fileMeta, role partRole, targetDOSName string) error {
	if role == roleData {
		var err error
		if m.Kind == kindSymlink {
			err = os.Lchown(path, int(m.UID), int(m.GID))
		} else {
			err = os.Chown(path, int(m.UID), int(m.GID))
		}
		if err != nil {
			return err
		}
		if m.Kind != kindSymlink {
			if err := os.Chmod(path, m.Mode.Perm()); err != nil {
				return err
			}
		}
	}
	if m.Kind != kindSymlink {
		at := time.Unix(0, m.ModNS)
		if err := os.Chtimes(path, at, at); err != nil {
			return err
		}
	}
	if role == roleWin && m.DOSAttrName != "" {
		if targetDOSName == "" {
			return fmt.Errorf("目标 NTFS DOS 属性接口缺失")
		}
		if err := applyDOSAttr(path, targetDOSName, m.DOSAttr); err != nil {
			return fmt.Errorf("设置 DOS 属性 0x%x: %w", m.DOSAttr&dosPreserveMask, err)
		}
	}
	return nil
}

func hashFile(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer f.Close()
	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return "", err
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

func timestampEqual(role partRole, a, b int64, kind fileKind) bool {
	if a == b || kind == kindSymlink {
		return true
	}
	if role == roleData {
		return false
	}
	// FAT 的修改时间只有 2 秒精度；NTFS 经不同驱动也可能发生截断。
	// 允许前后一个 FAT 时间单位的取整误差，而不是要求纳秒或整秒相等。
	d := a - b
	if d < 0 {
		d = -d
	}
	return d <= 2*int64(time.Second)
}

func resolveTargetEntry(srcRel string, src *fileMeta, got *treeState) (*fileMeta, error) {
	if dm := got.Entries[srcRel]; dm != nil {
		return dm, nil
	}
	if got.Role != roleData {
		var found *fileMeta
		for actual, candidate := range got.Entries {
			if strings.EqualFold(actual, srcRel) {
				if found != nil {
					return nil, fmt.Errorf("大小写不敏感匹配不唯一: %s", srcRel)
				}
				found = candidate
			}
		}
		if found != nil {
			return found, nil
		}
	}
	return nil, nil
}

func verifyTree(src *treeState, dstRoot string, role partRole, required []string, report progressFunc, base InstallProgress) error {
	got, err := snapshotTree(dstRoot, role)
	if err != nil {
		return phaseErr("INSTALLER-E29", "校验扫描 "+partNames[role], err, "无法扫描目标")
	}
	if role == roleWin && src.DOSAttrName != "" {
		if got.DOSAttrName == "" {
			return newErr("INSTALLER-E29", "校验失败：目标根缺少 NTFS DOS 属性接口")
		}
		if src.RootDOSAttr&dosPreserveMask != got.RootDOSAttr&dosPreserveMask {
			return newErr("INSTALLER-E29", "校验失败：根目录 DOS 属性不同 (src=0x%x dst=0x%x)",
				src.RootDOSAttr&dosPreserveMask, got.RootDOSAttr&dosPreserveMask)
		}
	}
	targetForSource := map[string]*fileMeta{}
	for rel, sm := range src.Entries {
		dm, rerr := resolveTargetEntry(rel, sm, got)
		if rerr != nil {
			return newErr("INSTALLER-E29", "校验失败：%v", rerr)
		}
		if dm == nil {
			return newErr("INSTALLER-E29", "校验失败：缺少 %s", rel)
		}
		targetForSource[rel] = dm
		if dm.Kind != sm.Kind {
			return newErr("INSTALLER-E29", "校验失败：类型不同 %s", rel)
		}
		if sm.Kind == kindRegular && dm.Size != sm.Size {
			return newErr("INSTALLER-E29", "校验失败：大小不同 %s (%d != %d)", rel, dm.Size, sm.Size)
		}
		if sm.Kind == kindSymlink && dm.Link != sm.Link {
			return newErr("INSTALLER-E29", "校验失败：链接目标不同 %s", rel)
		}
		if !timestampEqual(role, sm.ModNS, dm.ModNS, sm.Kind) {
			return newErr("INSTALLER-E29", "校验失败：时间戳不同 %s", rel)
		}
		if role == roleData {
			if dm.UID != sm.UID || dm.GID != sm.GID || dm.Mode.Perm() != sm.Mode.Perm() {
				return newErr("INSTALLER-E29", "校验失败：属主/权限不同 %s", rel)
			}
		}
		if role == roleWin && sm.DOSAttrName != "" {
			if dm.DOSAttrName == "" {
				return newErr("INSTALLER-E29", "校验失败：目标缺少 NTFS DOS 属性接口 %s", rel)
			}
			if sm.DOSAttr&dosPreserveMask != dm.DOSAttr&dosPreserveMask {
				return newErr("INSTALLER-E29", "校验失败：DOS 属性不同 %s (src=0x%x dst=0x%x)",
					rel, sm.DOSAttr&dosPreserveMask, dm.DOSAttr&dosPreserveMask)
			}
		}
	}
	if len(got.Entries) != len(src.Entries) {
		return newErr("INSTALLER-E29", "校验失败：目标多出文件（源 %d，目标 %d）", len(src.Entries), len(got.Entries))
	}

	i := int64(0)
	verifiedBytes := int64(0)
	verifiedTargetInode := map[inodeKey]string{}
	reportProgress := func(rel string) {
		if report == nil || (i%8 != 0 && i != src.Files) {
			return
		}
		p := base
		p.Phase = 2
		p.Partition = partNames[role]
		p.Current = "校验 " + rel
		p.Files, p.FileCount = i, src.Files
		p.Total = src.EntryBytes
		p.Got = verifiedBytes
		p.Written = verifiedBytes
		report(p)
	}
	for rel, sm := range src.Entries {
		if sm.Kind != kindRegular {
			continue
		}
		i++
		verifiedBytes += sm.Size
		dm := targetForSource[rel]
		dkey := inodeKey{dm.Dev, dm.Ino}
		// 同一目标 inode 的多个目录项共享内容；末尾仍对全部源/目标 inode
		// 做双向组映射，因此跳过重复哈希不会跳过链接关系校验。
		if preserveHardlinks(role) {
			if cached := verifiedTargetInode[dkey]; cached != "" {
				if src.Hashes[rel] != "" && cached != src.Hashes[rel] {
					return newErr("INSTALLER-E29", "校验失败：硬链接内容哈希不一致 %s", rel)
				}
				reportProgress(rel)
				continue
			}
		}
		wantHash := src.Hashes[rel]
		if wantHash == "" {
			wantHash, err = hashFile(filepath.Join(src.Root, filepath.FromSlash(rel)))
			if err != nil {
				return phaseErr("INSTALLER-E29", "校验源文件", err, "%s", rel)
			}
		}
		h, err := hashFile(filepath.Join(dstRoot, filepath.FromSlash(dm.Rel)))
		if err != nil {
			return phaseErr("INSTALLER-E29", "校验目标文件", err, "%s", rel)
		}
		if h != wantHash {
			return newErr("INSTALLER-E29", "校验失败：SHA-256 不同 %s", rel)
		}
		if preserveHardlinks(role) {
			verifiedTargetInode[dkey] = h
		}
		reportProgress(rel)
	}

	if preserveHardlinks(role) {
		// 同一源硬链接组在目标必须仍指向同一 inode；不同源组不得被合并。
		srcGroup := map[inodeKey]inodeKey{}
		dstGroup := map[inodeKey]inodeKey{}
		for rel, sm := range src.Entries {
			if sm.Kind != kindRegular {
				continue
			}
			dm := targetForSource[rel]
			if sm.Ino == 0 || dm.Ino == 0 {
				return newErr("INSTALLER-E29", "校验失败：%s 硬链接 inode 不可读", partNames[role])
			}
			sk := inodeKey{sm.Dev, sm.Ino}
			dk := inodeKey{dm.Dev, dm.Ino}
			if prev, ok := srcGroup[sk]; ok && prev != dk {
				return newErr("INSTALLER-E29", "校验失败：硬链接关系未保留 %s", rel)
			}
			if prev, ok := dstGroup[dk]; ok && prev != sk {
				return newErr("INSTALLER-E29", "校验失败：不同文件被错误链接 %s", rel)
			}
			srcGroup[sk] = dk
			dstGroup[dk] = sk
		}
	}
	for _, want := range required {
		found := false
		for rel := range got.Entries {
			if strings.EqualFold(rel, want) {
				found = true
				break
			}
		}
		if !found {
			return newErr("INSTALLER-E29", "校验失败：缺少启动关键文件 %s", want)
		}
	}
	return nil
}

func requiredFiles(role partRole) []string {
	switch role {
	case roleESP:
		return []string{
			"EFI/BOOT/BOOTX64.EFI",
			"boot/utsm.elf",
			"driver/manifest.json",
			"driver/DRIVER.SHA",
			"SYSTEM/DESHAB64/FUCK",
			installManifestPath,
		}
	default:
		return nil
	}
}
