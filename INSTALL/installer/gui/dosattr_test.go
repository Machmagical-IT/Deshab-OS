//go:build linux

package main

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"syscall"
	"testing"
)

func TestMergeDOSAttrPreservesManagedBits(t *testing.T) {
	const (
		readonly  = uint32(0x1)
		hidden    = uint32(0x2)
		system    = uint32(0x4)
		archive   = uint32(0x20)
		directory = uint32(0x10)
		reparse   = uint32(0x400)
		sparse    = uint32(0x200)
	)
	source := readonly | hidden | system | reparse | directory
	target := archive | directory | sparse | reparse
	got := mergeDOSAttr(target, source)
	want := readonly | hidden | system | directory | sparse | reparse
	if got != want {
		t.Fatalf("mergeDOSAttr=0x%x want=0x%x", got, want)
	}
	if got&archive != 0 {
		t.Fatalf("source lacked ARCHIVE but target archive retained: 0x%x", got)
	}
}

func TestExternalNTFSDOSAttr(t *testing.T) {
	src := os.Getenv("DESHAB_DOSATTR_SRC")
	dst := os.Getenv("DESHAB_DOSATTR_DST")
	if src == "" || dst == "" {
		t.Skip("set DESHAB_DOSATTR_SRC and DESHAB_DOSATTR_DST for NTFS integration")
	}
	_, supported, name, err := probeDOSAttr(dst)
	if err != nil || !supported {
		t.Fatalf("target DOS attr probe: supported=%v name=%q err=%v", supported, name, err)
	}
	probe := filepath.Join(dst, ".dosattr-probe")
	original, err := os.OpenFile(probe, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := original.Write([]byte("dosattr")); err != nil {
		t.Fatal(err)
	}
	if err := original.Close(); err != nil {
		t.Fatal(err)
	}
	defer func() {
		if current, err := readDOSAttrNamed(probe, name); err == nil {
			_ = applyDOSAttr(probe, name, current&^fileAttributeReadonly)
		}
		_ = os.Remove(probe)
	}()
	before, err := readDOSAttrNamed(probe, name)
	if err != nil {
		t.Fatal(err)
	}
	want := mergeDOSAttr(before, fileAttributeSystem|fileAttributeHidden|fileAttributeArchive)
	if err := applyDOSAttr(probe, name, want); err != nil {
		t.Fatal(err)
	}
	after, err := readDOSAttrNamed(probe, name)
	if err != nil {
		t.Fatal(err)
	}
	if after&dosPreserveMask != want&dosPreserveMask {
		t.Fatalf("after attr=0x%x want=0x%x", after, want)
	}
	if _, srcSupported, srcName, err := probeDOSAttr(src); err != nil {
		t.Fatal(err)
	} else if srcSupported {
		if _, err := os.Lstat(filepath.Join(src, "Users", "All Users")); err == nil {
			attr, err := readDOSAttrNamed(filepath.Join(src, "Users", "All Users"), srcName)
			if err != nil {
				t.Fatal(err)
			}
			if attr&fileAttributeSystem == 0 {
				t.Fatalf("source All Users lost SYSTEM attr: 0x%x", attr)
			}
		}
	}
	t.Logf("NTFS_DOSATTR_OK name=%s before=0x%x after=0x%x", name, before, after)
}

func TestExternalNTFSCopyTreeDOSAttr(t *testing.T) {
	root := os.Getenv("DESHAB_DOSATTR_DST")
	if root == "" {
		t.Skip("set DESHAB_DOSATTR_DST for NTFS copyTree integration")
	}
	_, supported, name, err := probeDOSAttr(root)
	if err != nil || !supported {
		t.Fatalf("DOS attr probe: supported=%v err=%v", supported, err)
	}
	src := filepath.Join(root, ".dosattr-copy-src")
	dst := filepath.Join(root, ".dosattr-copy-dst")
	_ = os.RemoveAll(src)
	_ = os.RemoveAll(dst)
	if err := os.Mkdir(src, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.Mkdir(dst, 0700); err != nil {
		t.Fatal(err)
	}
	defer os.RemoveAll(src)
	defer os.RemoveAll(dst)

	payload := []byte("IntxLNK\x01\x2f\x00ProgramData")
	sourceAttr := uint32(fileAttributeSystem | fileAttributeArchive)
	realPath := filepath.Join(os.Getenv("DESHAB_DOSATTR_SRC"), "Users", "All Users")
	realUsed := false
	if info, lerr := os.Lstat(realPath); lerr == nil && info.Mode().IsRegular() {
		payload, err = os.ReadFile(realPath)
		if err != nil {
			t.Fatal(err)
		}
		_, srcSupported, srcName, perr := probeDOSAttr(filepath.Dir(realPath))
		if perr != nil || !srcSupported {
			t.Fatalf("real All Users attr probe: supported=%v err=%v", srcSupported, perr)
		}
		sourceAttr, err = readDOSAttrNamed(realPath, srcName)
		if err != nil {
			t.Fatal(err)
		}
		realUsed = true
	}
	file := filepath.Join(src, "All Users")
	if err := os.WriteFile(file, payload, 0600); err != nil {
		t.Fatal(err)
	}
	attr, err := readDOSAttrNamed(file, name)
	if err != nil {
		t.Fatal(err)
	}
	if err := applyDOSAttr(file, name, mergeDOSAttr(attr, sourceAttr)); err != nil {
		t.Fatal(err)
	}
	rootAttr, err := readDOSAttrNamed(src, name)
	if err != nil {
		t.Fatal(err)
	}
	if err := applyDOSAttr(src, name, mergeDOSAttr(rootAttr, fileAttributeHidden)); err != nil {
		t.Fatal(err)
	}
	symlinkUsed := false
	linkPath := filepath.Join(src, "link")
	if serr := os.Symlink("All Users", linkPath); serr == nil {
		linkAttr, lerr := readDOSAttrNamed(linkPath, name)
		if lerr != nil {
			t.Fatalf("read symlink DOS attr: %v", lerr)
		}
		if err := applyDOSAttr(linkPath, name, mergeDOSAttr(linkAttr, fileAttributeSystem)); err != nil {
			t.Fatalf("set symlink DOS attr: %v", err)
		}
		symlinkUsed = true
	} else if !errors.Is(serr, syscall.EPERM) && !errors.Is(serr, syscall.EOPNOTSUPP) && !errors.Is(serr, syscall.ENOSYS) {
		t.Fatalf("create NTFS symlink fixture: %v", serr)
	}
	if _, _, err := copyTree(src, dst, roleWin, nil, InstallProgress{}); err != nil {
		t.Fatalf("copyTree: %v", err)
	}
	out := filepath.Join(dst, "All Users")
	got, err := readDOSAttrNamed(out, name)
	if err != nil {
		t.Fatal(err)
	}
	want, err := readDOSAttrNamed(file, name)
	if err != nil {
		t.Fatal(err)
	}
	if got&dosPreserveMask != want&dosPreserveMask {
		t.Fatalf("copied attr=0x%x want=0x%x", got, want)
	}
	copiedPayload, err := os.ReadFile(out)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(copiedPayload, payload) {
		t.Fatalf("copied payload differs: %d bytes", len(copiedPayload))
	}
	srcRoot, err := readDOSAttrNamed(src, name)
	if err != nil {
		t.Fatal(err)
	}
	dstRoot, err := readDOSAttrNamed(dst, name)
	if err != nil {
		t.Fatal(err)
	}
	if srcRoot&dosPreserveMask != dstRoot&dosPreserveMask {
		t.Fatalf("root attr=0x%x want=0x%x", dstRoot, srcRoot)
	}
	if symlinkUsed {
		srcLink, lerr := readDOSAttrNamed(linkPath, name)
		if lerr != nil {
			t.Fatal(lerr)
		}
		dstLink, lerr := readDOSAttrNamed(filepath.Join(dst, "link"), name)
		if lerr != nil {
			t.Fatal(lerr)
		}
		if srcLink&dosPreserveMask != dstLink&dosPreserveMask {
			t.Fatalf("symlink attr=0x%x want=0x%x", dstLink, srcLink)
		}
	}
	if err := verifyTree(mustSnapshot(t, src, roleWin), dst, roleWin, nil, nil, InstallProgress{}); err != nil {
		t.Fatalf("verifyTree: %v", err)
	}
	t.Logf("NTFS_COPYTREE_DOSATTR_OK real_all_users=%v bytes=%d src=0x%x dst=0x%x root=0x%x/0x%x symlink=%v",
		realUsed, len(payload), want, got, srcRoot, dstRoot, symlinkUsed)
}

func mustSnapshot(t *testing.T, root string, role partRole) *treeState {
	t.Helper()
	st, err := snapshotTree(root, role)
	if err != nil {
		t.Fatal(err)
	}
	return st
}

func TestDOSAttrRoundTripNames(t *testing.T) {
	cases := []struct {
		name string
		attr uint32
	}{
		{"system.ntfs_attrib", 0x24},
		{"system.ntfs_attrib_be", 0x20000000},
		{"system.dos_attrib", 0x27},
	}
	for _, tc := range cases {
		data, err := encodeDOSAttr(tc.name, tc.attr)
		if err != nil {
			t.Fatalf("%s encode: %v", tc.name, err)
		}
		got, err := decodeDOSAttr(tc.name, data)
		if err != nil {
			t.Fatalf("%s decode: %v", tc.name, err)
		}
		if got != tc.attr {
			t.Fatalf("%s roundtrip=0x%x want=0x%x", tc.name, got, tc.attr)
		}
	}
}
