# 通用浏览器：任意域名、HTTP/HTTPS、重定向与地址归一化

这是 OmerataOS 当前的联网浏览器实现记录。和早期“只围绕百度特判”的版本不同，本版由 guest 自己完成 DNS、TCP、TLS 和 HTTP 读取，不经过宿主机代理，也不使用宿主 Chromium 远程帧。

## 结论

浏览器现在是一个**文本渲染型通用浏览器**：地址栏可以输入完整 URL、裸域名或裸关键词；任意域名解析后，HTTP/HTTPS 都能读取；301/302/303/307/308 自动跟随；百度搜索结果页仍保留卡片、详情、复制、翻页交互。

实测通过的路径：

| 输入 | 最终地址 | 结果 |
|---|---|---|
| `https://example.com` | `https://example.com` | HTTP 200，928 bytes |
| `example.com`（裸域名） | 自动补成 `https://example.com` | HTTP 200，928 bytes |
| `https://www.bing.com` | 302 到 `https://cn.bing.com/` | HTTP 200，19728 bytes |
| `http://github.com` | 301 到 `https://github.com/` | HTTP 200，393214 bytes |
| `omerataos`（裸关键词） | `https://m.baidu.com/s?wd=omerataos` | 百度搜索 8 条结果卡片 |
| 搜索结果详情里的“打开” | `https://baijiahao.baidu.com/...` | TLS 200，197754 bytes |

![通用 HTTPS：example.com](browser-bare-url.png)

![外站 HTTPS：Bing 重定向到 cn.bing.com](browser-external-bing.png)

![GitHub：HTTP 自动跳到 HTTPS](browser-github.png)

## 地址栏规则

`apps/browser_app.c` 的 `browser_start()` 在发请求前做归一化：

1. 已经带 `://` 的地址原样保留。
2. 没有 scheme 但包含 `.` 的输入，按裸域名处理，自动补 `https://`。例如 `example.com` → `https://example.com`。
3. 没有 scheme 且不包含 `.` 的输入，按搜索词处理，经 URL 编码后拼成 `https://m.baidu.com/s?wd=<query>`。例如 `omerataos` → 百度搜索。
4. 空地址回到 `https://m.baidu.com/`。

`url` 缓冲区从 128 扩大到 512，避免长 URL 被截断。

## 网络层

### DNS

`kernel/net.c` 的 `dns_make_query()` 生成标准 DNS 查询：

```text
QNAME: 标签序列 + 1 字节 0 终止符
QTYPE: 0,1  (A)
QCLASS: 0,1 (IN)
```

早先的实现只写了 `0,1,0,1` 四个字节，把 QNAME 终止符和错误的 qtype 混在一起，导致 QTYPE 变成 `0x0100`，slirp DNS 返回 `SERVFAIL`。修正后查询长度为 29 字节，`m.baidu.com`、`example.com`、`github.com` 都能解析。

`handle_udp()` 按**源端口 53** 匹配 DNS 响应，而不是只看目的端口；响应实际回到临时端口 40000。DNS 先试 DHCP 的 `10.0.2.3`，再试 `223.5.5.5`，另外保留 DNS-over-TCP 兜底。

### 通用 HTTPS 与证书链

`kernel/ca_bundle.c` 由系统 CA 包生成，包含 123 个 trust anchor。`net_https_get()` 使用：

```c
br_ssl_client_init_full(&tls_cc, &tls_xc, omerta_ca_tas, omerta_ca_num);
br_ssl_client_reset(&tls_cc, host, 0);
```

SNI 使用实际访问的主机名，不再写死 `www.baidu.com`。`br_x509_minimal` 需要当前时间；`days_from_civil()` 把 RTC 的年月日换算成 BearSSL 要求的“0 AD 起天数”，再调用 `br_x509_minimal_set_time()`，避免了 `BR_ERR_X509_TIME_UNKNOWN (53)`。

证书校验失败会明确返回 BearSSL 错误号，不做跳过证书校验。当前 TLS 版本为 1.2，TLS 1.3-only 站点不在支持范围。

### HTTP 与重定向

`net_http_get()` 已删除“优先走宿主 `10.0.2.2:8888` 代理”的分支，也不再固定百度 IP。除百度 WAP 搜索这个兼容边缘外，所有主机都走 `parse_ip_literal()` 或 `dns_lookup()`。

通用请求使用 HTTP/1.1、Chrome 131 UA、`Accept`/`Accept-Language`、`Connection: close`；百度搜索路径保持 HTTP/1.0 和 `baiduboxapp/13.30.0.10`，以拿到可解析的 WAP 结果页。

浏览器侧新增：

- `resp_code()` 读取状态码；
- `header_value()` 读取 `Location`；
- `urlinit()` / `urljoin()` 处理绝对 URL、`//host/path`、`/path` 和相对路径；
- 最多跟随 5 次 301/302/303/307/308；
- 支持 chunked body，剥离响应头后用 `html_to_text()` + `compact_text()` 渲染为可滚动文本。通用 HTTP/HTTPS 请求还会自动带 `Accept-Encoding: gzip`，由内核 `net_http_get()` 透明解开 `Transfer-Encoding: chunked` 与 `Content-Encoding: gzip`（Rust `no_std` 模块，见 [`RUST-NETCODEC.md`](RUST-NETCODEC.md)）；浏览器状态行显示 `· gzip` 或 `· chunked+gzip`，如果内核没有解码则浏览器自身的 `dechunk_body()` 仍作为兜底。

![百度 WAP 搜索：裸关键词直接出结果](browser-search-generic.png)

## 百度搜索交互层

百度搜索结果仍走已有的结构解析，而不是把整页压成一段文字：

- `parse_baidu_results()` 遍历 `<article>`，从 `data-click-info` 的 `extra` 字段取真实 URL，两次 `pct_decode` 还原；
- 标题取 `<!--s-text-->` 到 `<!--/s-text-->`，摘要取 `s-data` JSON 中的 `"text":"..."`；
- 单页最多 8 条卡片，显示序号、蓝色标题、绿色域名和两行摘要；
- 点击卡片打开详情弹窗，弹窗提供“打开 / 复制 / 返回”；
- “复制”写 guest 剪贴板；“上一页 / 下一页”按 `pn=0/10/20...` 重新请求；
- 百度搜索兼容边缘固定为 `182.61.201.244`（`wap.n.shifen.com`），其他域名照常走 DNS。

![搜索结果详情](browser-result-detail.png)

![从结果详情打开外站](browser-result-open.png)

## Cookie 会话

浏览器现在带一个最小的会话 Cookie jar：

- 响应头里的每条 `Set-Cookie` 都会按“主机 + name=value”存进 jar，落盘在 `/home/user/browser-cookies.txt`，重启后自动加载（`cookie_load()`）。
- 发请求前按主机做后缀匹配（`a.example.com` 会带上 `example.com` 的 Cookie），拼成 `Cookie: k=v; k2=v2`，通过 `appapi.net_set_cookie()` 交给内核；内核在请求头末尾插入该行，请求完成后清空。
- 状态栏在有 Cookie 时追加 `· Cookie N`，N 是 jar 里的条目数。
- jar 上限 24 条、单条 180 字节，超出后按 FIFO 淘汰；不处理 `Domain` / `Expires` / `Secure`，只按主机名和路径根作用域保存。

实测（本地测试服务，`10.0.2.2:8000`）：`/set` 返回 `Set-Cookie: omerata=ok`，随后 `/show` 收到 `Cookie: omerata=ok`。

![Cookie 会话实测：第二次请求带上 omerata=ok](browser-cookie.png)

## 刷新与自定义端口

- `Ctrl+R` 重新加载当前地址，复用同一套 `browser_fetch()` 路径（会重新带上 Cookie）。
- URL 现在解析显式端口：`http://host:8000/path` 连 8000，`https://host:8443/` 连 8443，`Host:` 头会带上非默认端口；不写端口仍走 80/443。

## 多标签、页内查找、本地文件

- 标签状态是 `tab_url[6][512] + tab_scroll[6] + tab_n/tab_cur`，切换标签时保存当前 URL 与滚动位置，再 `browser_start()` 重新加载目标标签（页面缓冲只有一份，换标签等于重新取一次）。
- 快捷键：`Ctrl+T` 新建、`Ctrl+W` 关闭（只剩一个标签时回到首页）、`Tab` 切到下一个；工具栏右上角「标签 N/M」打开面板，行内点 `x` 关闭。
- 查找用 `ci_find()` 做大小写不敏感的子串匹配，逐行扫 `text[]` 记录命中行号，`find_step()` 只改 `scroll`；正文渲染时命中行画 `0xFFF2AE` 底色。查找条占用正文顶部 28 px，`top` 会同步下移，避免遮住第一行。
- 地址栏以 `/` 开头或 `file://` 开头时进入本地模式：`fs_readfile()` 读进 `page`，若首行是 `HTTP/` 就跳到空行后的正文，chunked 先 `dechunk_body()`，再交给 `html_to_text()`。本地模式不初始化网络，也不受 DNS/TLS 影响。
- `Ctrl+S` 调 `download_current()`：HTML 保存前剥离响应头、解开 chunked；下载面板里 `.html` 条目走本地模式打开，`.url` 条目解析 `URL=` 行后 `nav_to()`。

## 边界

- 这是文本渲染器，不是完整 DOM/CSS 引擎；不执行复杂 JS，不加载图片，排版只保留可读文本。GitHub、Bing 这类站点能看到标题和正文片段，但不会得到完整网页外观。
- TLS 仅 BearSSL TLS 1.2；TLS 1.3-only、HTTP/2、客户端证书未实现。
- Cookie 只是会话级最小实现：不解析 `Domain`/`Expires`/`Secure`/`SameSite`，不做跨子域共享（只做后缀匹配），也不支持 `HttpOnly` 语义。
- 未实现 POST、表单、下载和图片解码。
- 百度首页使用 CA 链 HTTPS；百度 WAP 搜索为了拿到可解析结果页，仍走固定边缘的 HTTP/1.0 兼容路径。
- `bili_fetch()` 的宿主桥接代码仍留在源码里，但正常 `http://` / `https://` 地址不会再进入该路径。

## 复现

构建：

```bash
cd /home/user/OmerataOS
PATH=/home/user/OmerataOS/tools/nasm/usr/bin:$PATH /home/user/OmerataOS/build.sh
```

QEMU 启动：

```bash
cd /home/user/OmerataOS
QEMU_MODULE_DIR=$PWD/tools/qemu/usr/lib/x86_64-linux-gnu/qemu \
LD_LIBRARY_PATH=$PWD/tools/qemu/usr/lib/x86_64-linux-gnu:$PWD/tools/qemu/lib/x86_64-linux-gnu \
/home/user/OmerataOS/tools/qemu/usr/bin/qemu-system-i386 \
  -machine q35 -device ahci,id=ahci -device qemu-xhci -device usb-tablet \
  -device AC97,audiodev=snd -audiodev wav,id=snd,path=/tmp/ac97.wav \
  -snapshot -drive file=out/omerata.img,format=raw,if=none,id=hd0 \
  -device ide-hd,drive=hd0,bus=ide.0 -m 512 -smp 2 -accel tcg,thread=multi \
  -cpu qemu64 -vga std -display none -serial file:/tmp/qemu.log \
  -monitor unix:/tmp/mon.sock,server,nowait \
  -qmp unix:/tmp/qmp.sock,server,nowait \
  -L /home/user/OmerataOS/tools/qemu/usr/share/qemu
```
