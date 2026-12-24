// INSTALL/installer/gui/main.go —— 图形安装器入口
//
// 退出码约定（供 initramfs 的 /init 判定）：
//
//	0  正常结束（已完成关机流程）
//	3  无法启动图形界面（无 framebuffer / 串口控制台），交给文本安装器
package main

import (
	"fmt"
	"os"
	"time"
)

var startTime = time.Now()

// logf 同时写串口与临时文件，便于 QEMU 自动测试取证。
func logf(format string, args ...any) {
	line := fmt.Sprintf("[installer-gui %6.2fs] "+format+"\n",
		append([]any{time.Since(startTime).Seconds()}, args...)...)
	if f, err := os.OpenFile("/dev/ttyS0", os.O_WRONLY, 0); err == nil {
		_, _ = f.WriteString(line)
		f.Close()
	}
	if f, err := os.OpenFile("/tmp/installer-gui.log", os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0644); err == nil {
		_, _ = f.WriteString(line)
		f.Close()
	}
}

func main() {
	cfg := parseConfig()
	logf("启动: console=%s", cfg.Console)

	if cfg.Core == "text" {
		os.Exit(runTextInstaller(cfg))
	}

	if cfg.Console == "serial" {
		logf("串口控制台模式，转文本安装器")
		os.Exit(3)
	}

	fb, err := OpenFB()
	if err != nil {
		logf("无法初始化 framebuffer: %v", err)
		os.Exit(3)
	}
	fb.EnterGraphics()
	defer fb.Close()

	in := NewInput()
	app := NewApp(fb, in, cfg)
	app.Run()
	logf("界面退出")
	os.Exit(0)
}
