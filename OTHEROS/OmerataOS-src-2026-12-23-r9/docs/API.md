# OmerataOS 应用 API 参考

本文件是 OmerataOS 对外应用 ABI 的**唯一维护入口**。每次 API 版本变化时，必须同时更新：

1. `kernel/appapi.h` 中的 `OMERATA_API_VERSION` / `OMERATA_API_SIGNATURE`；
2. 本文件；
3. `docs/API-<版本>.md` 版本说明；
4. `README.md` 的 API 小节。

当前版本：**API 9**  
ABI 签名：`OMERATA-API-9`  
入口类型：`app_t *(*app_entry_t)(appapi_t *)`

---

## 1. ABI 约定

- 应用是放在 `/bin/*.app` 的 flat binary，加载到固定地址 `0x02000000`，最大窗口 `0x00C00000`（12 MiB）。
- 内核调用 `app_entry(&app_api)`，应用返回一个 `app_t *` 描述结构。
- `app_t` 内的字符串和函数指针必须位于 `APP_BASE .. APP_BASE + APP_SIZE` 内；`draw` 必须存在，`init` 可以为空。
- 外部应用不直接链接内核符号，只通过 `appapi_t` 函数表访问系统能力。
- 旧字段只追加、不改变前缀布局；新应用按 `OMERATA_API_VERSION` 判断能力。
- `appapi_t` 中 `ksnprintf`（索引 10）与 `gfx_frost_live`（索引 24）对 ring3 返回 0，由应用本地实现或使用非 ring3 版本。

---

## 2. 函数表字段

### API 1：基础绘图与系统

| 索引 | 字段 | 说明 |
|---:|---|---|
| 0 | `gfx_fill` | 实心矩形 |
| 1 | `gfx_text` | 文本绘制 |
| 2 | `gfx_rrect` | 圆角矩形 |
| 3 | `gfx_border_aa` | 抗锯齿边框 |
| 4 | `gfx_hline` | 水平线 |
| 5 | `gfx_set_clip` | 设置裁剪区 |
| 6 | `gfx_reset_clip` | 恢复窗口裁剪 |
| 7 | `gfx_char` | 单字符 |
| 8 | `gfx_mask_blit` | 1 位/8 位掩码位图 |
| 9 | `gui_invalidate_after` | 请求下一帧重绘 |
| 10 | `ksnprintf` | ring3 为 0，应用本地实现 |
| 11 | `strlen` | 只读字符串长度 |
| 12 | `strcpy` | 字符串复制 |
| 13 | `strcmp` | 字符串比较 |
| 14 | `strncmp` | 限长比较 |
| 15 | `fs_readfile` | 读取文件，受读路径白名单限制 |
| 16 | `net_http_get` | HTTP GET，返回正文/错误 |
| 17 | `net_last_error` | 最近网络错误 |
| 18 | `gfx_blit_rgb565` | RGB565 位图 |
| 19 | `notify_post` | 通知横幅 |

### API 2：安装、锁定与 Dock

| 索引 | 字段 | 说明 |
|---:|---|---|
| 20 | `install_request` | 打开应用安装器安装指定包 |
| 21 | `install_allowed` | 安装器开关状态 |
| 22 | `writefile` | 写文件；ring3 仅允许 `/home` 白名单 |
| 23 | `gfx_text_aa` | 抗锯齿文本 |
| 24 | `gfx_frost_live` | ring3 为 0 |
| 25 | `lock_now` | 立即锁屏 |
| 26 | `is_locked` | 是否锁定 |
| 27 | `dock_visible` | 应用是否在 Dock 中显示 |
| 28 | `dock_set_visible` | 设置 Dock 可见性 |

### API 3：系统服务

| 索引 | 字段 | 说明 |
|---:|---|---|
| 29 | `clip_set` | 写入系统剪贴板 |
| 30 | `clip_get` | 读取最新剪贴板条目 |
| 31 | `clip_history` | 读取剪贴板历史 |
| 32 | `trash_put` | 移入废纸篓 |
| 33 | `trash_restore` | 从废纸篓恢复 |
| 34 | `snap_create` | 创建 `/home` 快照 |
| 35 | `snap_restore` | 恢复快照 |

### API 4：软件包安全

| 索引 | 字段 | 说明 |
|---:|---|---|
| 36 | `pkg_verify` | 校验 `.copk`/`.app`，返回安全等级并写报告 |
| 37 | `sha256` | 计算 32 字节 SHA-256 摘要 |

安全等级：

| 值 | 名称 | 含义 |
|---:|---|---|
| 0 | invalid | 无效/读取失败 |
| 1 | legacy | 仅 CRC32 |
| 2 | sha | 有 SHA-256，但未签名 |
| 3 | signed | SHA-256 + 内置发布密钥签名 |

### API 5：窗口控制与桌面

| 索引 | 字段 | 说明 |
|---:|---|---|
| 38 | `win_minimize` | 最小化指定应用窗口，成功 0，失败 -1 |
| 39 | `win_close` | 关闭指定应用窗口；应用保持运行，可再次打开 |
| 40 | `win_zoom` | 全屏 / 还原指定应用窗口 |
| 41 | `win_state` | 1 可见，0 隐藏，-1 无此应用 |
| 42 | `show_desktop` | 1 隐藏所有窗口，0 恢复；返回当前桌面状态 |
| 43 | `mission_control` | 打开调度中心总览，返回 0 |

> API 5 的窗口操作接受 `app_id` 字符串，长度上限 31，且只对已注册应用生效。传入不存在的 id 返回 -1。

### API 6：窗口布局与 Stage Manager

| 索引 | 字段 | 说明 |
|---:|---|---|
| 44 | `win_activate` | 显示并置顶指定窗口，成功 0，失败 -1 |
| 45 | `win_move` | 移动窗口到 `(x,y)`；越界自动夹紧 |
| 46 | `win_resize` | 调整窗口尺寸；最小 180×120，最大不超过桌面 |
| 47 | `win_center` | 将窗口移到当前桌面中央 |
| 48 | `stage_manager` | 1 开启、0 关闭舞台管理器；返回状态 |
| 49 | `stage_state` | 1 开启，0 关闭 |

API 6 只改变窗口框架，不改变 Dock 状态、应用注册表或 `/bin` 内容。传入未运行的应用 id 返回 -1；几何参数会按菜单栏和 Dock 的可用桌面区域夹紧。

### API 7：存储拓扑（只读）

| 索引 | 字段 | 说明 |
|---:|---|---|
| 50 | `disk_sectors` | 当前块设备总扇区数，32 位 |
| 51 | `disk_source` | 控制器类型：0 ATA、1 virtio-blk、2 AHCI、3 NVMe、4 virtio-SCSI、5 ESP |
| 52 | `disk_name` | 将控制器名复制到 `out`，`cap` 为 1–64；返回写入长度 |
| 53 | `part_count` | 读 MBR 前四个主分区槽，返回有效分区数（0–4） |
| 54 | `part_lba` | 第 `index` 个有效分区的起始 LBA；越界返回 -1 |
| 55 | `part_sectors` | 分区扇区数；越界返回 -1 |
| 56 | `part_type` | MBR 分区类型字节，例如 0x83、0xEF；越界返回 -1 |

API 7 只读：内核在首次调用时缓存 MBR 扇区，不提供写分区表的接口。`part_*` 的 `index` 是**有效分区的序号**，不是原始 MBR 槽位；保护性 GPT（0xEE）和空槽会被跳过。安装完成后，新镜像的 MBR 包含 `0x83` 文件分区与 `0xEF` EFI 分区各一个。

### API 8：运行时身份与健康信息

| 索引 | 字段 | 说明 |
|---:|---|---|
| 57 | `api_version` | 当前 ABI 版本，本构建固定返回 9 |
| 58 | `uptime_ms` | 自定时器启动以来的毫秒数，32 位回绕 |
| 59 | `cpu_count` | 在线的逻辑 CPU 数（含 BSP） |
| 60 | `heap_total_kb` | 内核堆容量，KiB |
| 61 | `boot_flags` | 启动标志；bit0=1 表示从 ISO 安装器启动 |
| 62 | `os_name` | 将系统名复制到 `out`，`cap` 为 1–32；返回写入长度 |

### API 9：硬件清单、文件枚举与 PCM 音频

| 索引 | 字段 | 参数 | 说明 |
|---:|---|---:|---|
| 63 | `mem_info` | 1 | 物理内存、堆、镜像/BSS、页目录、两套堆 arena、CPU 数、开机秒数 |
| 64 | `cpu_info` | 1 | CPUID vendor/brand/family/model/stepping/features |
| 65 | `display_info` | 1 | 分辨率、bpp、pitch、LFB、WC |
| 66 | `disk_info` | 1 | 扇区数、控制器、分区数、扇区大小 |
| 67 | `pci_count` | 0 | bus 0 上的 PCI 功能数 |
| 68 | `pci_info` | 2 | bus/slot/func、vendor/device、class、BAR0、IRQ |
| 69 | `rtc_info` | 1 | 年月日时分秒、星期、时区 |
| 70 | `fs_listdir` | 3 | 目录枚举，单次最多 32 项，返回项数 |
| 71 | `fstat` | 3 | 文件大小与类型 |
| 72 | `text_width` | 2 | UTF-8 文本像素宽度 |
| 73 | `audio_info` | 1 | 后端、采样率、声道、位深、音量、状态、位置 |
| 74 | `audio_open` | 2 | 打开 s16le PCM 输出 |
| 75 | `audio_write` | 2 | 写入 PCM，≤64 KiB，同步等待播完 |
| 76 | `audio_close` | 0 | 关闭 PCM |
| 77 | `audio_volume` | 1 | 0–100 主音量 |
| 78 | `audio_position` | 0 | 播放位置（毫秒） |

API 8 只暴露只读运行状态，不提供任何写操作。`uptime_ms` 是 `timer_uptime_ms()` 的直通值，适合做心跳、超时和自绘动画；需要墙钟时间时仍由应用的 UI 自行读取 RTC 或调用 `/proc`。`heap_total_kb` 与系统监控里的容量来自同一个 `heap_capacity_bytes()`，不会出现两套口径。

完整结构体、AC'97 寄存器、设备管理器与 codec 边界见 [`docs/API-9.md`](API-9.md)。

---

## 3. Syscall 编号

ring3 应用通过 `int 0x80` 调用，编号与函数表索引一一对应。第 7 个参数通过共享页 `SH_ARG7` 传入。

| 编号 | 能力 | 参数数 | 备注 |
|---:|---|---:|---|
| 0 | `gfx_fill` | 5 | 裁剪与窗口边界校验 |
| 1 | `gfx_text` | 5 | 字符串上限 2048 |
| 2 | `gfx_rrect` | 6 | |
| 3 | `gfx_border_aa` | 7 | 第 7 参数走共享单元 |
| 4 | `gfx_hline` | 4 | |
| 5 | `gfx_set_clip` | 4 | 与窗口裁剪求交 |
| 6 | `gfx_reset_clip` | 0 | |
| 7 | `gfx_char` | 4 | |
| 8 | `gfx_mask_blit` | 6 | 位图大小受 `APP_SIZE` 限制 |
| 9 | `gui_invalidate_after` | 0 | |
| 10 | `ksnprintf` | - | ring3 不可用 |
| 11 | `strlen` | 1 | |
| 12 | `strcpy` | 2 | 目标指针校验 |
| 13 | `strcmp` | 2 | |
| 14 | `strncmp` | 3 | 长度上限 4096 |
| 15 | `fs_readfile` | 4 | 读路径白名单 |
| 16 | `net_http_get` | 5 | URL 上限 519 |
| 17 | `net_last_error` | 0 | 返回共享页字符串地址 |
| 18 | `gfx_blit_rgb565` | 5 | |
| 19 | `notify_post` | 3 | 标题 128 / 正文 256 |
| 20 | `install_request` | 1 | 只打开安装器，不直接写 `/bin` |
| 21 | `install_allowed` | 0 | |
| 22 | `writefile` | 3 | 仅 `/home` 普通路径 |
| 23 | `gfx_text_aa` | 4 | |
| 24 | `gfx_frost_live` | - | ring3 不可用 |
| 25 | `lock_now` | 0 | |
| 26 | `is_locked` | 0 | |
| 27 | `dock_visible` | 1 | |
| 28 | `dock_set_visible` | 2 | |
| 29 | `clip_set` | 1 | |
| 30 | `clip_get` | 2 | |
| 31 | `clip_history` | 3 | |
| 32 | `trash_put` | 1 | |
| 33 | `trash_restore` | 2 | |
| 34 | `snap_create` | 2 | |
| 35 | `snap_restore` | 1 | |
| 36 | `pkg_verify` | 3 | 报告缓冲至少 72 字节 |
| 37 | `sha256` | 3 | 数据上限 `APP_SIZE` |
| 38 | `win_minimize` | 1 | API 5 |
| 39 | `win_close` | 1 | API 5 |
| 40 | `win_zoom` | 1 | API 5 |
| 41 | `win_state` | 1 | API 5 |
| 42 | `show_desktop` | 1 | API 5 |
| 43 | `mission_control` | 0 | API 5 |
| 44 | `win_activate` | 1 | API 6 |
| 45 | `win_move` | 3 | API 6 |
| 46 | `win_resize` | 3 | API 6 |
| 47 | `win_center` | 1 | API 6 |
| 48 | `stage_manager` | 1 | API 6 |
| 49 | `stage_state` | 0 | API 6 |
| 50 | `disk_sectors` | 0 | API 7 |
| 51 | `disk_source` | 0 | API 7 |
| 52 | `disk_name` | 2 | API 7，cap 1–64 |
| 53 | `part_count` | 0 | API 7 |
| 54 | `part_lba` | 1 | API 7 |
| 55 | `part_sectors` | 1 | API 7 |
| 56 | `part_type` | 1 | API 7 |
| 57 | `api_version` | 0 | API 8 |
| 58 | `uptime_ms` | 0 | API 8 |
| 59 | `cpu_count` | 0 | API 8 |
| 60 | `heap_total_kb` | 0 | API 8 |
| 61 | `boot_flags` | 0 | API 8 |
| 62 | `os_name` | 2 | API 8，cap 1–32 |
| 63 | `mem_info` | 1 | API 9 |
| 64 | `cpu_info` | 1 | API 9 |
| 65 | `display_info` | 1 | API 9 |
| 66 | `disk_info` | 1 | API 9 |
| 67 | `pci_count` | 0 | API 9 |
| 68 | `pci_info` | 2 | API 9 |
| 69 | `rtc_info` | 1 | API 9 |
| 70 | `fs_listdir` | 3 | API 9，max 1–32 |
| 71 | `fstat` | 3 | API 9 |
| 72 | `text_width` | 2 | API 9，scale 1–4 |
| 73 | `audio_info` | 1 | API 9 |
| 74 | `audio_open` | 2 | API 9 |
| 75 | `audio_write` | 2 | API 9，≤64 KiB |
| 76 | `audio_close` | 0 | API 9 |
| 77 | `audio_volume` | 1 | API 9 |
| 78 | `audio_position` | 0 | API 9 |

---

## 4. 安全边界

ring3 应用不能直接访问内核内存或任意磁盘路径：

- **用户指针**：所有传入内核的指针先做 `user_ptr_ok`，检查范围、整数溢出和共享页；字符串先做整段校验。
- **读路径**：允许 `/www/`、`/proc/`、`/home/`；拒绝 `/home/user/.` 隐藏文件、`/home/user/autostart` 和含 `..` 的路径。
- **写路径**：只允许 `/home/` 下普通路径；拒绝隐藏 dotfile、`autostart`、`..`。
- **系统目录**：`/bin`、`/system`、`/www` 不能由 ring3 写入；安装只能走 AppInstaller。
- **图形边界**：矩形、裁剪、blit、文字坐标均检查负坐标、过大尺寸和 32 位溢出。
- **外部应用装载**：`/bin/*.app` 必须匹配 `/bin/apps.sha256`；应用 id、窗口尺寸、图标和所有函数指针都做校验。
- **软件包**：安装链要求 `PKG_LEVEL_SIGNED`；未签名、仅 CRC、重复签名字段、超限包全部拒绝。

---

## 5. 最小应用示例

```c
#include "appapi.h"

static appapi_t *A;

static void draw(int x, int y, int w, int h)
{
    A->gfx_fill(x, y, w, h, 0xFFFFFFFF);
    A->gfx_text_aa(x + 20, y + 20, "Hello Omerata", 0xFF1A1A1E);
}

static void key(char c)
{
    if (c == 'q') A->win_close("hello");
}

static app_t app = {
    "hello", "Hello", "H", 0, "Hello", 420, 260, 160, 120,
    0, draw, key, 0, 0, 0, 0, 0, 0
};

app_t *app_entry(appapi_t *api)
{
    A = api;
    return &app;
}
```

API 5 之后，应用可以主动最小化、关闭、全屏或查询自己的窗口：

```c
A->win_minimize("hello");
A->win_zoom("hello");
A->win_close("hello");
```

API 6 可直接调整窗口框架并进入舞台管理器：

```c
A->win_activate("hello");
A->win_center("hello");
A->win_resize("hello", 640, 420);
A->stage_manager(1);
```

---

## 6. 版本历史

| 版本 | 签名 | 主要变化 |
|---:|---|---|
| 1 | `OMERATA-API-1` | 绘图、文字、文件读取、HTTP、通知 |
| 2 | `OMERATA-API-2` | installer-only、锁定、Dock、写文件限制 |
| 3 | `OMERATA-API-3` | 剪贴板、废纸篓、快照 |
| 4 | `OMERATA-API-4` | SHA-256、包验签、二进制信任清单 |
| 5 | `OMERATA-API-5` | 窗口最小化/关闭/全屏/状态、显示桌面、调度中心 |
| 6 | `OMERATA-API-6` | 窗口激活/移动/缩放/居中、Stage Manager 开关与状态 |
| 7 | `OMERATA-API-7` | 块设备拓扑、MBR 主分区只读查询 |
| 8 | `OMERATA-API-8` | 运行时身份、在线 CPU、堆容量、启动标志、系统名 |

维护规则：**每次 ABI 变更都必须新增 `docs/API-<版本>.md`，并同步本文件；没有文档的 API 变更不算交付完成。**
