// INSTALL/installer/gui/source.go —— 镜像源发现、只读挂载与版本门
package main

import (
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

const (
	installManifestPath  = "SYSTEM/DESHAB64/INSTALLER.CNF"
	installFormatVersion = 1
	targetImageName      = "deshab-target.img"
)

// Config 来自内核 cmdline。
type Config struct {
	Console string // serial/text = 转文本安装器
	Core    string // text = 使用命令行文件化安装核心
	Source  string // 可选：显式源 .img 或 /dev/vdX
	Target  string // 可选：显式目标整盘名，仍需 YES
	Yes     bool   // 仅自动化测试使用；真机交互不默认设置
}

func parseConfig() Config {
	raw, _ := os.ReadFile("/proc/cmdline")
	cmd := string(raw)
	cfg := Config{
		Console: cmdlineArg(cmd, "installer.console"),
		Core:    cmdlineArg(cmd, "installer.mode"),
		Source:  cmdlineArg(cmd, "installer.source"),
		Target:  cmdlineArg(cmd, "installer.target"),
		Yes:     cmdlineArg(cmd, "installer.confirm") == "YES",
	}
	// /init.text 已完成设备选择和大写 YES 确认，通过环境传递本次选择。
	if v := os.Getenv("DESHAB_INSTALL_SOURCE"); v != "" {
		cfg.Source = v
		cfg.Core = "text"
	}
	if v := os.Getenv("DESHAB_INSTALL_TARGET"); v != "" {
		cfg.Target = v
		cfg.Core = "text"
	}
	if os.Getenv("DESHAB_INSTALL_CONFIRM") == "YES" {
		cfg.Yes = true
	}
	return cfg
}

// SrcFile 是一个可安装的镜像源。Name 是宿主机文件名，Path 是 guest 内
// 的普通文件或只读整盘块设备。
type SrcFile struct {
	Name string
	Path string
	Size int64
}

type sourceMount struct {
	role    partRole
	dev     string
	dir     string
	mounted bool
}

// SourceImage 在安装期间持有只读源设备、loop 和三个挂载点。
type SourceImage struct {
	Src     SrcFile
	Layout  *ImageLayout
	loopDev string
	root    string
	mounts  [roleCount]sourceMount
}

func readSerial(base string) string {
	for _, p := range []string{"/serial", "/device/serial"} {
		if s := readSys(base + p); s != "" {
			return s
		}
	}
	return ""
}

func readOnly(base string) bool {
	return readSys(base+"/ro") == "1"
}

func diskBytes(base string) int64 {
	sectors, err := strconv.ParseInt(readSys(base+"/size"), 10, 64)
	if err != nil || sectors <= 0 {
		return 0
	}
	return sectors * 512
}

// listFileSources 扫描 U 盘数据分区（init 挂到 /mnt/usbN）里的 *.img。
func listFileSources() []SrcFile {
	matches, _ := filepath.Glob("/mnt/usb*/*.img")
	var out []SrcFile
	for _, p := range matches {
		st, err := os.Stat(p)
		if err != nil || !st.Mode().IsRegular() || st.Size() <= 0 {
			continue
		}
		out = append(out, SrcFile{Name: filepath.Base(p), Path: p, Size: st.Size()})
	}
	return out
}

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
	out = append(out, listFileSources()...)
	return out, nil
}

func effectiveSourceSize(src SrcFile, st os.FileInfo) int64 {
	if src.Size > 0 {
		return src.Size
	}
	if strings.HasPrefix(src.Path, "/dev/") {
		if n := diskBytes("/sys/block/" + diskOf(src.Path)); n > 0 {
			return n
		}
	}
	return st.Size()
}

func (s *SourceImage) partPath(role partRole) string {
	return s.mounts[role].dir
}

func mountOptionsFor(role partRole) (fstype string, opts string) {
	switch role {
	case roleESP:
		return "vfat", "ro,nosuid,nodev,noexec,iocharset=utf8,fmask=022,dmask=022"
	case roleData:
		// noload 阻止 ext4 回放/恢复写入；只读挂载绝不修改源镜像。
		return "ext4", "ro,nosuid,nodev,noexec,noload"
	default:
		return "ntfs3", "ro,nosuid,nodev,noexec"
	}
}

// ext4UUIDAt 直接读取 ext4 超级块 UUID（偏移 0x68），不依赖挂载或 blkid。
// 调用点位于任何目标写入之前，避免清单文本与真实 DATA 分区不一致。
func ext4UUIDAt(dev string) (string, error) {
	f, err := os.Open(dev)
	if err != nil {
		return "", err
	}
	defer f.Close()
	var sb [1024]byte
	if _, err := f.ReadAt(sb[:], 1024); err != nil && err != io.EOF {
		return "", err
	}
	if sb[56] != 0x53 || sb[57] != 0xef { // s_magic = 0xEF53，小端
		return "", fmt.Errorf("ext4 超级块魔数错误: %02x%02x", sb[57], sb[56])
	}
	raw := sb[0x68 : 0x68+16]
	h := hex.EncodeToString(raw)
	return h[0:8] + "-" + h[8:12] + "-" + h[12:16] + "-" + h[16:20] + "-" + h[20:32], nil
}

func openSource(src SrcFile, workRoot string) (_ *SourceImage, retErr error) {
	if src.Path == "" {
		return nil, newErr("INSTALLER-E18", "源镜像路径为空")
	}
	if st, err := os.Stat(src.Path); err != nil {
		return nil, phaseErr("INSTALLER-E19", "源解析", err, "无法访问 %s", src.Path)
	} else if src.Size <= 0 {
		src.Size = effectiveSourceSize(src, st)
	}
	s := &SourceImage{Src: src, root: workRoot}
	defer func() {
		if retErr != nil {
			s.Close()
		}
	}()

	readerPath := src.Path
	if !strings.HasPrefix(src.Path, "/dev/") {
		if !commandAvailable("losetup") {
			return nil, newErr("INSTALLER-E20", "缺少只读 loop 工具 losetup")
		}
		out, err := commandRun("losetup", "--find", "--show", "--read-only", "--partscan", src.Path)
		if err != nil {
			return nil, phaseErr("INSTALLER-E19", "源解析", err, "只读绑定镜像失败: %s", lastLine(out))
		}
		s.loopDev = strings.TrimSpace(out)
		readerPath = s.loopDev
	}
	f, err := os.Open(readerPath)
	if err != nil {
		return nil, phaseErr("INSTALLER-E19", "源解析", err, "打开源磁盘失败")
	}
	layout, perr := ParseGPT(f, src.Size)
	f.Close()
	if perr != nil {
		return nil, phaseErr("INSTALLER-E20", "源 GPT", perr, "只接受完整的 Deshab 三分区镜像")
	}
	s.Layout = layout
	for role := roleESP; role < roleCount; role++ {
		dev := partitionDevice(readerPath, layout.Parts[role].Index)
		// 某些内核需要 partx 重读分区；只读操作不会写源文件系统。
		if _, err := os.Stat(dev); err != nil && commandAvailable("partx") {
			_, _ = commandRun("partx", "--add", readerPath)
		}
		if _, err := os.Stat(dev); err != nil {
			return nil, phaseErr("INSTALLER-E20", "源分区", err, "源分区节点缺失: %s", dev)
		}
		if role == roleData {
			gotUUID, uerr := ext4UUIDAt(dev)
			if uerr != nil {
				return nil, phaseErr("INSTALLER-E22", "镜像 ext4 UUID", uerr, "读取源 DATA 超级块失败")
			}
			if gotUUID != ext4FixedUUID {
				return nil, newErr("INSTALLER-E22", "源 DATA 实际 ext4 UUID=%s，要求 %s", gotUUID, ext4FixedUUID)
			}
			logf("源 ext4 UUID=%s", gotUUID)
		}
		dir := fmt.Sprintf("%s/source%d", workRoot, role+1)
		if err := os.MkdirAll(dir, 0700); err != nil {
			return nil, phaseErr("INSTALLER-E21", "源挂载", err, "创建挂载点失败")
		}
		fs, opts := mountOptionsFor(role)
		out, merr := commandRun("mount", "-t", fs, "-o", opts, dev, dir)
		if merr != nil && role == roleWin {
			// 某些内核只有 ntfs-3g/FUSE；仍保持只读。
			fs, opts = "ntfs-3g", "ro,nosuid,nodev,noexec"
			out, merr = commandRun("mount", "-t", fs, "-o", opts, dev, dir)
		}
		if merr != nil {
			return nil, phaseErr("INSTALLER-E21", "源挂载", merr, "只读挂载 %s 失败: %s", partNames[role], lastLine(out))
		}
		logf("源挂载 %s dev=%s fs=%s opts=%s", partNames[role], dev, fs, opts)
		mounts, rerr := os.ReadFile("/proc/mounts")
		if rerr != nil {
			return nil, phaseErr("INSTALLER-E20", "读取 /proc/mounts", rerr, "无法证实源为只读")
		}
		verifiedRO := false
		for _, line := range strings.Split(string(mounts), "\n") {
			f := strings.Fields(line)
			if len(f) >= 4 && f[0] == dev && f[1] == dir {
				logf("源 /proc/mounts %s", line)
				if !strings.Contains(f[3], "ro") {
					_, _ = commandRun("umount", dir)
					return nil, newErr("INSTALLER-E20", "%s 源挂载不是只读: %s", partNames[role], f[3])
				}
				verifiedRO = true
			}
		}
		if !verifiedRO {
			return nil, newErr("INSTALLER-E20", "%s 未在 /proc/mounts 找到挂载项，无法证实源为只读", partNames[role])
		}
		s.mounts[role] = sourceMount{role: role, dev: dev, dir: dir, mounted: true}
	}
	if err := s.validateManifest(); err != nil {
		return nil, err
	}
	return s, nil
}

func (s *SourceImage) validateManifest() error {
	path := filepath.Join(s.partPath(roleESP), filepath.FromSlash(installManifestPath))
	raw, err := os.ReadFile(path)
	if err != nil {
		return phaseErr("INSTALLER-E22", "镜像版本门", err,
			"旧镜像缺少 %s；请使用包含“首次启动不扩盘”的新镜像", installManifestPath)
	}
	values := map[string]string{}
	for _, line := range strings.Split(string(raw), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") || strings.HasPrefix(line, ";") {
			continue
		}
		if k, v, ok := strings.Cut(line, "="); ok {
			values[strings.TrimSpace(k)] = strings.TrimSpace(v)
		}
	}
	if values["format"] != strconv.Itoa(installFormatVersion) {
		return newErr("INSTALLER-E22", "不支持的镜像安装格式: format=%q，需要 %d",
			values["format"], installFormatVersion)
	}
	if values["firstinit_disk_grow"] != "0" {
		return newErr("INSTALLER-E22", "镜像未声明 firstinit_disk_grow=0，拒绝安装可能再次扩盘的旧系统")
	}
	if values["provisioning"] != "file-copy" {
		return newErr("INSTALLER-E22", "镜像未声明 provisioning=file-copy")
	}
	if got := values["ext4_uuid"]; got != ext4FixedUUID {
		return newErr("INSTALLER-E22", "镜像 ext4 UUID=%q 与 Deshab 契约 %s 不符", got, ext4FixedUUID)
	}
	if got := values["firstinit_sha256"]; got != requiredFirstInitSHA256 {
		return newErr("INSTALLER-E22", "镜像 firstinit_sha256 缺失或不是已批准的无扩盘构建")
	}
	verifiedPaths, err := validateFirstInitLoadPath(s.partPath(roleESP), requiredFirstInitSHA256)
	if err != nil {
		return phaseErr("INSTALLER-E22", "镜像 FirstInit 加载路径核验", err,
			"拒绝 manifest/DRIVER.SHA 可能加载旧扩盘驱动的镜像")
	}
	logf("FirstInit 无扩盘构建 SHA-256=%s paths=%s", requiredFirstInitSHA256, strings.Join(verifiedPaths, ","))
	return nil
}

func (s *SourceImage) Close() {
	for role := roleCount - 1; ; role-- {
		if s.mounts[role].mounted {
			if out, err := commandRun("umount", s.mounts[role].dir); err != nil {
				logf("卸载源 %s 失败: %v %s", partNames[role], err, lastLine(out))
			} else {
				s.mounts[role].mounted = false
			}
		}
		if role == 0 {
			break
		}
	}
	if s.loopDev != "" {
		if out, err := commandRun("losetup", "-d", s.loopDev); err != nil {
			logf("释放源 loop %s 失败: %v %s", s.loopDev, err, lastLine(out))
		}
		s.loopDev = ""
	}
}
