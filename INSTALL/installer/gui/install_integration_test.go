package main

import (
	"os"
	"strconv"
	"strings"
	"testing"
)

// TestFullFileInstall 仅由 .build_tmp 中的隔离回环集成脚本显式启用。
// 它绝不自行选择物理磁盘；TARGET 必须是脚本刚创建的 loopN。
func applyTestFirstInitLock() {
	if h := os.Getenv("DESHAB_TEST_FIRSTINIT_SHA256"); h != "" {
		requiredFirstInitSHA256 = h
	}
}

func TestRejectedInstallBeforeWrite(t *testing.T) {
	applyTestFirstInitLock()
	source := os.Getenv("DESHAB_TEST_SOURCE")
	oldSource := os.Getenv("DESHAB_TEST_OLD_SOURCE")
	target := os.Getenv("DESHAB_TEST_TARGET")
	kind := os.Getenv("DESHAB_TEST_NEGATIVE_CASE")
	if source == "" || target == "" || kind == "" {
		t.Skip("set DESHAB_TEST_SOURCE/TARGET/NEGATIVE_CASE to run negative integration")
	}
	if !strings.HasPrefix(target, "loop") {
		t.Fatalf("integration target must be a loop device, got %q", target)
	}
	sectors, err := strconv.ParseUint(strings.TrimSpace(readSys("/sys/block/"+target+"/size")), 10, 64)
	if err != nil {
		t.Fatal(err)
	}
	expected := Disk{Name: target, Size: int64(sectors * 512), DevID: readSys("/sys/block/" + target + "/dev")}
	opts := InstallOptions{
		Source: SrcFile{Name: "negative.img", Path: source}, Expected: expected,
		WorkRoot: "/tmp/deshab-file-install-negative",
		Progress: func(p InstallProgress) {
			if p.Phase == 3 {
				t.Error("rejected install emitted completion progress")
			}
		},
	}
	wantCode := ""
	switch kind {
	case "old-manifest", "stale-firstinit":
		opts.Source.Path = oldSource
		wantCode = "INSTALLER-E22"
	case "source-disk":
		// installFiles 的同盘检查在 validateTarget 之前，因此即使 Expected
		// 容量与这块盘不一致，也必须优先拒绝源盘/目标盘重合。
		opts.Source.Path = "/dev/" + target
		opts.Expected.Name = target
		wantCode = "INSTALLER-E06"
	case "capacity-change":
		opts.Expected.Size += 512
		wantCode = "INSTALLER-E28"
	case "identity-change":
		opts.Expected.DevID = "definitely-not-the-device"
		wantCode = "INSTALLER-E28"
	case "read-only":
		wantCode = "INSTALLER-E28"
	case "too-small":
		if _, _, err := PrepareLayout(opts.Source, opts.Expected.Size); err == nil ||
			!strings.Contains(err.Error(), "INSTALLER-E30") {
			t.Fatalf("PrepareLayout too-small err=%v, want E30", err)
		}
		wantCode = "INSTALLER-E30"
	default:
		t.Fatalf("unknown negative case %q", kind)
	}
	err = installFiles(opts)
	if err == nil {
		t.Fatalf("%s must be rejected", kind)
	}
	if !strings.Contains(err.Error(), wantCode) {
		t.Fatalf("%s returned %v, want %s", kind, err, wantCode)
	}
	t.Logf("%s rejected as expected: %v", kind, err)
}

func TestFullFileInstall(t *testing.T) {
	applyTestFirstInitLock()
	source := os.Getenv("DESHAB_TEST_SOURCE")
	target := os.Getenv("DESHAB_TEST_TARGET")
	if source == "" || target == "" {
		t.Skip("set DESHAB_TEST_SOURCE/TARGET to run loop integration")
	}
	if len(target) < 5 || target[:4] != "loop" {
		t.Fatalf("integration target must be a loop device, got %q", target)
	}
	st, err := os.Stat(source)
	if err != nil {
		t.Fatal(err)
	}
	sectorText, err := os.ReadFile("/sys/block/" + target + "/size")
	if err != nil {
		t.Fatal(err)
	}
	sectors, err := strconv.ParseUint(strings.TrimSpace(string(sectorText)), 10, 64)
	if err != nil {
		t.Fatal(err)
	}
	expected := Disk{
		Name: target, Size: int64(sectors * 512),
		DevID: readSys("/sys/block/" + target + "/dev"),
	}
	err = installFiles(InstallOptions{
		Source:   SrcFile{Name: "integration.img", Path: source, Size: st.Size()},
		Expected: expected,
		WorkRoot: "/tmp/deshab-file-install-test",
		Progress: func(p InstallProgress) {
			t.Logf("phase=%d part=%s files=%d/%d current=%s", p.Phase, p.Partition, p.Files, p.FileCount, p.Current)
		},
	})
	if err != nil {
		t.Fatalf("full file install: %v", err)
	}
}
