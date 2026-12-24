package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

func writeTestFile(t *testing.T, path, content string, mode os.FileMode, at time.Time) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(content), mode); err != nil {
		t.Fatal(err)
	}
	if err := os.Chtimes(path, at, at); err != nil {
		t.Fatal(err)
	}
}

func TestCopyAndVerifyTreePreservesLinks(t *testing.T) {
	root := t.TempDir()
	src := filepath.Join(root, "src")
	dst := filepath.Join(root, "dst")
	if err := os.MkdirAll(src+"/dir/empty", 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(dst, 0700); err != nil {
		t.Fatal(err)
	}
	at := time.Unix(1700000000, 123000000)
	writeTestFile(t, src+"/EFI/BOOT/BOOTX64.EFI", "boot", 0755, at)
	writeTestFile(t, src+"/boot/utsm.elf", "kernel", 0644, at)
	writeTestFile(t, src+"/driver/manifest.json", "{}", 0644, at)
	writeTestFile(t, src+"/driver/DRIVER.SHA", "hash", 0644, at)
	writeTestFile(t, src+"/SYSTEM/DESHAB64/FUCK", "[boot]", 0644, at)
	writeTestFile(t, src+"/SYSTEM/DESHAB64/INSTALLER.CNF", "format=1\nfirstinit_disk_grow=0\nprovisioning=file-copy\n", 0644, at)
	writeTestFile(t, src+"/dir/a.txt", "same-inode", 0640, at)
	if err := os.Link(src+"/dir/a.txt", src+"/dir/hardlink.txt"); err != nil {
		t.Fatal(err)
	}
	writeTestFile(t, src+"/dir/empty.bin", "", 0644, at)
	if err := os.Symlink("a.txt", src+"/dir/link.txt"); err != nil {
		t.Fatal(err)
	}

	state, stats, err := copyTree(src, dst, roleData, nil, InstallProgress{})
	if err != nil {
		t.Fatalf("copyTree: %v", err)
	}
	if stats.Files != 8 || stats.Links != 1 {
		t.Fatalf("stats=%+v want 8 files and 1 hardlink", stats)
	}
	if err := verifyTree(state, dst, roleData, requiredFiles(roleESP), nil, InstallProgress{}); err != nil {
		t.Fatalf("verifyTree: %v", err)
	}
	ai, _ := os.Stat(dst + "/dir/a.txt")
	bi, _ := os.Stat(dst + "/dir/hardlink.txt")
	if os.SameFile(ai, bi) == false {
		t.Fatal("hard links were not preserved")
	}
	if got, err := os.Readlink(dst + "/dir/link.txt"); err != nil || got != "a.txt" {
		t.Fatalf("symlink=%q err=%v", got, err)
	}
}

func TestCopyAndVerifyTreePreservesWinHardlinks(t *testing.T) {
	root := t.TempDir()
	src := filepath.Join(root, "src")
	dst := filepath.Join(root, "dst")
	at := time.Unix(1700000000, 0)
	writeTestFile(t, src+"/Windows/WinSxS/component.dll", "shared", 0644, at)
	if err := os.MkdirAll(src+"/Program Files/App", 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.Link(src+"/Windows/WinSxS/component.dll", src+"/Program Files/App/component.dll"); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(dst, 0700); err != nil {
		t.Fatal(err)
	}
	state, stats, err := copyTree(src, dst, roleWin, nil, InstallProgress{})
	if err != nil {
		t.Fatalf("WIN copyTree: %v", err)
	}
	if stats.Files != 1 || stats.Links != 1 || stats.Bytes != 6 || state.Bytes != 6 {
		t.Fatalf("WIN stats=%+v source bytes=%d; one unique payload expected", stats, state.Bytes)
	}
	if err := verifyTree(state, dst, roleWin, nil, nil, InstallProgress{}); err != nil {
		t.Fatalf("WIN verifyTree: %v", err)
	}
	a, _ := os.Stat(dst + "/Windows/WinSxS/component.dll")
	b, _ := os.Stat(dst + "/Program Files/App/component.dll")
	if !os.SameFile(a, b) {
		t.Fatal("WIN hard links were expanded into separate files")
	}
	// 拆开目标链接后，链接关系校验必须失败，即使内容仍然相同。
	if err := os.Remove(dst + "/Program Files/App/component.dll"); err != nil {
		t.Fatal(err)
	}
	writeTestFile(t, dst+"/Program Files/App/component.dll", "shared", 0644, at)
	if err := verifyTree(state, dst, roleWin, nil, nil, InstallProgress{}); err == nil {
		t.Fatal("expanded WIN hardlink group must fail verification")
	}
}

func TestVerifyTreeDetectsContentAndMissingFile(t *testing.T) {
	root := t.TempDir()
	src := root + "/src"
	dst := root + "/dst"
	writeTestFile(t, src+"/a.txt", "good", 0644, time.Unix(1700000000, 0))
	if err := os.MkdirAll(dst, 0755); err != nil {
		t.Fatal(err)
	}
	state, _, err := copyTree(src, dst, roleData, nil, InstallProgress{})
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(dst+"/a.txt", []byte("bad!"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := verifyTree(state, dst, roleData, nil, nil, InstallProgress{}); err == nil {
		t.Fatal("content mismatch must fail verification")
	}
	if err := os.Remove(dst + "/a.txt"); err != nil {
		t.Fatal(err)
	}
	if err := verifyTree(state, dst, roleData, nil, nil, InstallProgress{}); err == nil {
		t.Fatal("missing file must fail verification")
	}
}

func TestCopyFailureStopsWithoutCompletion(t *testing.T) {
	root := t.TempDir()
	src := root + "/src"
	dst := root + "/dst"
	at := time.Unix(1700000000, 0)
	writeTestFile(t, src+"/a.txt", "source-data", 0644, at)
	// 目标文件位置已是目录，O_EXCL 创建必然失败；root 下也不依赖权限位。
	if err := os.MkdirAll(dst+"/a.txt", 0700); err != nil {
		t.Fatal(err)
	}
	var completed bool
	_, _, err := copyTree(src, dst, roleData, func(p InstallProgress) {
		if p.Phase == 3 {
			completed = true
		}
	}, InstallProgress{})
	if err == nil {
		t.Fatal("unwritable destination must fail")
	}
	if ie, ok := err.(*installError); !ok || (ie.Code != "INSTALLER-E27" && ie.Code != "INSTALLER-E28") {
		t.Fatalf("copy error=%v, want E27/E28", err)
	}
	if completed {
		t.Fatal("copy failure emitted completion")
	}
}

func TestVerifyTreeAllowsFatTimestampGranularity(t *testing.T) {
	root := t.TempDir()
	src := root + "/src"
	dst := root + "/dst"
	writeTestFile(t, src+"/LONGNAME.TXT", "fat", 0644, time.Unix(1700000000, 0))
	if err := os.MkdirAll(dst, 0755); err != nil {
		t.Fatal(err)
	}
	state, _, err := copyTree(src, dst, roleESP, nil, InstallProgress{})
	if err != nil {
		t.Fatal(err)
	}
	// 模拟 FAT 的 2 秒取整和大小写保留差异。
	if err := os.Chtimes(dst+"/LONGNAME.TXT", time.Unix(1700000002, 0), time.Unix(1700000002, 0)); err != nil {
		t.Fatal(err)
	}
	if err := verifyTree(state, dst, roleESP, []string{"LONGNAME.TXT"}, nil, InstallProgress{}); err != nil {
		t.Fatalf("FAT timestamp granularity should be accepted: %v", err)
	}
}
