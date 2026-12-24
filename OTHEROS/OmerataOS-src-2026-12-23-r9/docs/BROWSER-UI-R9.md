# OmerataOS r9：浏览器显示真实网页 UI（宿主 Chromium 帧桥）

r8 之前 `browser.app` 是“原生 HTML → 文本”浏览器，虽然能抓取 HTTPS 页面并显示正文，但用户看到的是纯文本，不是网页排版、图片与 CSS/JS 渲染后的画面。r9 将浏览器改成 **薄客户端 + 宿主 Chromium 帧桥**：真实 HTML/CSS/JS 由宿主无头 Chromium 渲染，guest 拉取 760×432 RGB565 帧并直接用 `gfx_blit_rgb565` 显示；鼠标点击、滚轮、键盘输入回传给宿主页面。

宿主桥不可用（未启动 `tools/start_webview.sh`、超时或 502）时，自动回退到原有原生 TLS/HTTP + MuJS + 文本渲染路径，不破坏离线/无桥环境。

## 组成与数据流

| 文件 | 作用 |
| --- | --- |
| `tools/webview.py` | 宿主 Playwright + 无头 `/usr/local/bin/chromium`；固定视口 760×432，`/view?url=` 返回 760×432 小端 RGB565（656,640 B），`/click?x=&y=`、`/scroll?dy=`、`/key?k=` 返回操作后新帧；单击/回车若触发页面导航，会等待 URL 变化与 `domcontentloaded` 再截图；`/info` 返回当前标题/URL |
| `tools/http_proxy.py` | 宿主机 8888 端口；`/webview/*` 透传到 127.0.0.1:8889；guest 通过 slirp 的 `10.0.2.2:8888` 访问 |
| `tools/start_webview.sh` | 一键探活/拉起 8889（webview.py）与 8888（http_proxy.py），等待端口就绪后打印 ready |
| `apps/browser_app.c` | `browser_fetch()` 对 `http://`/`https://` 先尝试 `remote_try_navigate()`：`GET /webview/view?url=<encoded>`；成功则 `remote_mode=1` 显示真实帧，失败自动回退原生路径；`browser_click()` 把客户区内点击换算成页内坐标发 `/click`；`browser_wheel()` 发 `/scroll`；`browser_key()` 在页面获得焦点时把可打印字符、Backspace、Enter、Esc 转成 `/key`；窗口 820×610 @ (90,40)，客户区 792×554 可完整容纳 760×432 帧 |

启动方式（宿主机）：

```sh
cd /home/user/OmerataOS
./tools/start_webview.sh
```

QEMU 启动（必须带用户态网络和 e1000，guest 才可访问 `10.0.2.2`；完整路径）：

```sh
export LD_LIBRARY_PATH=/home/user/OmerataOS/tools/qemu/lib/x86_64-linux-gnu:/home/user/OmerataOS/tools/qemu/usr/lib/x86_64-linux-gnu
export QEMU_MODULE_DIR=/home/user/OmerataOS/tools/qemu/usr/lib/x86_64-linux-gnu/qemu
/home/user/OmerataOS/tools/qemu/usr/bin/qemu-system-i386 \
  -L /home/user/OmerataOS/tools/qemu/usr/share/qemu \
  -machine q35 -m 256 \
  -drive file=/home/user/OmerataOS/out/omerata.img,format=raw,if=ide,file.locking=off \
  -netdev user,id=n0 -device e1000,netdev=n0 \
  -vga std
```

打开桌面 Dock 最右侧 Browser 图标（首次点击激活 Dock，再点一次打开窗口），默认加载 `https://m.baidu.com/`，状态栏显示 `网页 UI · Chromium 760x432 实时渲染`。

## 操作

- **点击页面**：鼠标左键点击网页画面，发送 `/click?x=&y=`（页内坐标 0..759 × 0..431）。
- **输入**：点击页面输入框后直接键盘输入，可打印 ASCII、Backspace、Enter 回传 Chromium；`Esc` 切回地址栏聚焦。
- **地址栏**：地址栏获得焦点时输入 URL，Enter/`Go` 导航；`Ctrl+R` 重载；页面底栏提示 `Click/Wheel page  Esc address  Ctrl+R reload`。
- **滚动**：滚轮在页面上发送 `/scroll?dy=`。
- **回退**：宿主桥未启动时，自动用原有原生 TLS/HTTP + MuJS + `html_to_text` 显示文本，状态栏不再是 `网页 UI` 文案。

## 实测（QEMU q35 + 256 MiB + e1000/slirp，2026-12-23）

串口日志确认整条链路：`net: http url=http://10.0.2.2:8888/webview/view?url=https%3A%2F%2Fm.baidu.com%2F` → `net: done fin=1 len=656742`（HTTP 头 + 656,640 B 帧）。

| 步骤 | 请求 | 结果 |
| --- | --- | --- |
| 打开 Browser | `/webview/view?url=https%3A%2F%2Fm.baidu.com%2F` | 真实百度移动版首页 UI（Logo、搜索框、新闻流），状态栏 `网页 UI · Chromium 760x432 实时渲染` |
| 点击搜索框 | `/click?x=300&y=172` | 百度搜索输入页（输入框聚焦、返回箭头、登录查看历史） |
| 逐字输入 `qemu` | `/key?k=q` `/key?k=e` `/key?k=m` `/key?k=u` | 输入框显示 `qemu`，联想词列表实时刷新 |
| 按 Enter | `/key?k=%7BENTER%7D` | 页面提交并等待导航完成，返回真实搜索结果页（`qemu - 百度`，结果卡片、缩略图、筛选栏） |
| 点击结果链接 | `/click?x=71&y=182` | 触发跳转到 `baike.baidu.com/item/QEMU/1311178`；百度风控页在无头 Chromium 中显示空白，未作为验收项 |
| Ctrl+R | 再次 `/webview/view?url=...m.baidu.com%2F` | 重载正常 |

截图：

![百度移动版首页，真实网页 UI](r9-browser-home.png)
![点击搜索框后进入百度搜索输入页](r9-browser-input.png)
![逐字输入 qemu，联想词实时显示](r9-browser-suggest.png)
![按 Enter 后真实百度搜索结果页](r9-browser-results.png)

## 硬限制与说明

- **渲染在宿主**：Chromium 运行在宿主机（Linux），不是 guest 内核内；guest 只负责显示 760×432 RGB565 帧和回传输入。无宿主桥时自动回退原生文本浏览器。
- **单视口固定 760×432**：不支持页面缩放/高 DPI；窗口客户区固定显示完整一帧，不随窗口大小重新排版。
- **无多标签同步/下载/上传/音视频**：`browser.app` 原有本地标签、历史、书签仍保留，但 Chromium 页面里的新开标签页、文件上传/下载对话框、音视频播放未接通 guest。
- **地址栏同步**：点击链接或站内跳转后，guest 地址栏仍保留最初导航的 URL；`Ctrl+R` 重载的是该 URL。需要打开新网址时按 `Esc` 切回地址栏修改。
- **网络**：QEMU 用户态网络默认把 `10.0.2.2` 映射到宿主 loopback；`http_proxy.py` 监听 8888、`webview.py` 监听 8889，均为明文 HTTP（仅供本地 guest 使用）。无头 Chromium 受百度等站点风控影响时，部分页面可能显示空白或验证页。
- **内核未改**：r9 `kernel.bin` 仍为 1,011,162 B；修改集中在 `apps/browser_app.c`、`tools/webview.py`、`tools/start_webview.sh` 与文档/截图。