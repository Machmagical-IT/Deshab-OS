// INSTALL/installer/gui/install.go —— GUI/文本共用的文件化安装编排
package main

import (
	"fmt"
	"os"
	"path/filepath"
)

// InstallOptions 是一次已经过用户确认的安装。Expected 必须来自确认页，
// 安装核心会在写盘前重新核对设备身份和容量。
type InstallOptions struct {
	Source   SrcFile
	Expected Disk
	Progress progressFunc
	// WorkRoot 仅用于测试；空值使用 /tmp/deshab-install。
	WorkRoot string
}

func progressNoop(InstallProgress) {}

// PrepareLayout 只读解析源 GPT，供确认页显示。它不挂载、不写目标。
func PrepareLayout(src SrcFile, targetBytes int64) (*ImageLayout, *TargetLayout, error) {
	f, err := os.Open(src.Path)
	if err != nil {
		return nil, nil, phaseErr("INSTALLER-E19", "源解析", err, "打开镜像失败")
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return nil, nil, phaseErr("INSTALLER-E19", "源解析", err, "读取镜像大小失败")
	}
	size := src.Size
	if size <= 0 {
		size = effectiveSourceSize(src, st)
	}
	layout, err := ParseGPT(f, size)
	if err != nil {
		return nil, nil, phaseErr("INSTALLER-E20", "源 GPT", err, "只接受完整 Deshab 三分区镜像")
	}
	if targetBytes <= 0 {
		return layout, nil, nil
	}
	target, err := ComputeTargetLayout(layout, uint64(targetBytes)/512)
	if err != nil {
		return layout, nil, phaseErr("INSTALLER-E30", "计算分区比例", err, "目标容量或比例不受支持")
	}
	return layout, target, nil
}

func installFiles(opts InstallOptions) error {
	report := opts.Progress
	if report == nil {
		report = progressNoop
	}
	// 同盘保护必须先于源 GPT/文件系统解析：即使源镜像已损坏，手动输入
	// 源盘作为目标也应明确返回 E06，而不是进入解析或后续写路径。
	if targetSourceDisk(opts.Source) == opts.Expected.Name || mountedSourceDisks()[opts.Expected.Name] {
		return newErr("INSTALLER-E06", "拒绝写入提供镜像的源磁盘或安装介质 /dev/%s", opts.Expected.Name)
	}

	workRoot := opts.WorkRoot
	if workRoot == "" {
		workRoot = "/tmp/deshab-install"
	}
	if err := os.MkdirAll(workRoot, 0700); err != nil {
		return phaseErr("INSTALLER-E21", "准备内存目录", err, "%s", workRoot)
	}
	for i := 1; i <= 3; i++ {
		_ = os.MkdirAll(filepath.Join(workRoot, fmt.Sprintf("source%d", i)), 0700)
		_ = os.MkdirAll(filepath.Join(workRoot, fmt.Sprintf("target%d", i)), 0700)
	}

	target, sectors, err := validateTarget(opts.Source, opts.Expected)
	if err != nil {
		return err
	}
	logf("安装目标复查: /dev/%s sectors=%d model=%s serial=%s dev=%s",
		target.Name, sectors, target.Model, target.Serial, target.DevID)

	report(InstallProgress{Name: opts.Source.Name, Phase: 0, Current: "只读解析源镜像"})
	src, err := openSource(opts.Source, workRoot)
	if err != nil {
		return err
	}
	defer src.Close()

	layout, err := ComputeTargetLayout(src.Layout, sectors)
	if err != nil {
		return phaseErr("INSTALLER-E30", "计算分区比例", err, "无法生成目标布局")
	}
	for role := roleESP; role < roleCount; role++ {
		p := layout.Parts[role]
		logf("目标布局 %s start=%d sectors=%d end=%d type=%s partguid=%s",
			p.Name, p.Start, p.Sectors, p.Start+p.Sectors-1, p.TypeGUID, p.PartGUID)
	}
	report(InstallProgress{Name: opts.Source.Name, Phase: 0, Current: "检查源内容容量"})
	if err := checkSourceCapacity(src, layout); err != nil {
		return err
	}

	base := InstallProgress{Name: opts.Source.Name}
	// 源树扫描/容量预检可能耗时；写 GPT 前立即重新核对同一设备，防止
	// 确认后发生同容量换盘、USB 重枚举或设备号变化。
	target, _, err = validateTarget(opts.Source, opts.Expected)
	if err != nil {
		return err
	}
	report(InstallProgress{Name: opts.Source.Name, Phase: 0, Current: "写入 GPT 并格式化"})
	dst, err := prepareTarget("/dev/"+target.Name, layout, workRoot)
	if err != nil {
		return err
	}
	defer dst.Close()

	for role := roleESP; role < roleCount; role++ {
		select {
		default:
		}
		report(InstallProgress{Name: opts.Source.Name, Phase: 0, Partition: partNames[role],
			Current: "挂载源和目标"})
		if err := dst.mount(role, false); err != nil {
			return err
		}
		sourceRoot := src.partPath(role)
		targetRoot := dst.partPath(role)
		state, stats, err := copyTree(sourceRoot, targetRoot, role, report, base)
		if err != nil {
			return err
		}
		logf("复制完成 %s files=%d bytes=%d hardlinks=%d dirs=%d",
			partNames[role], stats.Files, stats.Bytes, stats.Links, stats.Dirs)

		report(InstallProgress{Name: opts.Source.Name, Phase: 2, Partition: partNames[role],
			Total: state.Bytes, FileCount: state.Files, Current: "同步并重新挂载校验"})
		if out, err := commandRun("sync"); err != nil {
			return phaseErr("INSTALLER-E28", "同步 "+partNames[role], err, "sync 失败: %s", lastLine(out))
		}
		if err := dst.unmount(role); err != nil {
			return err
		}
		if err := dst.mount(role, true); err != nil {
			return err
		}
		if err := verifyTree(state, targetRoot, role, requiredFiles(role), report, base); err != nil {
			return err
		}
		logf("校验通过 %s entries=%d regular=%d bytes=%d",
			partNames[role], len(state.Entries), state.Files, state.Bytes)
		if err := dst.unmount(role); err != nil {
			return err
		}
	}
	report(InstallProgress{Name: opts.Source.Name, Phase: 3, Current: "安装完成"})
	return nil
}
