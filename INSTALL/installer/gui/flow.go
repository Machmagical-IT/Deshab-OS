// INSTALL/installer/gui/flow.go —— 安装流程状态机
//
// 流程：发现镜像源磁盘 → 选择镜像 → 选择目标磁盘 → 确认 → 复制写盘 → 关机。
// 全程不联网：镜像由宿主机以只读 virtio-blk 磁盘直通进来。
package main

import (
	"fmt"
	"os"
	"strings"
	"time"
)

type screen int

const (
	scBoot screen = iota
	scSource
	scDisk
	scConfirm
	scInstall
	scDone
	scError
)

// ---------- 后台任务消息 ----------

type msgSource struct {
	files []SrcFile
	err   error
	code  string
}

type msgProgress InstallProgress

type msgInstallDone struct{ err error }

func nowMS() int64 { return time.Now().UnixNano() / int64(time.Millisecond) }

func (a *App) send(m any) {
	select {
	case a.ch <- m:
	default:
		// 进度消息可以丢，状态消息不能丢：阻塞一下
		a.ch <- m
	}
}

// ---------- 主循环 ----------

func (a *App) Run() {
	a.startSource()
	tick := time.NewTicker(150 * time.Millisecond)
	defer tick.Stop()
	for !a.quit {
		select {
		case ev := <-a.in.Events:
			a.onInput(ev)
		case m := <-a.ch:
			a.onMsg(m)
		case <-tick.C:
			a.onTick()
		}
		if a.dirty {
			a.draw()
			a.fb.Present()
			a.dirty = false
		}
	}
}

func (a *App) startSource() {
	a.screen = scSource
	a.srcErr = ""
	a.srcBusy = true
	a.dirty = true
	go func() {
		files, err := listSources()
		if err != nil {
			a.send(msgSource{err: fmt.Errorf("无法枚举镜像磁盘: %w", err), code: "INSTALLER-E17"})
			return
		}
		if len(files) == 0 {
			a.send(msgSource{err: fmt.Errorf("没有发现镜像磁盘（宿主机未把 deshab-*.img 以只读磁盘接入）"),
				code: "INSTALLER-E18"})
			return
		}
		a.send(msgSource{files: files})
	}()
}

func (a *App) startInstall() {
	if a.srcSel < 0 || a.srcSel >= len(a.srcs) {
		a.fail("INSTALLER-E18", "未选择镜像", nil)
		return
	}
	if a.diskSel < 0 || a.diskSel >= len(a.disks) {
		a.fail("INSTALLER-E06", "目标磁盘无效", nil)
		return
	}
	src := a.srcs[a.srcSel]
	target := a.disks[a.diskSel]
	if mountedSourceDisks()[target.Name] || targetSourceDisk(src) == target.Name {
		a.fail("INSTALLER-E06", "拒绝写入正在提供镜像的安装介质", nil)
		return
	}
	a.screen = scInstall
	a.inst = InstallProgress{Name: src.Name}
	a.lastProg = a.inst
	a.lastTime = nowMS()
	a.dirty = true

	go func() {
		err := installFiles(InstallOptions{
			Source: src, Expected: target,
			Progress: func(p InstallProgress) { a.send(msgProgress(p)) },
		})
		a.send(msgInstallDone{err: err})
	}()
}

func (a *App) fail(code, msg string, retry func()) {
	logf("失败 %s: %s", code, msg)
	a.errCode = code
	a.errMsg = msg
	a.errRetry = retry
	a.screen = scError
	a.dirty = true
}

func (a *App) poweroff() {
	if a.quit {
		return
	}
	a.quit = true
	a.fb.LeaveGraphics()
	if _, err := busyboxRun("poweroff", "-f"); err != nil {
		logf("poweroff 失败: %v", err)
	}
	time.Sleep(2 * time.Second)
	os.Exit(0)
}

// ---------- 消息处理 ----------

func (a *App) onMsg(m any) {
	switch v := m.(type) {
	case msgSource:
		a.srcBusy = false
		if v.err != nil {
			logf("镜像源失败: %v", v.err)
			code := v.code
			if code == "" {
				code = "INSTALLER-E17"
			}
			a.srcErr = v.err.Error()
			a.fail(code, v.err.Error(), a.startSource)
			return
		}
		logf("发现 %d 个镜像文件", len(v.files))
		for _, f := range v.files {
			logf("镜像 %s %s", f.Name, diskSizeGiB(f.Size))
		}
		a.srcs = v.files
		a.srcSel = 0
		a.dirty = true
	case msgProgress:
		p := InstallProgress(v)
		n := nowMS()
		dt := n - a.lastTime
		if dt > 0 && p.Got > a.lastProg.Got {
			a.instSpeed = (p.Got - a.lastProg.Got) * 1000 / dt
		}
		a.inst = p
		a.lastProg = p
		a.lastTime = n
		a.dirty = true
	case msgInstallDone:
		if v.err != nil {
			logf("安装失败: %v", v.err)
			code := "INSTALLER-E12"
			if ie, ok := v.err.(*installError); ok {
				code = ie.Code
			}
			a.fail(code, v.err.Error(), func() {
				a.confirmBuf = ""
				a.confirmBad = false
				a.screen = scConfirm
				a.dirty = true
			})
			return
		}
		logf("文件化安装与全量校验完成")
		a.screen = scDone
		a.doneDeadline = nowMS() + 15000
		a.dirty = true
	}
}

func (a *App) enterDisk() {
	a.screen = scDisk
	a.disks = listDisks()
	a.diskSel = 0
	a.diskWarn = ""
	for _, d := range a.disks {
		logf("磁盘 %s %s removable=%v model=%s", d.Name, diskSizeGiB(d.Size), d.Removable, d.Model)
	}
	a.dirty = true
}

// ---------- 定时器 ----------

func (a *App) onTick() {
	a.frame++
	a.now = nowMS()

	if a.in.DeviceCount() == 0 {
		if a.noInputSince == 0 {
			a.noInputSince = a.now
		} else if a.now-a.noInputSince > 12000 && a.errCode != "INSTALLER-E14" {
			a.fail("INSTALLER-E14", txtNoIn+" "+txtNoInAlt, nil)
		}
	} else {
		a.noInputSince = 0
	}

	switch a.screen {
	case scBoot, scSource, scInstall:
		a.dirty = true
	case scDisk:
		a.diskScan++
		if a.diskScan >= 10 {
			a.diskScan = 0
			name := ""
			if a.diskSel >= 0 && a.diskSel < len(a.disks) {
				name = a.disks[a.diskSel].Name
			}
			a.disks = listDisks()
			a.diskSel = 0
			for i, d := range a.disks {
				if d.Name == name {
					a.diskSel = i
					break
				}
			}
			a.dirty = true
		}
	case scDone:
		if a.doneDeadline > 0 {
			rem := (a.doneDeadline - a.now + 999) / 1000
			if rem < 0 {
				rem = 0
			}
			if int(rem) != a.doneCount {
				a.doneCount = int(rem)
				a.dirty = true
			}
			if a.now >= a.doneDeadline {
				a.poweroff()
			}
		}
	}
}

// ---------- 输入 ----------

func (a *App) onInput(ev Event) {
	switch ev.Kind {
	case evMouseMove:
		a.mouseX += ev.DX
		a.mouseY += ev.DY
		a.mouseX, a.mouseY = a.fb.Clamp(a.mouseX, a.mouseY)
		a.dirty = true
	case evMouseButton:
		if ev.Down {
			a.mouseDown = true
		} else if a.mouseDown {
			a.mouseDown = false
			a.click(a.mouseX, a.mouseY)
		}
	case evWheel:
		switch a.screen {
		case scSource:
			a.srcSel -= ev.Wheel
			a.clampSrcSel()
			a.dirty = true
		case scDisk:
			a.diskSel -= ev.Wheel
			a.clampDiskSel()
			a.dirty = true
		}
	case evKey:
		if !ev.Down {
			return
		}
		switch ev.Code {
		case keyEsc:
			a.onEsc()
		case keyEnter:
			a.onEnter()
		case keyUp:
			a.onUpDown(-1)
		case keyDown:
			a.onUpDown(1)
		case keyBackspace:
			if a.screen == scConfirm && len(a.confirmBuf) > 0 {
				r := []rune(a.confirmBuf)
				a.confirmBuf = string(r[:len(r)-1])
				a.confirmBad = false
				a.dirty = true
			}
		default:
			if ev.Rune >= 32 && a.screen == scConfirm && len(a.confirmBuf) < 12 {
				a.confirmBuf += string(ev.Rune)
				a.confirmBad = false
				a.dirty = true
			}
		}
	}
}

func (a *App) onEsc() {
	switch a.screen {
	case scConfirm:
		a.screen = scDisk
		a.confirmBuf = ""
		a.confirmBad = false
		a.dirty = true
	case scDisk:
		a.screen = scSource
		a.dirty = true
	case scError:
		a.poweroff()
	case scInstall, scDone:
		// 安装途中 Esc 不得直接断电；完成页由 Enter 关机。
	default:
		a.poweroff()
	}
}

func (a *App) onEnter() {
	switch a.screen {
	case scSource:
		a.actionNext()
	case scDisk:
		a.actionNext()
	case scConfirm:
		a.actionInstall()
	case scDone:
		a.poweroff()
	case scError:
		if a.errRetry != nil {
			f := a.errRetry
			a.errCode = ""
			a.errMsg = ""
			f()
		}
	}
}

func (a *App) onUpDown(d int) {
	switch a.screen {
	case scSource:
		a.srcSel += d
		a.clampSrcSel()
		a.dirty = true
	case scDisk:
		a.diskSel += d
		a.clampDiskSel()
		a.dirty = true
	case scConfirm:
		a.confirmBad = false
	}
}

func (a *App) clampSrcSel() {
	if len(a.srcs) == 0 {
		a.srcSel = 0
		return
	}
	if a.srcSel < 0 {
		a.srcSel = 0
	}
	if a.srcSel >= len(a.srcs) {
		a.srcSel = len(a.srcs) - 1
	}
}

func (a *App) clampDiskSel() {
	if len(a.disks) == 0 {
		a.diskSel = 0
		return
	}
	if a.diskSel < 0 {
		a.diskSel = 0
	}
	if a.diskSel >= len(a.disks) {
		a.diskSel = len(a.disks) - 1
	}
}

func (a *App) click(x, y int) {
	for _, b := range a.buttons {
		if b.r.In(x, y) {
			a.action(b.id)
			return
		}
	}
}

func (a *App) action(id string) {
	switch {
	case id == "quit":
		a.poweroff()
	case id == "retry-source":
		a.startSource()
	case id == "next-src":
		if !a.srcBusy && len(a.srcs) > 0 {
			a.enterDisk()
		}
	case id == "next-disk":
		a.actionNext()
	case id == "back-disk":
		a.screen = scSource
		a.dirty = true
	case id == "install":
		a.actionInstall()
	case id == "back-confirm":
		a.screen = scDisk
		a.confirmBuf = ""
		a.confirmBad = false
		a.dirty = true
	case id == "poweroff":
		a.poweroff()
	case id == "retry":
		if a.errRetry != nil {
			f := a.errRetry
			a.errCode = ""
			a.errMsg = ""
			f()
		}
	case strings.HasPrefix(id, "srcsel:"):
		var i int
		if _, err := fmt.Sscanf(id, "srcsel:%d", &i); err == nil && i >= 0 && i < len(a.srcs) {
			a.srcSel = i
			a.dirty = true
		}
	case strings.HasPrefix(id, "sel:"):
		var i int
		if _, err := fmt.Sscanf(id, "sel:%d", &i); err == nil && i >= 0 && i < len(a.disks) {
			a.diskSel = i
			a.diskWarn = ""
			a.dirty = true
		}
	}
}

// actionNext 处理"下一步"：镜像页 → 磁盘页；磁盘页 → 确认页。
func (a *App) actionNext() {
	switch a.screen {
	case scSource:
		if a.srcBusy || len(a.srcs) == 0 {
			return
		}
		a.enterDisk()
	case scDisk:
		if len(a.disks) == 0 {
			a.diskWarn = txtDiskEmpty
			a.dirty = true
			return
		}
		a.clampDiskSel()
		src := a.srcs[a.srcSel]
		d := a.disks[a.diskSel]
		_, layout, err := PrepareLayout(src, d.Size)
		if err != nil {
			code := "INSTALLER-E30"
			if ie, ok := err.(*installError); ok {
				code = ie.Code
			}
			a.fail(code, err.Error(), func() { a.screen = scDisk; a.dirty = true })
			return
		}
		a.targetLayout = layout
		a.diskWarn = ""
		a.confirmBuf = ""
		a.confirmBad = false
		a.screen = scConfirm
		logf("DESHAB-LAYOUT-CONFIRM source=%s target=/dev/%s", src.Name, d.Name)
		for role := roleESP; role < roleCount; role++ {
			logf("DESHAB-LAYOUT-CONFIRM %s sectors=%d", partNames[role], layout.Parts[role].Sectors)
		}
		a.dirty = true
	}
}

func (a *App) actionInstall() {
	if a.confirmBuf != "YES" {
		a.confirmBad = true
		a.dirty = true
		return
	}
	logf("开始安装到 /dev/%s", a.disks[a.diskSel].Name)
	a.startInstall()
}
