# 实体机卡顿：原因与本次优化

QEMU 里看起来流畅、实体机上仍然卡，不是“感觉”问题。这次定位到三条真实的软件路径，且都已修掉。

## 1. 帧缓冲一直是 UC，MTRR 被写死禁用

`gfx_init()` 里原来有一行：

```c
if (0 && addr) mtrr_wc(addr, ...);
```

`mtrr_wc()` 的实现是完整的，但前面的 `0 &&` 让它永远不会执行。VBE 线性帧缓冲因此保持固件默认的 **uncached（UC）** 映射。实体机上每个像素写入都要单独走总线，1024×768×32 的一帧 3 MiB，写一次就很贵，更不用说动画连续写。

现在改为正常调用 MTRR，并在启动日志打印结果：

```text
gfx: LFB write-combining (MTRR)
```

如果主板固件锁了 MTRR，或没有空闲变量 MTRR，会打印 `uncached`，这时仍会退回可用但较慢的路径。系统应用的最后一栏也会直接显示 `帧缓冲 WC` 或 `UC`，不用去看串口。

![系统面板显示帧缓冲 WC](perf-lfb-wc.png)

## 2. 每帧从 VRAM 回读 3 MiB 做差异比较

`gfx_present()` 之前为了只更新变化区域，直接对 **framebuffer** 做 `memcmp`，再决定复制哪块。这个逻辑在 QEMU 里没问题，但在实体机上：

- 读 VRAM 本身比读内存慢一个数量级；
- 每帧读 3 MiB，动画时每秒几十帧；
- 读和写一起把总线拖死。

现在改为在 RAM 里维护一份 `scan_shadow`，用内存和内存比较，只把差异块写回 VRAM。VRAM 不再被读取。

另外补了一个遗漏：启动 `fade_in()` 在首帧之后直接写扫描面，会让 shadow 过期；现在写完调用 `gfx_front_dirty()`，下一次整帧重发，避免出现暗块或残影。

## 3. 100 Hz 动画直接等于 100 次全屏软件合成

PIT 是 100 Hz，动画每 10 ms 推进一次，之前每个 tick 都可能 `paint()`。1024×768 的软件合成 + 全屏拷贝在实体机上不需要 100 fps。

现在合成器输出按约 50–60 fps 节流，动画仍按真实时间推进，不会变慢；输入、应用和日志线程让出 CPU。

## 涉及文件

- `kernel/gfx.c`：MTRR 启用、`scan_shadow`、`gfx_front_dirty()`、LFB 状态日志。
- `kernel/gfx.h`：`gfx_front_dirty()`、`gfx_lfb_wc()` 声明。
- `kernel/gui.c`：`fade_in()` 后失效 shadow、合成器帧率节流。

## 验证

2026-12-01，QEMU Q35 + AHCI + `-cpu qemu64`：

- 启动日志出现 `gfx: LFB write-combining (MTRR)`。
- 启动、窗口、Dock、控制中心、舞台管理器显示正常，无暗块、无残影。
- 鼠标移动后不会留下旧光标块。
- `F6` 舞台管理器切换正常。
- API6 安装 ISO 在空磁盘上完成 100% 安装并校验，重启后系统面板显示 `帧缓冲 WC`。
- 镜像 MD5 `e9ec0435030232d277a5eb8f8b7cfc62`；ISO MD5 `a0be4fab8e7bb3562a515facf5609a76`。

QEMU 不能代表实体机的 MTRR、VBE 和内存带宽，最终仍需在雷神 911Air 上复测。若实体机日志仍是 `uncached`，说明固件锁了 MTRR 或没有空闲槽位，需要改用 PAT 页属性映射；若已经是 WC 但仍卡，下一步应抓实体机的实际帧时间和 VBE 分辨率，而不是继续盲加动画。
