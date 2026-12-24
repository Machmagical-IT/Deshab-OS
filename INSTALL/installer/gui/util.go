// INSTALL/installer/gui/util.go —— cmdline 解析、busybox 调用、格式化工具
package main

import (
	"bytes"
	"fmt"
	"os"
	"os/exec"
	"strings"
)

const busybox = "/bin/busybox"

func busyboxRun(args ...string) (string, error) {
	return commandRun(busybox, args...)
}

func commandRun(name string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	cmd.Env = append(os.Environ(), "PATH=/bin:/sbin:/usr/bin:/usr/sbin")
	out, err := cmd.CombinedOutput()
	return string(out), err
}

func runLogged(phase, code, name string, args ...string) error {
	out, err := commandRun(name, args...)
	out = strings.TrimSpace(out)
	if out != "" {
		for _, line := range strings.Split(out, "\n") {
			logf("[%s] %s: %s", phase, name, line)
		}
	}
	if err != nil {
		return phaseErr(code, phase, err, "%s %s 失败: %s", name, strings.Join(args, " "), lastLine(out))
	}
	return nil
}

func lastLine(s string) string {
	lines := strings.Split(strings.TrimSpace(s), "\n")
	if len(lines) == 0 {
		return "无输出"
	}
	line := strings.TrimSpace(lines[len(lines)-1])
	if line == "" {
		return "无输出"
	}
	if len(line) > 300 {
		line = line[len(line)-300:]
	}
	return line
}

func commandAvailable(name string) bool {
	for _, dir := range strings.Split("/bin:/sbin:/usr/bin:/usr/sbin", ":") {
		if st, err := os.Stat(dir + "/" + name); err == nil && st.Mode()&0111 != 0 {
			return true
		}
	}
	return false
}

func writeTempFile(dir, name, content string) (string, error) {
	path := dir + "/" + name
	if err := os.WriteFile(path, []byte(content), 0600); err != nil {
		return "", err
	}
	return path, nil
}

func commandInput(name, input string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	cmd.Env = append(os.Environ(), "PATH=/bin:/sbin:/usr/bin:/usr/sbin")
	cmd.Stdin = bytes.NewBufferString(input)
	var out bytes.Buffer
	cmd.Stdout = &out
	cmd.Stderr = &out
	err := cmd.Run()
	return out.String(), err
}

func formatSectors(n uint64) string {
	return fmt.Sprintf("%d sectors (%.2f MiB)", n, float64(n)*512/(1024*1024))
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
