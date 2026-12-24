package main

import (
	"os"
	"path/filepath"
	"testing"
)

// TestExternalTreeVerification 是离线验证工装：仅在显式提供源/目标挂载点时运行。
// 它调用与安装器相同的 snapshotTree/verifyTree，不经过任何写路径。
func TestExternalTreeVerification(t *testing.T) {
	srcRoot := os.Getenv("DESHAB_VERIFY_SRC")
	dstRoot := os.Getenv("DESHAB_VERIFY_DST")
	if srcRoot == "" || dstRoot == "" {
		t.Skip("set DESHAB_VERIFY_SRC and DESHAB_VERIFY_DST to run offline verification")
	}
	state, err := snapshotTree(srcRoot, roleWin)
	if err != nil {
		t.Fatalf("snapshot source: %v", err)
	}
	hashed := map[inodeKey]string{}
	for _, rel := range state.Order {
		m := state.Entries[rel]
		if m.Kind != kindRegular {
			continue
		}
		key := inodeKey{m.Dev, m.Ino}
		h := hashed[key]
		if h == "" {
			h, err = hashFile(filepath.Join(srcRoot, filepath.FromSlash(rel)))
			if err != nil {
				t.Fatalf("hash source %s: %v", rel, err)
			}
			hashed[key] = h
		}
		state.Hashes[rel] = h
	}
	last := int64(-1)
	err = verifyTree(state, dstRoot, roleWin, requiredFiles(roleWin), func(p InstallProgress) {
		if p.Files/4096 != last/4096 {
			last = p.Files
			t.Logf("verify progress %d/%d", p.Files, p.FileCount)
		}
	}, InstallProgress{})
	if err != nil {
		t.Fatalf("verify target: %v", err)
	}
	t.Logf("EXTERNAL_VERIFY_OK entries=%d regular=%d unique_bytes=%d", len(state.Entries), state.Files, state.Bytes)
}
