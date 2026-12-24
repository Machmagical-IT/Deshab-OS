// INSTALL/installer/gui/capacity.go —— 写入前的源内容容量预检
package main

import (
	"syscall"
)

// targetCapacityAllowance 是新文件系统元数据、目录项增长和簇松弛的保守
// 余量。它不是精确的 df 预测；复制阶段的实际 ENOSPC 仍由 E28 终止。
const targetCapacityAllowance = 64 << 20

var scanSourceForCapacity = snapshotTree

func sourceUsedBytes(root string) (uint64, error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(root, &st); err != nil {
		return 0, err
	}
	if st.Blocks == 0 || st.Bsize <= 0 {
		return 0, nil
	}
	// 仅用于日志；放行依据是唯一逻辑文件字节，避免稀疏文件漏估。
	return (st.Blocks - st.Bfree) * uint64(st.Bsize), nil
}

func checkSourceCapacity(src *SourceImage, layout *TargetLayout) error {
	for role := roleESP; role < roleCount; role++ {
		root := src.partPath(role)
		state, err := scanSourceForCapacity(root, role)
		if err != nil {
			return phaseErr("INSTALLER-E27", "扫描源内容 "+partNames[role], err, "容量预检失败")
		}
		allocated, _ := sourceUsedBytes(root)
		capacity := layout.Parts[role].Sectors * 512
		allowance := uint64(targetCapacityAllowance)
		if layout.Parts[role].Sectors == src.Layout.Parts[role].Sectors {
			// 同尺寸重写同类文件系统时，源已用块已包含完整元数据；
			// 不再额外扣除 64MiB，避免误拒接近写满但仍可重装的源。
			allowance = 0
		}
		if allowance >= capacity {
			return newErr("INSTALLER-E30", "%s 目标分区过小，无法容纳文件系统元数据", partNames[role])
		}
		need := uint64(state.Bytes)
		if need > capacity-allowance {
			return newErr("INSTALLER-E30",
				"%s 唯一文件内容需要 %d 字节，目标分区可用约 %d 字节；拒绝在复制中途耗尽空间",
				partNames[role], need, capacity-allowance)
		}
		logf("容量预检 %s logical_unique=%d source_allocated=%d target=%d allowance=%d entries=%d",
			partNames[role], need, allocated, capacity, allowance, len(state.Entries))
	}
	return nil
}
