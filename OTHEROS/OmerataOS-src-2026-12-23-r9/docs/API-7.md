# OmerataOS API 7 / 安装器重做

- ABI：`OMERATA-API-7`
- x86 内核：32 位保护模式 / x86_64 兼容入口
- 安装介质：BIOS MBR + UEFI ESP，64 MiB 系统镜像
- 验证日期：2026-12-01

## 1. API 7：存储拓扑（只读）

API 7 在 `appapi_t` 末尾追加 7 个字段，索引 50–56：

| 索引 | 字段 | 参数 | 说明 |
|---:|---|---:|---|
| 50 | `disk_sectors` | 0 | 当前块设备总扇区数；64 MiB 盘为 131072 |
| 51 | `disk_source` | 0 | 0 ATA / 1 virtio-blk / 2 AHCI / 3 NVMe / 4 virtio-SCSI / 5 ESP |
| 52 | `disk_name` | 2 | 复制控制器名到 `out`，`cap` 1–64；返回长度，失败 -1 |
| 53 | `part_count` | 0 | MBR 有效主分区数（0–4），GPT 保护项和空槽跳过 |
| 54 | `part_lba` | 1 | 有效分区起始 LBA；越界 -1 |
| 55 | `part_sectors` | 1 | 分区扇区数；越界 -1 |
| 56 | `part_type` | 1 | MBR 类型字节，例如 `0x83`、`0xEF` |

实现位于 `kernel/blk.c`：第一次查询时读取 LBA 0 并缓存四个主分区槽，只读，不提供写分区表接口。`apps/sysmon_app.c` 的 `DISK` / `PARTS` 行是 ring3 验收用例，实测显示 `ahci sata`、`64 MiB / 2 P`。

## 2. ISO 安装器：确认与分区

`kernel/installer.c` 从“进入即自动写盘”改为四步向导：

1. **欢迎 / 确认安装**：说明会清除整块目标磁盘，提供“开始安装”和“重新启动”。此页不会读写目标盘。
2. **选择安装磁盘与分区**：显示 `blk_name()`、容量、MBR 分区方案：
   - 引导与内核：LBA 0–1791（896 KiB）
   - Omerata 文件分区（ext4）：LBA 1792–98303（47.1 MiB）
   - EFI 系统分区（FAT）：LBA 98304–131071（16.0 MiB）
3. **确认安装盘**：再次列出目标盘、分区表、分区方案、引导方式和完整性校验；只有“清除并安装”才开始写。
4. **写入 / 完成**：逐块 CRC32 + 整盘回读校验，完成后显示“安装完成”。

界面有 macOS 风格顶栏（安装器菜单、居中标题、CD-ROM 状态），**没有 Dock**。安装器在 ISO 快速路径里先初始化 `cjk_init()` 与 `mouse_init()`，因此确认按钮和键盘可用，同时保持无 timer 依赖。

## 3. MBR 分区表

`boot/stage1.asm` 的 MBR 从只有 ESP 改为两个主分区：

| 槽 | 类型 | 起始 LBA | 扇区数 | 用途 |
|---:|---|---:|---:|---|
| 0 | `0x83` | 1792 | 96512 | Omerata ext4 文件分区 |
| 1 | `0xEF` | 98304 | 32768 | EFI System Partition |

BIOS 仍按绝对 LBA 读取 stage2 / 内核 / ext4；UEFI 固件通过第二个分区找到 `\EFI\BOOT\BOOTX64.EFI`。安装后目标盘实测两个表项与镜像一致。

## 4. 顺带修复的内核缺陷

- **syscall 返回值**：`kernel/user.asm` 的普通 `int 0x80` 返回路径原先直接 `iretd`，`eax` 已被 `g_user_unwind_esp` 覆盖为 0，导致应用看不到任何 API 返回值。现在 `.back` 先 `mov eax, [user_ret_val]` 再返回；`disk_sectors` / `part_count` 等返回值已在 ring3 实测。
- **arity 表错位**：`api_build()` 的 `arity[57]` 少填了值，索引 38 起整体错位，API 5 的 `win_minimize` 被当成 0 参数、API 7 的 `disk_name` 也拿不到参数。已重写为 57 个精确值，索引 50–56 为 `0,0,2,0,1,1,1`。
- **栈上短字符串**：`str_ok()` 原要求 `p + max` 全部落在用户栈内，靠近 `USTACK_TOP` 的局部缓冲会被拒绝，应用本地格式化的数值全部画不出来。现在逐字节验证直到 NUL，`sysmon` 的 UPTIME / HEAP / TASKS 恢复显示。
- **8042 键盘中断**：`mouse_init()` 的配置字节现在同时打开 IRQ1 与 IRQ12（`cfg |= 0x03`），ISO 安装器不依赖 timer 也能收到键盘。

## 5. 验收

Q35 / AHCI，空 64 MiB 盘，`-boot d` 从 ISO 启动：

- 欢迎页停留，目标盘未被写入；
- 点击“开始安装”→ 选择磁盘与分区 → 确认安装盘 → “清除并安装”；
- 进度 100%，CRC32 与写后回读通过；
- 目标盘 MBR：`0x83 @ 1792 / 96512`、`0xEF @ 98304 / 32768`；
- 移除 ISO 从磁盘启动后进入桌面；系统监控显示 `DISK ahci sata`、`PARTS 64 MiB / 2 P`。

截图：`docs/api7-installer-welcome.png`、`docs/api7-installer-disk.png`、`docs/api7-installer-confirm.png`、`docs/api7-installer-done.png`、`docs/api7-sysmon-disk.png`。

内核大小 568,538 B，仍低于 1120 扇区上限 573,440 B。
