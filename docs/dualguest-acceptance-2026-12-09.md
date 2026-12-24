# 双 Guest 镜像验收，2026-12-09

当前状态：安装器整盘复制通过；dev、release、ne 都是候选，不是可发布版本。

| 项目 | 观测与结论 |
|---|---|
| 安装器 | 从 `ISO/deshab-installer.iso` 提取内核和 initrd 进入串口安装流程，将 32 GiB dev 候选复制到新建的虚拟盘，源、目标全盘 SHA-256 相同。从目标盘（无安装介质，写入独立 overlay）通过 UEFI 启动到 Deshab Shell。未验证物理机器。 |
| 三种变体 | 原始候选位于 WSL `/var/tmp/deshab-dual.RE1aq4k5/images`，三盘均通过 `sfdisk --verify`。后续启动修复在独立副本上验证，不能把测试副本的结果视为三盘都通过。 |
| Linux 工作台 | 测试内核经 Deshab 的 Linux exec IPC 调用 `/tmp/workbench pkg-config --modversion Qt6Widgets gtk4`，返回 `6.12.1`、`4.24.2`，服务返回值及进程退出码均为零。尚未验证用户在桌面终端键入 `dsl`、图形应用的显示，或在 Deshab 内写入后冷启动读回。 |
| Windows 启动盘 | Windows RE 中离线 DISM 成功安装 viostor；DriverStore 与 boot-start 服务都存在。重新捕获的 WIM 通过 wimlib 完整性校验。Deshab 识别系统卷并能进入 Windows Boot Manager。 |
| Windows 用户态 | 多次启动未到 Explorer。一次启动报告 `iorate.sys` / `0xc0000221`，另一次报告 `0xc000000f`。原 WIM、已服务 WIM 和安装后 NTFS 上的 `iorate.sys` SHA-256 均为 `254cf4d65b4f67488f606edf0bb8bee553c85cb72d3f027fff3647c4655c1d18`。针对 guest 内存的读取探针运行中未捕获该区段，不足以判断故障根因。 |
| 双 Guest 连续运行 | Windows 停止后一次 Linux `Xfbdev` 异步启动请求返回 0，后续命令仍出现 `-4` 和 `DESK-E14`。`dsw whoami.exe`、Windows 桌面、返回键鼠和再次进入均未通过。 |

本次证据位于 `ISO/dualguest-candidate.tbNnug/`。`full-install.log`、`installer-check.log`、`workbench-host.log`、`resume-boot.log`、`scatter-boot.log` 分别记录安装过程、全盘比对、工作台输出、跨 guest 恢复和 Windows 启动错误。`.partial` 只供复制和校验流程使用。
