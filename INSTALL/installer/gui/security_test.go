package main

import (
	"encoding/hex"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestValidateManifestRequiresNoGrowDeclaration(t *testing.T) {
	oldLock := requiredFirstInitSHA256
	defer func() { requiredFirstInitSHA256 = oldLock }()
	root := t.TempDir()
	s := &SourceImage{mounts: [roleCount]sourceMount{}}
	s.mounts[roleESP].dir = root
	path := filepath.Join(root, installManifestPath)
	driver := filepath.Join(root, filepath.FromSlash(firstInitDriverPath))
	if err := os.MkdirAll(filepath.Dir(driver), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(driver, []byte("approved-firstinit"), 0644); err != nil {
		t.Fatal(err)
	}
	driverHash, err := hashFile(driver)
	if err != nil {
		t.Fatal(err)
	}
	requiredFirstInitSHA256 = driverHash
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		t.Fatal(err)
	}
	if err := s.validateManifest(); err == nil {
		t.Fatal("missing manifest must be rejected")
	}
	base := "format=1\nprovisioning=file-copy\next4_uuid=" + ext4FixedUUID +
		"\nfirstinit_sha256=" + driverHash + "\n"
	for _, tc := range []struct {
		name string
		body string
	}{
		{"grow enabled", base + "firstinit_disk_grow=1\n"},
		{"missing grow", base},
		{"wrong format", "format=2\nprovisioning=file-copy\nfirstinit_disk_grow=0\n"},
		{"dd provisioning", "format=1\nprovisioning=whole-dd\nfirstinit_disk_grow=0\n"},
		{"missing ext4 uuid", "format=1\nprovisioning=file-copy\nfirstinit_disk_grow=0\n"},
		{"wrong ext4 uuid", "format=1\nprovisioning=file-copy\nfirstinit_disk_grow=0\next4_uuid=wrong\n"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			if err := os.WriteFile(path, []byte(tc.body), 0644); err != nil {
				t.Fatal(err)
			}
			if err := s.validateManifest(); err == nil {
				t.Fatalf("%s must be rejected", tc.name)
			}
		})
	}
	writeFirstInitMetadata(t, root, firstInitDriverPath, driverHash, driverHash)
	if err := os.WriteFile(path, []byte(base+"firstinit_disk_grow=0\n"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := s.validateManifest(); err != nil {
		t.Fatalf("valid manifest rejected: %v", err)
	}
	if err := os.WriteFile(driver, []byte("stale-growing-firstinit"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := s.validateManifest(); err == nil {
		t.Fatal("driver hash different from manifest/lock must be rejected")
	}
}

func writeFirstInitMetadata(t *testing.T, root, loadPath, actualSHA, listedSHA string) {
	t.Helper()
	manifest := `{"schema":"deshab.driver.manifest.v1","stages":[{"id":4,"drivers":[{"name":"firstinit","path":"` +
		loadPath + `"}]}]}`
	manifestFile := filepath.Join(root, filepath.FromSlash(driverManifestPath))
	shaFile := filepath.Join(root, filepath.FromSlash(driverSHAPath))
	if err := os.MkdirAll(filepath.Dir(manifestFile), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Dir(shaFile), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(manifestFile, []byte(manifest), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(shaFile, []byte(listedSHA+"  "+loadPath+"\n"+actualSHA+"  "+firstInitDriverPath+"\n"), 0644); err != nil {
		t.Fatal(err)
	}
}

func TestFirstInitLockBindsManifestLoadPath(t *testing.T) {
	oldLock := requiredFirstInitSHA256
	defer func() { requiredFirstInitSHA256 = oldLock }()
	root := t.TempDir()
	approvedPath := filepath.Join(root, filepath.FromSlash(firstInitDriverPath))
	if err := os.MkdirAll(filepath.Dir(approvedPath), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(approvedPath, []byte("approved"), 0644); err != nil {
		t.Fatal(err)
	}
	approvedHash, err := hashFile(approvedPath)
	if err != nil {
		t.Fatal(err)
	}
	requiredFirstInitSHA256 = approvedHash
	oldRel := "driver/old/grow.drv"
	oldPath := filepath.Join(root, filepath.FromSlash(oldRel))
	if err := os.MkdirAll(filepath.Dir(oldPath), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(oldPath, []byte("old-growing"), 0644); err != nil {
		t.Fatal(err)
	}
	oldHash, err := hashFile(oldPath)
	if err != nil {
		t.Fatal(err)
	}
	writeFirstInitMetadata(t, root, oldRel, approvedHash, oldHash)
	if _, err := validateFirstInitLoadPath(root, approvedHash); err == nil {
		t.Fatal("manifest loads stale driver while fixed path is approved: must reject")
	}
	if err := os.WriteFile(oldPath, []byte("approved"), 0644); err != nil {
		t.Fatal(err)
	}
	if _, err := validateFirstInitLoadPath(root, approvedHash); err == nil {
		t.Fatal("DRIVER.SHA still names stale hash: must reject")
	}
	writeFirstInitMetadata(t, root, oldRel, approvedHash, approvedHash)
	if _, err := validateFirstInitLoadPath(root, approvedHash); err != nil {
		t.Fatalf("all actual load paths and hashes approved should pass: %v", err)
	}
	writeFirstInitMetadata(t, root, oldRel, approvedHash, approvedHash)
	manifestFile := filepath.Join(root, filepath.FromSlash(driverManifestPath))
	if err := os.WriteFile(manifestFile, []byte(`{"stages":[{"drivers":[{"name":"shell","path":"driver/session/shell.drv"}]}]}`), 0644); err != nil {
		t.Fatal(err)
	}
	if _, err := validateFirstInitLoadPath(root, approvedHash); err == nil {
		t.Fatal("manifest without firstinit entry must be rejected")
	}
}

func TestSafeESPPathRejectsTraversal(t *testing.T) {
	for _, bad := range []string{"", "/etc/passwd", "../firstinit.drv", "driver/../../outside.drv", `driver\..\..\outside.drv`} {
		if got, err := safeESPPath(bad); err == nil {
			t.Fatalf("safeESPPath(%q) = %q, want rejection", bad, got)
		}
	}
	got, err := safeESPPath(`driver\session\firstinit.drv`)
	if err != nil || got != "driver/session/firstinit.drv" {
		t.Fatalf("normal path rejected or changed: %q %v", got, err)
	}
}

func TestExt4UUIDAtReadsActualSuperblock(t *testing.T) {
	path := filepath.Join(t.TempDir(), "data.img")
	sb := make([]byte, 2048)
	sb[1024+56], sb[1024+57] = 0x53, 0xef
	raw := strings.ReplaceAll(ext4FixedUUID, "-", "")
	if _, err := hex.Decode(sb[1024+0x68:1024+0x68+16], []byte(raw)); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, sb, 0644); err != nil {
		t.Fatal(err)
	}
	got, err := ext4UUIDAt(path)
	if err != nil || got != ext4FixedUUID {
		t.Fatalf("ext4UUIDAt=%q err=%v want %s", got, err, ext4FixedUUID)
	}
	sb[1024+0x68] ^= 0xff
	if err := os.WriteFile(path, sb, 0644); err != nil {
		t.Fatal(err)
	}
	got, err = ext4UUIDAt(path)
	if err != nil || got == ext4FixedUUID {
		t.Fatalf("modified UUID must be visible: got=%q err=%v", got, err)
	}
	sb[1024+56] = 0
	if err := os.WriteFile(path, sb, 0644); err != nil {
		t.Fatal(err)
	}
	if _, err := ext4UUIDAt(path); err == nil {
		t.Fatal("bad ext4 magic must be rejected")
	}
}

func TestInstallerMediaDetectionFromBlkid(t *testing.T) {
	text := "DEVNAME=/dev/sda1\nLABEL=DESHAB_INSTALL\nTYPE=iso9660\n\n" +
		"DEVNAME=/dev/sdb1\nLABEL=DATA\nTYPE=exfat\n\n" +
		"DEVNAME=/dev/nvme0n1p1\nTYPE=iso9660\n"
	got := installerMediaFromBlkid(text)
	if !got["sda"] || !got["nvme0n1"] {
		t.Fatalf("installer media not excluded: %#v", got)
	}
	if got["sdb"] {
		t.Fatalf("ordinary data disk must not be excluded as installer: %#v", got)
	}
}

func TestPartitionDeviceNaming(t *testing.T) {
	cases := map[string]string{
		"sda":      "/dev/sda1",
		"/dev/vdb": "/dev/vdb2",
		"nvme0n1":  "/dev/nvme0n1p3",
		"loop0":    "/dev/loop0p1",
		"loop12":   "/dev/loop12p3",
		"mmcblk0":  "/dev/mmcblk0p2",
	}
	for base, want := range cases {
		idx := 1
		if want[len(want)-1] == '2' {
			idx = 2
		} else if want[len(want)-1] == '3' {
			idx = 3
		}
		if got := partitionDevice(base, idx); got != want {
			t.Fatalf("partitionDevice(%s,%d)=%s want %s", base, idx, got, want)
		}
	}
	if got := diskOf("/dev/nvme0n1p2"); got != "nvme0n1" {
		t.Fatalf("diskOf nvme=%s", got)
	}
	if got := diskOf("/dev/sda1"); got != "sda" {
		t.Fatalf("diskOf sda=%s", got)
	}
	for input, want := range map[string]string{
		"loop0": "loop0", "loop0p1": "loop0", "loop12p3": "loop12",
		"nvme0n1p2": "nvme0n1", "vdb": "vdb",
	} {
		if got := diskOf(input); got != want {
			t.Fatalf("diskOf(%q)=%q want %q", input, got, want)
		}
	}
}
