# Rust 内核模块与网络透明解码

本轮给 OmerataOS 补的是**内核/系统层缺的常用能力**：内核自己会解 gzip（模块用 Rust `no_std` 写），网络层对 HTTP/HTTPS 自动协商并透明解码 chunked 与 gzip，再把可观测性和一组常用网络命令接到 shell、`/proc` 和 System Monitor。

## 1. Rust `no_std` 解压模块

源码：`kernel/rust/netcodec.rs`（C 桥接：`kernel/rustmod.c` / `kernel/rustmod.h`）。

- 无 `std`、无 allocator：Huffman 表等临时缓冲通过内核 `kmalloc` / `kfree` 申请；不引入 libcore 的依赖，边界检查失败/panic 回调 C 侧 `omerta_rust_panic`（写 klog 后停机）。
- 实现内容：
  - gzip 头解析，跳过 FEXTRA、FNAME、FCOMMENT、FHCRC；
  - DEFLATE stored / fixed Huffman / dynamic Huffman 三种块；
  - 输出长度上限保护（`dcap`）、CRC32 与 ISIZE 校验，失败返回非零。
- 导出符号：`omerta_gunzip(src, slen, dst, dcap, &outlen)`、`omerta_rust_version(&len)`、`omerta_rust_gzip_sample(&len)`、`omerta_rust_selftest()`。
- 内嵌测试向量：fixed、dynamic、stored 三组 gzip 流，开机与 `ktest` 都会跑。
- 构建：`build.sh` 查找 `rustc`（PATH 或 `$HOME/.cargo/bin/rustc`），以
  `--edition 2021 --target i586-unknown-linux-gnu --crate-type=lib --emit=obj -C opt-level=s -C panic=abort -C relocation-model=static -C code-model=small`
  编译出 `build/obj/rust_netcodec.o`，链接进内核。
  - **必须用 i586 目标**：i686-unknown-linux-gnu 默认启用 SSE2，内核未保存 XMM 状态，启动第一条 `xorps %xmm0` 就会触发 `EXCEPTION 6`。
  - `--emit=obj` 不链接 libcore，若 `nm -u` 发现 `_R...` 边界检查符号，构建脚本生成汇编桩跳到 `omerta_rust_cold_panic`。
- 环境要求：`rustup target add i586-unknown-linux-gnu`；本轮实测 `rustc 1.100.0`。

## 2. 内核网络层透明解码

代码在 `kernel/net.c`：原 `net_http_get()` 改名 `net_http_get_raw()`，对外的新 `net_http_get()` 在拿到响应后调用 `http_decode_response(out, n, max)`。

- 请求：通用 HTTP 与 HTTPS 请求头追加 `Accept-Encoding: gzip`；百度 WAP 搜索的 HTTP/1.0 兼容路径保持原样。
- 解码：
  - 大小写不敏感匹配 `Transfer-Encoding: chunked` 与 `Content-Encoding: gzip`；
  - `chunked` 原地 `dechunk_inplace()`；`gzip` 用 `kmalloc` 临时缓冲调用 `omerta_gunzip()`，失败保留原文并在响应头写提示（klog 输出 `OmerataOS: gzip decode failed`）；
  - 重建响应头：只保留状态行、`Location:` 和所有 `Set-Cookie:` 行，追加 `X-Omerta-Decode:`（`gzip` / `chunked` / `chunked+gzip`）、`X-Omerta-Raw:`、`X-Omerta-Plain:`；
  - 两种编码都没有时原样返回，不增加状态头。
- 统计接口：`net_decode_stats()` 返回 `requests`、`gzip_ok`、`gzip_fail`、`chunked_ok`、`raw_bytes`、`plain_bytes`。
- 自检：`net_decode_selftest()` 构造合成 chunked+gzip 响应，校验解码后的 876 字节内容、响应头和 `Transfer-Encoding` 已被移除；同时 `rustmod_selftest()` 还会跑一遍。
- Cookie 兼容：重建响应头时保留全部 `Set-Cookie`；实测浏览器访问带 gzip + `Set-Cookie: dec_test=ok` 的页面后 `Ctrl+R`，服务器收到 `Cookie: dec_test=ok`。

## 3. 新增系统命令（终端 shell）

| 命令 | 作用 | 边界 |
| --- | --- | --- |
| `netstat` / `httpstat` | 打印解码统计：请求数、gzip 成功/失败、chunked 次数、线上正文、解码后正文、节省流量、Rust 模块版本 | 数据来自 `/proc/netstat` |
| `gunzip <file.gz> [out]` | 调用 Rust 模块解压到 `out`（缺省去掉 `.gz`），CRC32 + ISIZE 通过后才写盘 | 输入 ≤384 KiB，输出 ≤512 KiB |
| `ifconfig` / `ip` / `route` | 显示 `eth0`（e1000）、MAC、IPv4/掩码、网关、DNS、RX/TX 帧数与字节数 | 数据来自 `/proc/netdev` |
| `ping [-c N] host` | 解析域名或 IP 后发 ICMP Echo，打印逐包 rtt/ttl 与 min/avg/max、丢包率 | 默认 4 次；依赖 ICMP 回显（QEMU slirp 网关与公网域名均实测通过） |
| `wget <url> [path]` | 下载 HTTP/HTTPS 页面，跟随 301/302/303/307/308 的 `Location`（绝对 URL 与 `/` 根相对），落盘内核解码后的明文 | 正文 ≤384 KiB；最多 6 跳；默认保存到 `/home/user/<文件名>`，文件名为空时用 `index.html` |

`uname` 的版本行会显示 Rust 模块版本；`help`、`man` 和 Tab 补全表已同步。

## 4. `/proc` 与界面

- `/proc/netstat`：`requests / gzip_ok / gzip_fail / chunked_ok / raw_bytes / plain_bytes / saved_bytes / module`。
- `/proc/netdev`：`iface / ready / mac / ip / gateway / dns / rx_frames / tx_frames / rx_bytes / tx_bytes`。
- `kernel/vfs.c` 的 `gen_version` 标注 `C / i386 + Rust no_std`、`OMERATA-API-9`。
- 浏览器 `apps/browser_app.c` 读取 `X-Omerta-Decode`，状态行追加 `· gzip` 或 `· chunked+gzip`（保留原有 `· Cookie N`）。
- System Monitor `apps/sysmon_app.c` 读取 `/proc/netstat`，新增 `NETDEC` 行显示 `N gz · N chunk · N B`（B 为解码后字节数）；窗口高度调到 400，避免底部说明与 `NETDEC` 重叠。

## 5. 验证记录（QEMU q35 + e1000，2026-12-19）

- 启动日志：`rust: omerta-inflate 1.0 (Rust no_std) / rustc 1.100.0`；`httpdec: chunked+gzip raw=117 plain=876 hdr=90`；`rust: vector selftest ok (fixed + dynamic + stored); http chunked+gzip decode ok`。
- 浏览器：
  - `https://m.baidu.com/` 状态行显示 `· chunked+gzip`，正文正常；
  - 本地测试服 `http://10.0.2.2:8888/gz`（gzip + Set-Cookie）显示 `· gzip · Cookie N`，`Ctrl+R` 后服务端日志 `cookie='dec_test=ok'`；
  - `/both`（chunked+gzip）显示 `· chunked+gzip`，正文完整。
- 终端：
  - `gunzip /home/user/samples/gzip-demo.txt.gz`：258 B → 1177 B，CRC32 + ISIZE 通过，中文正常；
  - `ifconfig` 显示 `10.0.2.15/24`、网关 `10.0.2.2`、DNS `10.0.2.3`；
  - `ping -c 3 10.0.2.2` 3/3、丢包 0%；
  - `wget http://10.0.2.2:8888/gz /home/user/gz.html`：HTTP 200、2757 bytes、`内核解码 gzip`，落盘即明文；
  - `netstat` 显示请求数、gzip 成功/失败、chunked 次数与节省流量。
- `ktest`：12/12 通过，新增第 12 项「Rust 解压」（fixed/dynamic/stored 向量 + chunked+gzip 响应解码）。

![浏览器透明解码 gzip](rust-gzip.png)
![chunked + gzip](rust-chunked-gzip.png)
![gunzip](rust-gunzip.png)
![ifconfig / ping / wget](net-tools.png)
![System Monitor NETDEC](sysmon-netdec.png)
![ktest 12/12](ktest-12.png)

## 6. 已知边界

- 只解码正文；`Content-Encoding` 若为 br / deflate 等非 gzip 编码保持原样。
- `gunzip` / `wget` 使用固定大小内核缓冲（384 KiB / 512 KiB），不是流式解压；超限会报错。
- `wget` 只落盘，不做 HTML 渲染；HTTPS 走内核 BearSSL 栈，证书校验规则与浏览器一致。
- ICMP 只实现 Echo Request/Reply，不做 traceroute；需要宿主/网络允许 ICMP。
- Rust 模块只编译为 i586 目标并只覆盖 gzip/DEFLATE 解码，不替代 C 内核其余部分。