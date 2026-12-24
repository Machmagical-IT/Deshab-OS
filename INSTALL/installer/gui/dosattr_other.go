//go:build !linux

// INSTALL/installer/gui/dosattr_other.go —— 非 Linux 开发测试占位
package main

import "fmt"

func probeDOSAttr(path string) (uint32, bool, string, error) {
	return 0, false, "", nil
}

func applyDOSAttr(path, name string, sourceAttr uint32) error {
	return fmt.Errorf("当前平台不支持 NTFS DOS 属性: %s", path)
}

func mergeDOSAttr(targetAttr, sourceAttr uint32) uint32 {
	return targetAttr
}
