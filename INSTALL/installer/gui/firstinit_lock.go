// INSTALL/installer/gui/firstinit_lock.go —— 禁止旧版扩盘 FirstInit 混入新镜像
package main

import (
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"path"
	"path/filepath"
	"strings"
)

// 该值必须与当前构建出的 SYSTEM/ESP/driver/session/firstinit.drv 一致。
// FirstInit 任何变更都应在审查后显式更新此锁和 docs/STATUS.md；不得由
// 打包脚本根据旧产物自动改写，否则版本门无法阻止陈旧驱动重新进入镜像。
const approvedFirstInitSHA256 = "b3a68db1153ecdd1e1efa5daf7b8146cbbf1013d132029d070797cecb7134720"

var requiredFirstInitSHA256 = approvedFirstInitSHA256

const (
	firstInitDriverPath = "driver/session/firstinit.drv"
	driverManifestPath  = "driver/manifest.json"
	driverSHAPath       = "driver/DRIVER.SHA"
)

type driverManifestJSON struct {
	Stages []struct {
		Drivers []struct {
			Name string `json:"name"`
			Path string `json:"path"`
		} `json:"drivers"`
	} `json:"stages"`
}

// safeESPPath 拒绝绝对路径和 .. 穿越，确保版本门只读取源 ESP 内的文件。
func safeESPPath(rel string) (string, error) {
	rel = strings.ReplaceAll(rel, "\\", "/")
	if rel == "" || strings.HasPrefix(rel, "/") || path.IsAbs(rel) {
		return "", fmt.Errorf("非法 ESP 路径 %q", rel)
	}
	clean := path.Clean(rel)
	if clean == "." || clean == ".." || strings.HasPrefix(clean, "../") {
		return "", fmt.Errorf("ESP 路径越界 %q", rel)
	}
	return clean, nil
}

func readDriverSHAList(espRoot string) (map[string]string, error) {
	raw, err := os.ReadFile(filepath.Join(espRoot, filepath.FromSlash(driverSHAPath)))
	if err != nil {
		return nil, fmt.Errorf("读取 %s: %w", driverSHAPath, err)
	}
	out := map[string]string{}
	for lineNo, line := range strings.Split(string(raw), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		fields := strings.Fields(line)
		if len(fields) < 2 {
			return nil, fmt.Errorf("%s:%d 格式错误", driverSHAPath, lineNo+1)
		}
		hash, rel := strings.ToLower(fields[0]), fields[1]
		if len(hash) != 64 {
			return nil, fmt.Errorf("%s:%d SHA-256 长度错误", driverSHAPath, lineNo+1)
		}
		if _, err := hex.DecodeString(hash); err != nil {
			return nil, fmt.Errorf("%s:%d SHA-256 非十六进制", driverSHAPath, lineNo+1)
		}
		rel, err = safeESPPath(rel)
		if err != nil {
			return nil, err
		}
		if prev, ok := out[rel]; ok && prev != hash {
			return nil, fmt.Errorf("%s 同一路径存在冲突哈希", driverSHAPath)
		}
		out[rel] = hash
	}
	return out, nil
}

// validateFirstInitLoadPath 把批准锁绑定到 manifest 实际加载的 firstinit
// 路径及 DRIVER.SHA，防止“固定路径放新驱动、manifest 加载旧驱动”的混合镜像。
func validateFirstInitLoadPath(espRoot, approvedHash string) ([]string, error) {
	manifestRaw, err := os.ReadFile(filepath.Join(espRoot, filepath.FromSlash(driverManifestPath)))
	if err != nil {
		return nil, fmt.Errorf("读取 %s: %w", driverManifestPath, err)
	}
	var manifest driverManifestJSON
	if err := json.Unmarshal(manifestRaw, &manifest); err != nil {
		return nil, fmt.Errorf("解析 %s: %w", driverManifestPath, err)
	}
	shaList, err := readDriverSHAList(espRoot)
	if err != nil {
		return nil, err
	}
	paths := map[string]bool{firstInitDriverPath: true}
	manifestEntries := 0
	for _, stage := range manifest.Stages {
		for _, driver := range stage.Drivers {
			if driver.Name != "firstinit" {
				continue
			}
			manifestEntries++
			rel, err := safeESPPath(driver.Path)
			if err != nil {
				return nil, err
			}
			paths[rel] = true
		}
	}
	if manifestEntries == 0 {
		return nil, fmt.Errorf("%s 没有 firstinit 加载条目，无法证明启动不会执行旧扩盘代码", driverManifestPath)
	}
	var verified []string
	for rel := range paths {
		actual, err := hashFile(filepath.Join(espRoot, filepath.FromSlash(rel)))
		if err != nil {
			return nil, fmt.Errorf("读取 FirstInit 加载路径 %s: %w", rel, err)
		}
		if actual != approvedHash {
			return nil, fmt.Errorf("FirstInit %s 实际 SHA-256 未获批准", rel)
		}
		if listed := shaList[rel]; listed != approvedHash {
			return nil, fmt.Errorf("%s 中 %s 的哈希缺失或与批准的无扩盘构建不一致", driverSHAPath, rel)
		}
		verified = append(verified, rel)
	}
	return verified, nil
}
