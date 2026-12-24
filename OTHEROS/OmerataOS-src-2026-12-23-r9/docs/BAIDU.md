# OmerataOS 联网百度：实现、复现与边界

> 本文是百度专项记录，保留搜索结果卡片/详情/翻页的实现细节。通用浏览器（任意域名、CA 证书链、重定向、裸 URL 归一化）已经落地，见 [`BROWSER.md`](BROWSER.md)。

这份文档只记录百度路径已经实测通过的细节，不把“能打开首页”说成“搜索已经修好”。

## 结论

OmerataOS 的 guest 现在可以自己联网访问百度，并在浏览器里显示真实搜索结果。

- 首页：`https://m.baidu.com/`，BearSSL TLS 1.2 + 完整 CA 链校验，guest 直连 443。
- 搜索：在地址栏输入 `https://m.baidu.com/s?wd=关键词`，浏览器把它改写成百度 App 的 HTTP 搜索地址，guest 直连 `182.61.201.244:80`。
- 实测返回：`HTTP/1.0 200 OK`，读取 340000 字节，页面渲染出 `omerataos - 百度`、结果摘要、站点名和日期。
- 全程不依赖宿主机 HTTP 代理，不使用宿主 Chromium 远程帧，也不是本地索引页。

![真实搜索结果](baidu-search.png)

## 两条路径

### 1. 首页 HTTPS

`kernel/net.c` 里的 `net_https_get()`：

1. `net_tcp_open(host, 443)` 建立 guest TCP。
2. BearSSL `br_ssl_client_init_full()`，使用 `kernel/ca_bundle.c` 的 123 个 CA trust anchor 做完整证书链校验；SNI 为实际主机名。
3. 发送 HTTP/1.1 GET，读回响应。
4. 实测 `tls: read total=85226`，页面文本显示“百度一下 / 登录 / 我的关注 / 我的收藏 / 皮肤中心 / 用户反馈 / 设置”。

这里曾经有一个关键 bug：`handle_ip()` 把以太网 padding 算进了 IP payload，TLS 首包前 5 字节变成 `00 00 00 00 00`，BearSSL 报 `BR_ERR_UNSUPPORTED_VERSION (3)`。修复是按 IP total length 截断：

```c
int tot = (p[2] << 8) | p[3];
if (tot >= hl && tot <= len) len = tot;
```

修复后首包变成 `16 03 03 00 57`，握手成功。

### 2. 搜索 HTTP

`apps/browser_app.c` 的 `baidu_is_search_url()` 识别 `/s?wd=` 或 `/s?word=`，抽出查询词并 URL 编码，改写成：

```text
http://m.baidu.com/from=0/s?word=<query>&rsv_bp=0&pn=<页码>
```

`kernel/net.c` 的 `net_http_get()` 对 `m.baidu.com` 不使用 DNS，直接固定到：

```text
182.61.201.244   wap.n.shifen.com
```

请求使用 HTTP/1.0、`Host: m.baidu.com`、`User-Agent: baiduboxapp/13.30.0.10`、`Connection: close`。这条路径返回 `HTTP/1.0 200 OK`；同样请求打到 `182.61.200.108` 会 302 到安全验证。

浏览器拿到响应后：

1. `dechunk_body()` 处理 `Transfer-Encoding: chunked`。
2. `compact_text()` 合并连续空行，避免百度 HTML 的换行把正文推出屏幕。
3. `gfx_text()` 按 UTF-8 行渲染，中文不再退化成单个 `r` 或空白。
4. 搜索读取上限 340000 字节，足够显示第一页和多页结果。

## 交互层：结果卡片、详情、复制、翻页

搜索响应不再整页压成一段文本，而是先由 `parse_baidu_results()` 解析出结构化结果，再交给卡片视图：

- 结果条目：遍历百度 WAP 的 `<article>`，从 `data-click-info` 的 `extra` 字段取双重百分号编码的真实 URL，两次 `pct_decode` 还原；标题取 `<!--s-text-->` 到 `<!--/s-text-->`；摘要取 `<!--s-data:{...}-->` JSON 注释中的 `"text":"..."`，并处理 `\"`、`\\`、`\n`、`\u` 转义。单页最多 8 条。
- 结果页：每条是独立卡片，显示序号、蓝色标题、绿色域名和两行摘要。点击整张卡片打开详情弹窗，弹窗里显示完整标题、域名、URL、摘要，以及“打开 / 复制 / 返回”三个按钮。
- 复制：`复制` 调用 guest 的 `clip_set()`，状态栏显示“链接已复制到剪贴板”。
- 翻页：底部“上一页 / 下一页”按 `pn=0/10/20...` 重新请求百度，页码和总条数显示在右上角；`上一页` 在第一页置灰。
- 返回：详情弹窗的 `返回` 关闭弹窗回到结果卡片页，不重新发请求。
- 点击命中：卡片使用 `res_hit_y[]` 记录每张卡在内容区的起始 y，结合 `content_top_local` 和 `search_footer_y` 做命中测试；翻页后重新解析并重排。

![搜索结果卡片](baidu-results-cards.png)

![结果详情弹窗](baidu-result-detail.png)

### 已修掉的翻页崩溃

第一版点“下一页”会触发：

```text
ring3: fault 14 err=7 eip=20037ef ... 
ring3: app 'browser' faulted, sandboxed and stopped
```

`objdump` 反查 `0x20037ef` 落在 `html_to_text` 区间。根因是 `decode_entity()` 的签名把 `html_to_text` 的文本输出下标 `op` 当成了局部单字符 `ch` 的数组下标，写成 `out[(*op)++]`；翻到第二页后 `op` 已经很大，直接写穿 ring3 栈。修复为只写 `out[0]`：

```c
static void decode_entity(const char **pp, char *out)
{
    if (ci_starts(*pp, "&amp;")) { out[0] = '&'; *pp += 5; return; }
    ...
    out[0] = **pp; (*pp)++;
}
```

修复后 `browser.app` 从 293772 字节变为 293452 字节，第二页 `pn=10` 实测正常显示 8 条结果，卡片、详情、复制、返回、上一页全部可用。

## 为什么搜索不走 HTTPS

百度会对 BearSSL 和 mbedTLS 的 TLS 1.2 客户端返回 302 到 `wappass.baidu.com/static/captcha/tuxing_v2.html` 或 `bioc-static.cdn.bcebos.com` 的安全验证页。宿主机 curl 用相同请求头、强制 TLS 1.2 能拿到 200，说明百度在按 TLS 指纹/客户端栈识别，不是单纯缺 Cookie 或 Referer。

已经试过且不解决问题的做法：

- 补 `Referer: https://m.baidu.com/`、完整 Chrome 请求头、ALPN `http/1.1`。
- 改 `https://m.baidu.com/from=0/s?word=...`、`/s?wd=`、`/s?word=`。
- BearSSL 与 mbedTLS 两套 TLS 1.2 栈，均被 302。
- mbedTLS 强制 TLS 1.3 收到 fatal alert；没有接入 guest。

所以当前选择是：**首页 HTTPS，搜索 HTTP**。这不是“假装联网”，但搜索内容在链路上是明文，敏感搜索不应依赖这条路径。

## 复现

构建：

```bash
cd /home/user/OmerataOS
PATH=/home/user/OmerataOS/tools/nasm/usr/bin:$PATH /home/user/OmerataOS/build.sh
```

启动 QEMU（完整可执行文件路径）：

```bash
cd /home/user/OmerataOS
QEMU_MODULE_DIR=/home/user/OmerataOS/tools/qemu/usr/lib/x86_64-linux-gnu/qemu \
LD_LIBRARY_PATH=/home/user/OmerataOS/tools/qemu/usr/lib/x86_64-linux-gnu:/home/user/OmerataOS/tools/qemu/lib/x86_64-linux-gnu \
/home/user/OmerataOS/tools/qemu/usr/bin/qemu-system-i386 \
-machine q35 -device ahci,id=ahci -device qemu-xhci -device usb-tablet \
-device AC97,audiodev=snd -audiodev wav,id=snd,path=/tmp/ac97.wav \
-snapshot -drive file=/home/user/OmerataOS/out/omerata.img,format=raw,if=none,id=hd0 \
-device ide-hd,drive=hd0,bus=ide.0 -m 512 -smp 2 -accel tcg,thread=multi \
-cpu qemu64 -vga std -display none -serial file:/tmp/qemu.log \
-monitor unix:/tmp/mon.sock,server,nowait -qmp unix:/tmp/qmp.sock,server,nowait \
-L /home/user/OmerataOS/tools/qemu/usr/share/qemu
```

进入桌面后打开 Dock 里的 Browser，在地址栏输入：

```text
https://m.baidu.com/s?wd=omerataos
```

正确标志：

- 串口日志出现 `net: resp=[HTTP/1.0 200 OK`。
- 串口日志出现 `net: done fin=0 len=340000`。
- 浏览器内容区显示 `百度搜索 “omerataos”`、第 1 页 6 条结果；每张卡片有蓝色标题、绿色域名和两行摘要。
- 点“下一页”后 URL 变成 `...&pn=10`，第 2 页显示 8 条结果，不再崩溃；点“上一页”回到第 1 页。

## 限制

- `m.baidu.com` 的 IP 是硬编码的备用边缘。百度换 IP 或该边缘失效时会退回 302；需要换一个 `wap.n.shifen.com` 的 A 记录再测。
- 搜索只读前 340000 字节；单页最多保留 8 条，翻页可用，但不能保证覆盖百度的全部结果。
- 结果详情里的“打开”对站外 HTTP/HTTPS 仍受 guest DNS 和证书链限制；站外链接请用“复制”，不要把“打开”当成通用网页浏览器。
- 当前是文本渲染，不执行百度页面的 DOM 和表单；“在百度搜索框里打字”仍然要通过浏览器地址栏输入搜索 URL。
- 搜索走 HTTP 明文，不适合敏感查询。
- QEMU `sendkey` 对部分大写字母会丢键，自动测试曾把 `OmerataOS` 打成 `merata`；这是测试脚本的限制，真实键盘输入不受影响。
- 宿主机 curl 走代理 `10.1.169.156`，guest 走 QEMU slirp 直连，两者出口不同；不能用宿主 curl 的 200 来证明 guest 也能 200，必须以 guest 串口日志和截图为准。
