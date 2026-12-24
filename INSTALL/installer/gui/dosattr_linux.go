// INSTALL/installer/gui/dosattr_linux.go —— NTFS DOS 属性保留
package main

import (
	"encoding/binary"
	"errors"
	"fmt"
	"runtime"
	"syscall"
	"unsafe"
)

const (
	fileAttributeReadonly        = 0x00000001
	fileAttributeHidden          = 0x00000002
	fileAttributeSystem          = 0x00000004
	fileAttributeArchive         = 0x00000020
	fileAttributeTemporary       = 0x00000100
	fileAttributeNotContentIndex = 0x00002000
)

var dosAttrNames = []string{
	"system.ntfs_attrib",
	"system.ntfs_attrib_be",
	"system.dos_attrib",
}

func xattrUnsupported(err error) bool {
	return errors.Is(err, syscall.ENOTSUP) ||
		errors.Is(err, syscall.EOPNOTSUPP) ||
		errors.Is(err, syscall.ENOSYS)
}

func lgetxattrRaw(path, name string) ([]byte, error) {
	pathPtr, err := syscall.BytePtrFromString(path)
	if err != nil {
		return nil, err
	}
	namePtr, err := syscall.BytePtrFromString(name)
	if err != nil {
		return nil, err
	}
	buf := make([]byte, 16)
	n, _, errno := syscall.Syscall6(
		syscall.SYS_LGETXATTR,
		uintptr(unsafe.Pointer(pathPtr)),
		uintptr(unsafe.Pointer(namePtr)),
		uintptr(unsafe.Pointer(&buf[0])),
		uintptr(len(buf)),
		0, 0,
	)
	runtime.KeepAlive(pathPtr)
	runtime.KeepAlive(namePtr)
	if errno != 0 {
		return nil, errno
	}
	return buf[:int(n)], nil
}

func lsetxattrRaw(path, name string, value []byte) error {
	pathPtr, err := syscall.BytePtrFromString(path)
	if err != nil {
		return err
	}
	namePtr, err := syscall.BytePtrFromString(name)
	if err != nil {
		return err
	}
	var dataPtr uintptr
	if len(value) != 0 {
		dataPtr = uintptr(unsafe.Pointer(&value[0]))
	}
	_, _, errno := syscall.Syscall6(
		syscall.SYS_LSETXATTR,
		uintptr(unsafe.Pointer(pathPtr)),
		uintptr(unsafe.Pointer(namePtr)),
		dataPtr,
		uintptr(len(value)),
		0, 0,
	)
	runtime.KeepAlive(pathPtr)
	runtime.KeepAlive(namePtr)
	runtime.KeepAlive(value)
	if errno != 0 {
		return errno
	}
	return nil
}

func decodeDOSAttr(name string, data []byte) (uint32, error) {
	if name == "system.dos_attrib" {
		if len(data) != 1 {
			return 0, fmt.Errorf("dos_attrib 长度异常: %d", len(data))
		}
		return uint32(data[0]), nil
	}
	if len(data) != 4 {
		return 0, fmt.Errorf("%s 长度异常: %d", name, len(data))
	}
	if name == "system.ntfs_attrib_be" {
		return binary.BigEndian.Uint32(data), nil
	}
	return binary.LittleEndian.Uint32(data), nil
}

func encodeDOSAttr(name string, attr uint32) ([]byte, error) {
	if name == "system.dos_attrib" {
		if attr > 0xff {
			return nil, fmt.Errorf("dos_attrib 无法表示属性 0x%x", attr)
		}
		return []byte{byte(attr)}, nil
	}
	data := make([]byte, 4)
	if name == "system.ntfs_attrib_be" {
		binary.BigEndian.PutUint32(data, attr)
	} else {
		binary.LittleEndian.PutUint32(data, attr)
	}
	return data, nil
}

func readDOSAttrNamed(path, name string) (uint32, error) {
	data, err := lgetxattrRaw(path, name)
	if err != nil {
		return 0, err
	}
	return decodeDOSAttr(name, data)
}

// probeDOSAttr 检测当前文件系统是否提供 NTFS DOS 属性。普通 Linux 目录
// 返回不支持；NTFS 上读取失败（EIO/EACCES 等）不会被吞掉。
func probeDOSAttr(path string) (uint32, bool, string, error) {
	for _, name := range dosAttrNames {
		attr, err := readDOSAttrNamed(path, name)
		if err == nil {
			return attr, true, name, nil
		}
		if errors.Is(err, syscall.ENODATA) || xattrUnsupported(err) {
			continue
		}
		return 0, false, "", err
	}
	return 0, false, "", nil
}

func mergeDOSAttr(targetAttr, sourceAttr uint32) uint32 {
	return (targetAttr &^ dosPreserveMask) | (sourceAttr & dosPreserveMask)
}

func applyDOSAttr(path, name string, sourceAttr uint32) error {
	current, err := readDOSAttrNamed(path, name)
	if err != nil {
		return err
	}
	merged := mergeDOSAttr(current, sourceAttr)
	data, err := encodeDOSAttr(name, merged)
	if err != nil {
		return err
	}
	return lsetxattrRaw(path, name, data)
}
