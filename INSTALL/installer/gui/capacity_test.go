package main

import "testing"

func testCapacitySource(sectors uint64) *SourceImage {
	src := &SourceImage{Layout: &ImageLayout{}}
	for role := roleESP; role < roleCount; role++ {
		src.Layout.Parts[role].Sectors = sectors
		src.mounts[role].dir = "/unused"
	}
	return src
}

func testCapacityLayout(sectors uint64) *TargetLayout {
	layout := &TargetLayout{}
	for role := roleESP; role < roleCount; role++ {
		layout.Parts[role].Sectors = sectors
	}
	return layout
}

func TestCapacityCheckRejectsLogicalBytesAboveTarget(t *testing.T) {
	old := scanSourceForCapacity
	defer func() { scanSourceForCapacity = old }()
	scanSourceForCapacity = func(root string, role partRole) (*treeState, error) {
		return &treeState{Bytes: 1 << 30}, nil
	}
	src := testCapacitySource(100)
	layout := testCapacityLayout(100)
	if err := checkSourceCapacity(src, layout); err == nil {
		t.Fatal("logical bytes above target must fail before GPT write")
	}
}

func TestCapacityCheckAllowsSameSectorSizeWithoutExtraMargin(t *testing.T) {
	old := scanSourceForCapacity
	defer func() { scanSourceForCapacity = old }()
	scanSourceForCapacity = func(root string, role partRole) (*treeState, error) {
		return &treeState{Bytes: 100 * 512}, nil
	}
	src := testCapacitySource(100)
	layout := testCapacityLayout(100)
	if err := checkSourceCapacity(src, layout); err != nil {
		t.Fatalf("same-size fully used source must be accepted: %v", err)
	}
}
