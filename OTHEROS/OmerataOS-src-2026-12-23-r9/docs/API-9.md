# API 9：硬件清单、文件枚举与 PCM 音频

API 9 的目标不是再加几个零散 getter，而是补齐一个媒体类应用真正需要的基础设施：**看得见硬件、读得到媒体文件、算得出文本宽度、放得出声音**。设备管理器就是这套 API 的第一个 ring3 消费者。

## 1. 新增能力

| 索引 | 字段 | 参数 | 作用 |
|---:|---|---:|---|
| 63 | `mem_info` | 1 | 物理内存、堆、镜像/BSS、页目录、两段堆 arena、CPU 数、开机秒数 |
| 64 | `cpu_info` | 1 | CPUID vendor/brand/family/model/stepping/features |
| 65 | `display_info` | 1 | 分辨率、bpp、扫描行宽、LFB 物理地址、WC 策略 |
| 66 | `disk_info` | 1 | 块设备扇区数、控制器、分区数、扇区大小 |
| 67 | `pci_count` | 0 | bus 0 上枚举到的 PCI 功能数 |
| 68 | `pci_info` | 2 | 单个 PCI 功能的 bus/slot/func、vendor/device、class、BAR0、IRQ |
| 69 | `rtc_info` | 1 | 年月日时分秒、星期、时区分钟 |
| 70 | `fs_listdir` | 3 | 目录枚举，单次最多 32 项，返回实际项数 |
| 71 | `fstat` | 3 | 文件大小与类型 |
| 72 | `text_width` | 2 | UTF-8 文本在指定倍率下的像素宽度 |
| 73 | `audio_info` | 1 | 音频后端、采样率、声道、位深、音量、状态、播放位置 |
| 74 | `audio_open` | 2 | 打开 PCM 输出，指定采样率与声道 |
| 75 | `audio_write` | 2 | 写入一块 PCM，单次上限 64 KiB，同步等待播完 |
| 76 | `audio_close` | 0 | 关闭 PCM 输出 |
| 77 | `audio_volume` | 1 | 设置 0–100 的主音量 |
| 78 | `audio_position` | 0 | 当前缓冲播放位置，毫秒 |

ABI 签名：`OMERATA-API-9`。`api_version()` 固定返回 9。

### 新增结构体

```c
typedef struct {
    uint32_t ram_kb, heap_used_kb, heap_cap_kb;
    uint32_t image_base, image_end, bss_start, bss_end;
    uint32_t pgdir, bsp_stack, heap1_base, heap1_end;
    uint32_t heap2_base, heap2_end;
    uint32_t cpu_count, uptime_s;
} os_meminfo_t;

typedef struct {
    char     vendor[16];
    char     brand[48];
    uint32_t family, model, stepping, cores;
    uint32_t feat_edx, feat_ecx;
} os_cpuinfo_t;

typedef struct { uint32_t width, height, bpp, pitch_px, lfb, wc; } os_displayinfo_t;
typedef struct { uint32_t sectors, source, parts, sector_size; char controller[32]; } os_diskinfo_t;
typedef struct {
    uint32_t bus, slot, func;
    uint32_t vendor, device, class_code, subclass, prog_if, revision;
    uint32_t bar0, irq;
} os_pciinfo_t;
typedef struct { int year, month, day, hour, minute, second, weekday, tz_min; } os_rtc_t;
typedef struct { char name[48]; uint32_t type, size, inode; } os_dirent_t;
typedef struct {
    uint32_t present, rate, channels, bits, volume, state, position_ms;
    char     backend[32];
} os_audio_t;
```

## 2. 设备管理器

`apps/device_app.c` 编译为 `/bin/device.app`，完全只通过 `appapi_t` 工作，不链接任何内核符号。窗口分六页：

- **总览**：CPU 品牌/核心/厂商、内存总量/堆占用/页目录、显示、存储、音频、本地时间。
- **处理器**：CPUID 品牌串、Family/Model/Stepping、逻辑核、SSE2/SSE/FXSR/APIC/HTT/SSE3/AES、EDX/ECX、内核映像与 BSS 边界。
- **显示**：分辨率、色深、扫描行宽、LFB 地址、WC/UC。
- **存储**：控制器、扇区数、MiB、扇区大小、主分区数、控制器 ID，并调用 `fs_listdir("/bin")` 与 `fstat("/bin/device.app")` 验证文件 API。
- **PCI 总线**：9 个 QEMU q35 功能，显示 bus:slot.func、vendor:device、类名、IRQ。
- **音频**：后端、采样率、声道、位深、音量、状态、位置；按钮实际以 8 kHz 单声道写 1 秒 440 Hz 方波，验证 `audio_open/write/close`。

设备管理器在 `gui_run()` 里预加载一次，因此首次绘制时 Dock 上就有“设备”图标；它不是 built-in app，窗口里每个数值都来自 ring3 系统调用。

## 3. AC'97 音频路径

- PCI id `8086:2415`，QEMU 设备名 `AC97`。
- NAM mixer：reset `0x00`、master `0x02`、PCM `0x18`、power `0x26`、PCM rate `0x2C`。
- NABM：PCM out `BDBAR+0x10`、CIV `0x14`、LVI `0x15`、SR `0x16`、PICB `0x18`、CR `0x1B`。
- `audio_init()` 扫描 PCI、开启 I/O 与 bus-master、配置 mixer、分配 64 KiB DMA 与 16 B BD。
- `audio_write()` 把 PCM 切成不超过 64 KiB 的块，启动 DMA 后按 `bytes/(rate*ch*2)` 毫秒同步等待，避免应用在没有定时器的情况下猜时间。
- 输出格式固定为 **signed 16-bit little-endian PCM**；采样率由 AC'97 的 rate 寄存器决定，QEMU 实测 8 kHz 单声道可用。

### 为什么不是“内建 MP3 解码”

API 9 是**平台 API**，不是播放器实现。它把音频输出、文件读取、目录枚举、文本测量和硬件信息交给应用；MP3/AAC/FLAC 解码器、ID3 标签、封面 JPEG 解码、歌单数据库属于应用层。一个 QQ Music 级应用可以：

1. 用 `fs_listdir("/home/user/Music")` 扫描本地曲库；
2. 用 `fs_readfile` 读入 MP3，应用内解码为 s16le PCM；
3. 用 `audio_open(44100, 2)` + 分块 `audio_write` 播放；
4. 用 `net_http_get` 拉取在线歌单/歌词；
5. 用 `gfx_*`、`text_width`、`win_*` 自绘播放器界面。

因此 API 9 已经覆盖“QQ Music 级应用”的系统侧依赖；编码/解码仍应由应用或第三方库完成，内核不承担 codec。

## 4. 这次修掉的两个坑

### 4.1 ring3 退出桩地址错位

`usermode.c` 把 `SH_API` 扩到 `0x2000` 后，退出桩搬到 `SH_EXIT = 0x2220`；但 `kernel/user.asm` 仍用旧的 `SHARED_BASE + 0x2010`。应用 `ret` 后跳进 API 函数表，执行数据字节，第一次就 page fault（`err=5`，`cr2` 为随机数据地址）。修复：

```asm
SH_EXIT equ SHARED_BASE + 0x2220
```

### 4.2 UTF-8 截断

`app()` 的容量参数按**字节**截断。`" 个主分区"` 是 13 字节，旧代码传 12，最后一字的 UTF-8 序列被切掉，字体层把残字节渲染成额外的“个”。设备管理器的容量改为 16 后消失。所有带中文的格式化字符串都应按字节数留足容量。

## 5. 验证

- BIOS HDD + `-device AC97,audiodev=snd -audiodev wav,id=snd` 启动，设备管理器六页全部可点。
- 音频页点击“播放 440Hz 测试音”后，采样率显示 8000 Hz、声道 1、播放位置 1000 ms，界面提示“已播放 1 秒测试音”。
- PCI 页枚举 9 个功能，包含 `8086:2415` 多媒体设备与 `8086:2922` SATA。
- 存储页显示 `ahci sata`、131072 扇区、64 MiB、2 个主分区；`/bin 应用 7 个`。
- 截图：[总览](api9_overview.png)、[处理器](api9_cpu.png)、[显示](api9_display.png)、[PCI](api9_pci.png)、[音频测试](api9_audio_test.png)。
