# API 8：干净启动与运行时身份

> **r7 更新提示**：内核漏洞修复（syscall 73/79 指针校验、ext4 超级块/extent/文件名边界、shell 路径拼接与 `canonical` 有界化、TCP 调试日志越界读）；`kernel/ksec.h` 新增安全审计计数与 `sec_*` API；堆块尾部金丝雀与 `heap_block_size/heap_stats/heap_check`；新增 `heapcheck`/`secstat`/`secprobe` 命令与 `/proc/heap`、`/proc/sec`，`/proc` 增至 18 项；`ktest` 19 项。详见 [`SECURITY-R7.md`](SECURITY-R7.md)。

> **r6 更新提示**：新增内核包过滤防火墙 `fw`（`kernel/fw.h` 的 `fw_stats_t`/`fw_rule_t` 与 `fw_*` API、`/proc/fw`、`fw` 命令）和 cron 计划任务（`kernel/cron.h` 的 `cron_job_t`/`cron_stats_t` 与 `cron_*` API、`/proc/cron`、`cron` 命令）；`/proc` 增至 16 项；`ktest` 18 项。详见 [`FW-CRON.md`](FW-CRON.md)。
>
> **r5 更新提示**：TCP 改为可靠传输（重传/RST/窗口跟踪），新增 `ss`/`tcpstat`、`/proc/tcp` 与 `tcptest` 丢包注入；`ktest` 16 项且逐项写内核日志。网络 ABI 见 [`TCP.md`](TCP.md) 与 `kernel/net.h` 的 `net_tcp_info_t`。
>
> **r4 更新提示**：内核装载窗口已扩到 4 MiB（`0x100000..0x500000`），`.bss` 位于 `0x500000..0x600000`，ext4 起始 LBA 改为 8256；本文第 4、7、8 节中的 `0x200000/0x270000/0x280000/LBA 2112/1 MiB` 等是历史记录，当前布局以 `kernel/layout.h` 与 [`NET-CACHE.md`](NET-CACHE.md) 为准。

本版本有三项改动：启动策略从“桌面预开两个内置窗口”改为“零窗口”；时区从“直接显示 CMOS 时间”改为“CMOS 按 UTC 读 + 本地偏移”；同时把应用可直接查询的运行状态补进 ABI。

## 1. 干净启动

`kernel/gui_init()` 原先写死：

```c
wins[i].visible = (i == 0 || i == 6);
wins[i].running = wins[i].visible;
if (a->init && (i == 0 || i == 6)) { a->init(); win_inited[i] = 1; }
```

结果是每次开机都自动出现终端和“系统”窗口，Dock 上也直接带运行点。API 8 改为：

- 所有 `wins[i].visible = 0`、`running = 0`、`anim = 0`、`win_inited[i] = 0`；
- 启动时不再预初始化任何一个应用，所有 app（含内置 app）都在用户点击 Dock 后才 `init`；
- 删除启动时的“SMP 方案 A”通知，第一帧只有菜单栏、壁纸和 Dock；
- 主循环不再调用 `autostart_run()`，`/home/user/autostart` 即使存在也不会自行打开应用。函数仍保留，供以后显式调用；
- 顺手去掉一次重复的 `fade_in()` 调用，启动淡入只跑一遍。

QEMU 实测首帧：桌面无窗口、Dock 无运行点、无通知横幅。截图见 `docs/api8-clean-desktop.png`。

## 2. API 8 字段

| 索引 | 字段 | 返回值 |
|---:|---|---|
| 57 | `api_version` | 8 |
| 58 | `uptime_ms` | `timer_uptime_ms()` |
| 59 | `cpu_count` | `smp_cpu_count()` |
| 60 | `heap_total_kb` | `heap_capacity_bytes() >> 10` |
| 61 | `boot_flags` | bit0=1 表示 ISO 安装器启动 |
| 62 | `os_name` | 复制 `"OmerataOS"`，cap 1–32 |

`arity[63]` 已补到索引 62，ring3 thunk 与 `syscall_body` 分支一一对应。`os_name` 和 API 7 的 `disk_name` 一样做用户指针与容量校验，越界返回 -1。

系统监控新增 `SYSTEM` 行，通过 `os_name()` 与 `api_version()` 显示 `OmerataOS API 8`，用来做 ring3 验收。

## 3. 构建与产物

- 内核：`build/kernel.bin` 574,554 B，装载窗口 2048 扇区（1 MiB），上限 1,048,576 B；
- 镜像：`out/omerata.img`，64 MiB，MD5 `0681f1caff27690bdb30b61ac32b8590`；
- ISO：`out/omerata-installer.iso`，67,782,656 B，MD5 `8d7031d76f86a4b4092e94af20a44011`；
- 软盘：`out/floppy-installer.img`，1,474,560 B，MD5 `e956afe21d9c32e10710f05cf4775522`；
- ABI 签名：`OMERATA-API-8`。

## 4. 内核重链：0x10000 → 0x100000

旧内核链接在 `0x10000`，加载窗口 1152 扇区（576 KiB），终点压在 `0xA0000`，再往上就是 VGA/BIOS ROM。本轮把内核整体重链到 1 MiB：

- `kernel/link.ld`：`. = 0x100000`，`.bss = 0x200000`；
- 装载窗口：BIOS/CD/软盘统一 `KERNEL_SECTORS = 2048`，终点 `0x200000`；
- 栈：BSP `0x280000`，AP `0x2C0000 - idx * 0x2000`，页表 `0x270000`；
- 堆：`0x400000..0x1F00000`（27 MiB），RAM 高于 96 MiB 时追加第二 bump arena；
- ext4：从 LBA 1792 后移到 **LBA 2112**，严格位于 1 MiB 装载窗口之后，避免内核增长时覆盖文件分区；
- 镜像：ESP 仍在 LBA 98304，64 MiB 总大小不变。

重链时最关键的坑是远跳。`BITS 32` 下 `jmp 0x100000` 会被 NASM 编成 `E9 00 00 10 00`，这是相对位移 1 MiB 的近跳，CPU 实际会落到 `0x108xxx`；三条 BIOS 路径都改成 `jmp 0x08:0x100000`。CD 路径还发现一次读 4 个 2048 B block 会卡在 SeaBIOS，最终改成一次只读 1 个 block、2048 B bounce，再循环搬运；软盘路径每 16 扇区一段；两者都强制走 32 位 legacy，避免 64 位页表在 `0x100000` 写坏内核。

## 5. 桌面外壳与应用隔离

- **桌面右键菜单**：`gui.c` 新增 `ctx_open/ctx_x/ctx_y`，右键空白桌面弹出 4 项菜单（新建文件夹、整理桌面图标、更换壁纸、系统设置），用 `gfx_frost_live(...,14,...)` + `gfx_border_aa` 绘制毛玻璃和抗锯齿圆角；左键命中执行，点空白关闭。
- **Dock 拖拽**：`mouse_down()` 不再在按下时直接 `app_launch()`，改为记录 `dock_drag_app/sx/sy`；移动超过 8 px 进入拖拽，`paint()` 画 54×54 的毛玻璃 ghost；松手时若在 Dock 以上则调用 `desk_add()` 落成桌面快捷方式，否则按原逻辑启动/前置窗口。
- **桌面快捷方式**：`desk_icons[]` 保存 app id 与像素坐标，写入 `/home/user/.desktop`；启动时 `desk_load()` 解析，图标在窗口之下绘制，点击命中后 `app_launch()`。同一 app 重复拖拽只更新坐标，不重复添加。
- **应用隔离**：`mm.c` 原来把 32–64 MiB 的 8 张页表全部设 U/S；现在 PTE 默认 supervisor，只给 `APP_BASE..+12 MiB`、`USTACK_BOT..TOP`、`SHARED_BASE..+16 KiB` 三段置 U/S。`usermode.c` 的 `um_slot_activate()` 在切换 slot 时额外清零 1 MiB 用户栈，避免读到上一个应用的局部变量/返回地址。QEMU 实测活动监视器在 ring3 正常打开，Scratchpad 切换 slot 后仍能输入。

## 6. 时区与本地时间

CMOS RTC 按 UTC 读取，默认 `tz_min = 480`（UTC+8），所以 QEMU 在本地 20:47 启动时，菜单栏显示 20:47，而不是原来的 12:47。

- `timer.c` 在读完 RTC 后调用 `shift_minutes(tz_min)`，小时、日期、月份、年份一起进位；`normalize_date()` 处理大小月和闰年，跨日不再只把 `t_day++` 而不进月。
- `timer_set_timezone(minutes)` 允许运行时切换时区，按差值平移当前时间，不重新读 CMOS；范围 -720..840 分钟。
- 设置项写入 `/home/user/.omerata` 的 `tz=` 字段；旧配置文件没有这个键时继续用默认 UTC+8。
- 系统设置“日期与时间”新增“时区”行，点击右侧或按 `z` 在常用时区间切换；`t` 仍切换 24 小时制。

QEMU 串口实测：`rtc: local wall clock 2026-12-2 20:46`，菜单栏同步显示 `20:47`。

## 7. 仍然存在的限制

- CD 每次只读 1 个 2048 B block，约 280 次保护模式往返，能启动但比硬盘慢；
- 软盘镜像容量 1.44 MiB，只能装下安装器载荷，不能装完整 64 MiB 系统；
- UEFI 使用 MBR 分区表定位 ESP（entry 2），不是 GPT；跨固件兼容性仍需更多机器验证；
- 内核装载窗口 1 MiB 与 `.bss` 起点 2 MiB 之间没有余量，`build.sh` 的上限保护必须保留。

## 8. 四条启动路径与内存可见性

本轮四条路径都做了实测：

- **BIOS 硬盘**：`qemu-system-i386` + Q35 AHCI，`stage2` 打印 `kernel 2048 sectors LBA 64 -> 0x100000`，进桌面；
- **BIOS CD**：El Torito 软盘仿真镜像，1 个 2048 B block 循环搬运，进安装器；
- **BIOS 软盘**：1.44 MiB `floppy-installer.img`，stage2 走 bounce + PM copy，安装器顶部显示“软盘 / 安装模式”；
- **UEFI**：OVMF 4M 直接启动 `omerata.img`，MBR 分区表 entry 2 指向 LBA 98304 的 ESP；`uefi.asm` 跳 `0x08:0x100000`，内核从 LBA 2112 挂载 ext4，桌面壁纸与 Dock 正常。

内存可见性同步补齐：

- 新增 `mem` 命令输出 `image 0x100000..0x200000 (1 MiB cap)`、`.bss 0x200000..0x270000 369 KiB`、页表、BSP/AP 栈、`heap1 27 MiB`、`heap2 96..495 MiB` 与 `heap used/capacity`；
- `/proc/meminfo` 的 `MemTotal` 改为真实 RAM（511 MiB），`HeapCap` 改为 `heap_capacity_bytes()` 动态值（436,727 KiB），不再写死 256 MiB/27 MiB；
- 系统设置“电源”页的“堆上限”改为实时容量，不再显示 29 MiB；
- `main.c` 启动时校验 `__bss_end <= 0x270000`，越界直接 `kpanic`，防止 `.bss` 撞页表。
