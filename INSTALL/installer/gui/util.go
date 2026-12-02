// INSTALL/installer/gui/util.go —— cmdline 解析、busybox 调用、格式化工具
package main

import (
	"os"
	"os/exec"
	"strings"
)

const busybox = "/bin/busybox"

func busyboxRun(args ...string) (string, error) {
	cmd := exec.Command(busybox, args...)
	cmd.Env = append(os.Environ(), "PATH=/bin:/sbin:/usr/bin:/usr/sbin")
	out, err := cmd.CombinedOutput()
	return string(out), err
}

func cmdlineArg(raw, key string) string {
	for _, f := range strings.Fields(raw) {
		if strings.HasPrefix(f, key+"=") {
			return strings.TrimPrefix(f, key+"=")
		}
	}
	return ""
}

func removeQuiet(path string) {
	_ = os.Remove(path)
}

// diskSizeGiB 已并入 fmtBytes 自适应单位，保留别名便于日志阅读。
func diskSizeGiB(n int64) string { return fmtBytes(n) }
