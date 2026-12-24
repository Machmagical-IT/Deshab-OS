# 无日志启动画面与透明 PNG Logo

本轮把开机画面从“纯跑码日志”改成干净的品牌启动页：**屏幕不再打印任何启动日志文字**，只显示居中 Logo 和底部一条细进度条；Logo 直接使用用户发来的透明背景 PNG。

## 实现

- `kernel/bootlogo.png`：原始上传文件（1024×1024 RGBA，透明背景）。
- `tools/mklogo.py`：把 PNG 用 LANCZOS 缩到 384×384，归一化全透明像素的 RGB，再按扫描行做 RGBA RLE 编码：
  - 文件头：`OLOG` + `u16 width` + `u16 height`；
  - 每行重复：`u16 run_len` + `u8 r,g,b,a`，直到铺满一行。
  - 输出 `kernel/embed_logo.bin`（50,198 字节，8365 个 run）。
- `kernel/embed.asm`：新增 `embed_logo_start` / `embed_logo_end`，`incbin "embed_logo.bin"` 进内核 `.rodata`；r4 构建内核体积 979,234 B（1913 扇区，占 4 MiB 装载窗口 23.3%）；r5 为 987,978 B（1930 扇区，23.6%）；r6 为 1,003,922 B（1961 扇区，23.9%）。 r7 为 1,011,098 B（1976 扇区，24.1%）。
- `kernel/embedded.c/.h`：导出 `embed_logo_start` / `embed_logo_end` / `embed_logo_size()`。
- `kernel/bootui.c`：
  - `bootui_begin()` 填深色底 `RGB(6,7,9)`，解码 RLE 并以 alpha 合成到屏幕：`alpha==255` 用 `gfx_fill`，半透明边缘用 `gfx_blend`，全透明像素跳过，因此背景透明生效。
  - 不再有日志缓冲区、时间戳、状态栏文字或 `gfx_text` 调用；`bootui_step()` 只更新底部进度条，并把诊断信息继续写到**串口/内核日志**（dmesg 仍可查，屏幕不可见）。
  - 进度条仍是居中的 440×6 白色圆角细条 + 深色轨道。

## 重新生成 Logo

替换 `kernel/bootlogo.png` 后执行：

```bash
python3 tools/mklogo.py kernel/bootlogo.png kernel/embed_logo.bin 384
./build.sh
```

## 实测

- QEMU 启动截图：深色背景中央为透明底双色圆环 Logo，无任何 `[ OK ]`/日志文字；底部仅保留进度条。
- 启动流程、自动 DHCP、终端与桌面功能均正常。

![无日志启动画面与透明 Logo](docs/boot.png)