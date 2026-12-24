# OmerataOS

一个从零手写的 32 位 x86 操作系统：**两阶段引导 + C 内核 + VBE 图形界面 + 可读写 ext4 + 应用 API + 毛玻璃 UI + Intel e1000 网络 + AHCI/Q35 + 原始硬盘镜像（.img）**。内核只保留驱动、窗口管理和基础应用，可选应用以 `/bin/*.app` 的形式放在 ext4 卷上，由内核加载。

开机是一屏无日志的品牌启动画面：深色背景中央直接显示透明背景的圆环 Logo，底部只有一条细圆角进度条，屏幕不打印任何启动日志文字（诊断信息仍写入串口/内核日志）；结束后淡入桌面：白色窗口、半透明顶栏、黑色玻璃 Dock、蓝色控件。

![开机](docs/boot.png)
![桌面](docs/desktop.png)

**当前版本：OmerataOS Preview Build Flow**

## 最新：浏览器显示真实网页 UI（r9，宿主 Chromium 帧桥）

- **从纯文本浏览器升级为真实网页 UI**：`browser.app` 对 `http://`/`https://` 先请求宿主桥 `http://10.0.2.2:8888/webview/view?url=...`，宿主 `tools/webview.py`（Playwright + 无头 Chromium，固定视口 760×432）返回小端 RGB565 帧（656,640 B），guest 用 `gfx_blit_rgb565` 直接显示 HTML/CSS/JS 渲染后的真实画面；窗口调整为 820×610 @ (90,40)，客户区 792×554 可完整容纳一帧。宿主桥未启动/超时/502 时自动回退到原有原生 TLS/HTTP + MuJS + 文本渲染路径。
- **完整交互回传**：点击页面发 `/click?x=&y=`（页内坐标）；滚轮发 `/scroll?dy=`；点击输入框后键盘字符、Backspace、Enter 发 `/key?k=` 给 Chromium；`Esc` 切回地址栏，`Ctrl+R` 重载。`webview.py` 在点击/Enter 触发导航时等待 URL 变化 + `domcontentloaded` 再截图，保证搜索结果页直接返回最终画面。
- **宿主一键启动**：新增 `tools/start_webview.sh`，探活并拉起 8889（webview.py）与 8888（http_proxy.py）；QEMU 需带 `-netdev user,id=n0 -device e1000,netdev=n0`。
- **实测**（QEMU q35 + 256 MiB + e1000/slirp）：打开 Browser 显示真实百度移动版首页（`网页 UI · Chromium 760x432 实时渲染`）→ 点击搜索框进入输入页 → 逐字输入 `qemu` 实时联想 → Enter 显示真实百度搜索结果页（结果卡片/缩略图/筛选栏）；串口确认 `view?` 返回 `len=656742`（头 + 656,640 B 帧）。`browser.app` 304,556 B，`kernel.bin` 1,011,162 B 未变；重打 `out/omerata-installer.iso` 68,218,880 B。详见 [`docs/BROWSER-UI-R9.md`](docs/BROWSER-UI-R9.md)。

![百度移动版首页：真实 HTML/CSS UI（宿主机 Chromium 渲染）](docs/r9-browser-home.png)
![点击搜索框进入输入页](docs/r9-browser-input.png)
![输入 qemu 实时联想词](docs/r9-browser-suggest.png)
![Enter 后真实百度搜索结果页](docs/r9-browser-results.png)

## 上一版：移植 QuickJS 引擎（r8，`qjs.app` ring-3 JavaScript REPL）

- **完整 QuickJS 2026-06-04 引擎**：把 Fabrice Bellard 的 QuickJS 以 **freestanding** 方式编译进 OmerataOS（32 位 x86，无 libc / libm / libgcc / pthread），作为独立 ring-3 应用 `/bin/qjs.app` 从桌面 Dock 打开：**QuickJS REPL 窗口**（640×440，深色圆角控制台 + 白色标题栏）。浏览器（MuJS）保持不变，两者并存。上游 `apps/quickjs/` 仅 `quickjs.c` 第 71 行一处补丁（`__OMERATA__` 下关闭 `CONFIG_ATOMICS`）。
- **自写 freestanding 适配层 `apps/qjs_port/`**：6 MiB 私有堆池分配器（16 字节块头、首适配+切分+合并+原地 realloc、导出已用/总字节）；完整字符串/`strtol` 家族/完整 `vsnprintf`（`%lld/%llu/%f/%g/%e/%p`）/`qsort`/`bsearch`；RTC 注入的 `time/gmtime/localtime/timegm/mktime/gettimeofday`（带 `tm_gmtoff`）；x87 + 纯 C 版全部 libm（宿主机对拍 `ALL MATH OK`）；手写 64 位除/取模 `__udivmoddi4` 等（系统无 32 位 libgcc）。链接后 `nm -u` 为 0。
- **REPL 运行时 `apps/qjs_app.c`**：`JS_NewRuntime2` + 自定义 `JSMallocFunctions`（JS 堆上限 5 MiB、GC 阈值 1 MiB、标题栏实时显示 `used / 6.00 MB`）；注入 `print/console.log/info/warn/error/gc/qjsVersion`；对象结果走 `JS_JSONStringify`；未捕获异常红色 `!! Uncaught …`；每次求值后 `JS_ExecutePendingJob` 排空 Promise/async 微任务；`JS_SetInterruptHandler` 4 秒看门狗中断 `while(true){}` 后界面可继续响应。键盘支持 Enter/Backspace/Ctrl+L 清屏/Ctrl+C 取消/Ctrl+P、N 历史/Ctrl+V 粘贴；单行输入 256 字节、8 条历史、16 KiB 输出环形缓冲、400 视觉行回滚。
- **内核集成**（`kernel/gui.c` 3 行）：开机 `app_load_external("/bin/qjs.app")` 预加载到槽位 1，Dock 出现 QuickJS 图标（倒数第二个深色 `>_` 图标，Browser 左边），`gui: registered 19 apps`；`build.sh` 新增 QuickJS 编译段并写入 `/bin/apps.sha256`（6 images）。槽位切换保存/恢复整个 12 MiB 窗口（含堆池），切到 Browser 再切回后 REPL 历史与堆状态保持，继续求值 `40+2=42`。
- **实测**（QEMU 11 + q35）：算术/数组 map/对象 JSON/`Math.sqrt(2)`/`0.1+0.2`/字符串/循环 5050/BigInt `2n**64n`/30 位大数除法/RegExp/`console.log`/`Date`（Tue Dec 22 2026 … GMT+0800）/Set+sort/Promise `.then→print`/try-catch/未捕获 TypeError/20000 对象堆 1.75 MB→`gc()` 回 0.14 MB/`while(true){}` 约 4 秒中断后 `1+1=2` 全部正常；槽位切换回归通过。`qjs.app` 805,996 B；`kernel.bin` 1,011,162 B（1975 扇区，占 4 MiB 窗口 24.1%）；重打 `out/omerata-installer.iso` 68,218,880 B。详见 [`docs/QUICKJS-R8.md`](docs/QUICKJS-R8.md)。

![QuickJS 窗口初始状态：完整 banner 与 0.14 / 6.00 MB 堆计数](docs/r8-qjs-repl.png)
![基础 REPL：算术、数组、JSON、sqrt、字符串、循环、BigInt、Date](docs/r8-qjs-demo1.png)
![进阶特性：Set/sort、大数除法、RegExp、Promise + print、try/catch](docs/r8-qjs-features.png)
![20000 个对象：标题栏堆 1.75 / 6.00 MB](docs/r8-qjs-heap.png)
![GC 后堆回落到 0.14 / 6.00 MB](docs/r8-qjs-gc.png)
![死循环 4 秒后被看门狗中断，随后 1+1=2 恢复正常](docs/r8-qjs-interrupt.png)

## 上一版：内核漏洞审计与修复（r7）、堆尾金丝雀与安全审计计数

- **修复 8 处内核内存安全问题**：① syscall 73 `audio_info` 缺 `user_ptr_ok`，ring3 可传内核地址造成任意内核写 → 校验 `sizeof(os_audio_t)`；② syscall 79 `net_set_cookie` 只校验 1 字节，`net_set_cookie_header` 按 479 字节读可越界泄露内核内存 → 改 `str_ok(a1, 480)`；③ `ext4.c` `extent_map` 的 `eh_entries` 来自磁盘未钳制（根最多 4 项、块 `(block_size-12)/12`），子块号未校验可回绕 → 钳制 + `eh_depth>4` 拒绝 + `blk<fi.blocks`；④ `fs_mount` 超级块零校验（伪造 `log_block_size` 致 4096 栈缓冲溢出、`blocks_per_group==0` 除零、块数回绕）→ 校验 block size 仅 1024/2048/4096、几何字段非零、`blocks*block_size ≤ 46,104,576`，`fs_read_bytes` 加分区硬边界；⑤ `split_parent` 对 >63 字符的单级名字用 `strcpy` 溢出调用者 `name[64]` → 入口拒绝；⑥ shell `cmd_write/cmd_mkdir/cmd_rm` 的 `full[128]` 在深 cwd 下拼接溢出 → 统一 `make_abs` + `full[200]`；⑦ `make_abs`/`canonical`/`shell_set_cwd` 无界写（`canonical` 忽略 max，8×39 字符组件可写 319 字节进 `canon[160]` 并溢出全局 `cwd`）→ 全部按 max 截断，`cd` 超长报 `cd: path too long`；⑧ `handle_tcp` 首次调试日志固定读 `p[hl..hl+7]`，短载荷越界读 → 载荷 ≥8 才打 8 字节；`handle_ip` 丢弃 `tot<hl` 畸形包。
- **内核堆金丝雀**（`kernel/string.c`）：每块尾部 16 字节金丝雀（魔数+`块地址^魔数`+异或常量+取反，步长保持 16 字节对齐）；`kmalloc` 命中过大空闲块时切分；`kfree` 时检测越界写（`tail canary broken`）、**双重释放**（`double free blocked`）、非堆/损坏指针，释放前用 `0xDD` 覆盖载荷投毒；`heap_block_size/heap_stats/heap_check` 提供存活块大小查询与完整结构巡检（魔数、对齐、金丝雀、空闲链表）。
- **安全审计**（`kernel/ksec.c/.h`）：`bad_ptr`、`heap_overflow`、`heap_double_free`、`heap_bad_free`、`ext4_bad`、`net_bad` 六个计数，`user_ptr_ok` 每次拒绝都计入 `bad_ptr`；新增命令 `heapcheck`（堆巡检报告）、`secstat`（审计计数 + 堆检查）、`secprobe`（经真实 `syscall_dispatch` 对 case 73/79 传内核映像/堆/页表/未映射地址，验证全部返回 -1 且 `bad_ptr` 至少 +5，`NULL` 清 Cookie 仍允许）；新增 `/proc/heap`、`/proc/sec`，`/proc` 增至 18 项。
- **自检**：`ktest` 增至 19 项，新增第 19 项「堆保护/指针」（故意写坏 32 字节块的金丝雀→`kfree` 检出并计数；再次释放被拦；非堆指针被计数；`heap_check()` 一致；`user_ptr_ok` 边界自检）。实测 **19/19**。
- **实测**：`heapcheck` 开局 41 块（38 用/3 空/链表 3）`一致性 OK`，跑完 ktest 后仍 OK 且累计拦截 越界写 1/重复释放 1/非法释放 1；`secprobe` 5/5 拒绝、`bad_ptr 0→5`、PASS；60 字符长目录三级嵌套（完整路径 132 字节，超过旧 `full[128]`）下 `mkdir/write/rm/cd` 正常，70 字符单级目录名被拒并计 `ext4_bad=1`；浏览器回归 `https://m.baidu.com/` TLS 443 直连、81087 B `chunked+gzip` 渲染正常；UEFI 启动到 `gui: desktop loop`。当前 `kernel.bin` 1,011,098 B（1976 扇区，占 4 MiB 窗口 24.1%）。详见 [`docs/SECURITY-R7.md`](docs/SECURITY-R7.md)。

![heapcheck 与 secprobe：5 个非法指针探针全部被拒，bad_ptr 0→5](docs/r7-heapcheck-secprobe.png)
![ktest 19/19：新增第 19 项「堆保护/指针」](docs/r7-ktest.png)
![ktest 后 heapcheck 仍一致，secstat 显示越界写/双释放/非法释放各拦截 1 次](docs/r7-secstat.png)
![浏览器回归：TLS 直连 m.baidu.com，chunked+gzip 解码渲染](docs/r7-browser.png)

## 上一版：内核包过滤防火墙 `fw`、计划任务 `cron`

- **内核防火墙 `fw`**（`kernel/fw.c` / `fw.h`）：16 槽首条匹配规则表（`allow|deny` × `tcp|udp|icmp|any` × 目的端口），无命中时按 `default in` / `default out` 策略决定；出站钩子在 `ip_send_ex()` 开头、入站钩子在 `handle_ip()` 头部解析后，用协议 + 目的端口匹配，ARP 不过滤。每次修改立即写回 `/home/user/.fw.conf`，开机在 `net_init` 之前读回；统计入/出站通过、丢弃与每条规则命中数。命令：`fw`、`fw add allow|deny tcp|udp|any <端口|any>`、`fw add allow|deny icmp`、`fw del <n>`、`fw flush`、`fw default in|out allow|deny`、`fw on|off`；新增 `/proc/fw`。
- **cron 计划任务**（`kernel/cron.c` / `cron.h`）：解析 `/home/user/.crontab`（缺失回退 `/etc/crontab`）五段式规则 `分 时 日 月 周 命令`，支持 `*`、单值、范围 `a-b`、列表、步长 `/n`（含 `*/n`、`a-b/n`），周字段 7 归一到周日；最多 8 条任务。桌面主循环每帧调用 `cron_tick()`，分钟翻转时匹配并 `klog`，再经 `shell_auto()` 把命令送进终端 shell 执行（支持 `>` 重定向），输出留在终端回滚区；开机自动读表，串口日志 `cron: loaded N jobs`。命令：`cron`/`cron list`、`cron reload`、`cron run <n>`、`cron on|off`；新增 `/proc/cron`。
- **自检**：`ktest` 增至 18 项，新增「防火墙」（首条匹配、通配端口、默认策略与回落默认）与「cron 解析」（`*`、`*/15`、范围、列表、高分钟位 58、周 7 归一、非法输入拒绝、到期谓词）；同时缩短了几条过长描述避免终端行溢出。实测 18/18。
- **实测**：`fw add deny tcp 80` 后 `wget http://example.com/` 立即 `TCP connect failed`（`fw: drop out proto=tcp port=80`、出站丢弃 5、规则命中 5），`fw del 1` 后同命令 200 + 577 B；`fw add deny icmp` 后 `ping -c 1 10.0.2.2` 100% 丢包；crontab 写入两条任务后等到整点自动执行（串口 `cron: run job 1 at 17:46:00: echo cron-ok`、`cron: run job 2 ... wget ...`，`wget` 落盘 577 B）；不敲键重启后 `fw: loaded 1 rules`、`cron: loaded 2 jobs` 并在下一分钟再次自动触发。当前 `kernel.bin` 1,003,922 B（1961 扇区，占 4 MiB 窗口 23.9%）。详见 [`docs/FW-CRON.md`](docs/FW-CRON.md)。

![fw add deny tcp 80 后 wget 被拦截，规则命中与出站丢弃计数](docs/r6-fw.png)
![fw add deny icmp 后 ping 请求超时 100% 丢包](docs/r6-fw-icmp.png)
![cron 任务在 17:46:00 自动执行两条命令后的状态](docs/r6-cron.png)
![/proc/cron 内容](docs/r6-cron-proc.png)

## 上一版：TCP 可靠传输层（重传/RST/窗口）、`ss` 与 `/proc/tcp`

- **TCP 状态机与重传**（`kernel/net.c`）：`CLOSED/SYN_SENT/ESTABLISHED/FIN_WAIT/RESET` 五态；ISN 改为随开机时间变化；SYN 3 s 内每 600 ms 重试；12 段 × 1200 B 环形重传队列，RTO 300 ms 起指数退避（封顶 2400 ms）、6 次重传无 ACK 判连接死亡；3 个重复 ACK 触发快速重传；对端零窗口时发零窗探测；累计 ACK 用回绕安全比较推进 `snd_una`，部分 ACK 保留整段重发。
- **RST 收发**：收到 RST 立即中止连接（上层 read/write 返回 -1，不再空等超时）；对关闭端口/旧连接的来包按 RFC 793 回 RST，让对端快速拆链；`net_tcp_close()` 的 FIN 未确认会在 300 ms 后重发一次。
- **可靠 write 与窗口/MSS 跟踪**：`net_tcp_write()` 按 `min(1200, 对端 MSS, 对端窗口-在途)` 分片并等队列排空（TLS/HTTPS 路径）；SYN|ACK 里解析对端 MSS（钳 536..1460）；每个收包刷新对端通告窗口。
- **连接可见性**：新增 `ss`（别名 `tcpstat`）与 `/proc/tcp`：状态、四元组、`snd_una/snd_nxt/rcv_nxt`、窗口/MSS/RTO、在途字节与段数，以及开机累计的重传/SYN 重试/快速重传/超时/重复 ACK/RST 收发/注入丢弃/提交/确认/接收字节/连接成败。
- **丢包注入调试**：`tcptest <0-8>` 让接下来 n 个新数据段只入队不上线，串口打印 `inject drop` 与 `retransmit … try=n rto=…`，可现场验证重传后下载仍成功。
- **自检**：`ktest` 增至 16 项（新增「TCP 重传」：序号回绕、队列推进、部分 ACK、环形复用、超长拒绝；临时队列改静态分配，避免 14 KiB 结构溢出 8 KiB 任务栈）；每项结果同时写内核日志（`ktest: <名> OK/FAIL`），串口与 `dmesg` 可核对。实测 16/16。
- **实测**：`tcptest 1` + `wget http://example.com/` 注入丢包后 RTO 重传成功落盘；`wget https://example.com/` TLS 可靠 write 回归 HTTP 200 + chunked+gzip 解码；`wget http://10.0.2.2:9/` 被 RST 拒绝立即报错（`rst_rx 1`、`open_fail 1`）。当前 `kernel.bin` 987,978 B（1930 扇区，占 4 MiB 窗口 23.6%）。详见 [`docs/TCP.md`](docs/TCP.md)。

![注入丢包重传 + RST 拒绝后的 ss 状态与累计统计](docs/r5-ss-final.png)
![HTTPS 可靠 write 回归：200 + chunked+gzip 内核解码](docs/r5-wget-tls.png)

ktest 16/16、`inject drop → retransmit → RST` 全链路以串口逐项日志为准（`ktest: <名> OK` ×16、`tcp: inject drop …`、`tcp: retransmit … try=1 rto=300`、`tcp: RST received, connection aborted`），摘录见更新说明与 [`docs/TCP.md`](docs/TCP.md)。

## 上一版：4 MiB 内核窗口、ARP/hosts/DNS 缓存

- **解除 1 MiB 装载上限**（`kernel/layout.h`）：内核镜像窗口改为 4 MiB（`0x100000..0x500000`）；`.bss` 固定在 `0x500000..0x600000`（上限 1 MiB，启动时校验）；页目录 `0x600000`、页表 `0x601000`、BSP 栈顶 `0x620000`、AP 栈顶 `0x700000` 向下（8×8 KiB）、heap1 `0x700000..0x1F00000`（24 MiB）、heap2 从 96 MiB 起、UEFI 临时页表 `0x680000`。virtio-blk / virtio-scsi 的 DMA arena 也全部迁到新地址，顺带消除了旧 VSCSI arena 落在内核镜像内的隐患。
- **动态内核扇区与磁盘布局**：`boot/stage2.asm` 不再写死 2048 扇区，`k_sectors` 占位由 `build.sh` 在链接后按实际 `kernel.bin` 大小回填；当前 `kernel.bin` 979,234 B（1913 扇区，占 4 MiB 窗口 23.3%）。ext4 分区由 LBA 2112 后移到 **LBA 8256**（90048 扇区 / 46,104,576 B，11256 个 4 KiB 块），ESP 仍在 LBA 98304，总大小 64 MiB；BIOS 硬盘、CD、软盘、UEFI 的常量同步更新。
- **ARP 缓存**：`kernel/net.c` 增加 16 项邻居缓存（TTL 300 s），`arp_resolve` 先查缓存，ARP 请求与应答都会学习发送者，并对发往本机 IPv4 的 ARP 请求直接应答；新增 `net_arp_list/set/flush` 接口。
- **hosts 静态解析**：新增 `/etc/hosts`（`127.0.0.1 localhost`、`10.0.2.2 host.lan gateway.lan`、`10.0.2.3 dns.lan`、`10.0.2.15 omerata.lan omerata`），支持 `#` 注释、一行多别名、大小写不敏感；解析优先级为 IPv4 字面量 → `/etc/hosts` → DNS 缓存 → DNS 查询，`net_resolve_ex()` 返回来源编号。
- **DNS 正缓存**：16 项，按应答 TTL 钳制到 30..3600 s，过期自动失效；`host` / `nslookup` 显示解析结果与来源，`ifconfig` 显示 ARP 与 DNS 缓存统计。
- **终端与 `/proc`**：新增 `arp`（列出邻居表 / `arp -d` 清空 / `arp <ip> <aa:bb:cc:dd:ee:ff>` 静态写入）、`host`、`nslookup`；新增 `/proc/arp`，`/proc/netdev` 增加 8 个缓存统计字段；`raceprobe` 改读 `EXT4_LBA+2` 并校验 ext4 魔数 `ef53`。
- **自检与安装回归**：`ktest` 增至 15 项，新增「ARP/hosts」探针；实测 15/15 通过。ISO 安装到 64 MiB 空盘后整盘 CRC32 通过，输出镜像与 `out/omerata.img` SHA256 一致；UEFI 启动（OVMF pflash）进入桌面。详见 [`docs/NET-CACHE.md`](docs/NET-CACHE.md)。

![mem 与 hosts/DNS 解析](docs/r4-hosts-dns.png)
![ARP 邻居表与 ping](docs/r4-arp-ping.png)
![ARP 静态表项与 ifconfig 缓存统计](docs/r4-ifconfig-cache.png)
![ktest 15/15](docs/ktest-15.png)

## 上一版：DHCP 自动续租/租约持久化、手动网络配置、无日志透明 Logo 启动页

- **T1/T2 自动续租与过期重获取**（`kernel/net.c`、`kernel/gui.c`）：桌面主循环每 10 ms 节流调用 `net_dhcp_tick()` 并排空网卡 RX；到 T1 发 unicast REQUEST 续租，到 T2 发 broadcast REQUEST 重绑定，每 2 s 重试；收到 ACK 刷新租约并保存，收到 NAK 或租约到期则清空字段、删除租约文件并自动 DISCOVER 重新获取。新增 `timer_epoch()` 把 RTC 本地时间换算为 UTC 秒。
- **租约持久化**：每次 bind/renew/rebind 写入 `/home/user/.dhcp.lease`（`OMDHCP1` 文本：IP/掩码/网关/DNS/服务器/租期/T1/T2/到期/MAC）；开机 `net_dhcp_boot()` 校验 MAC 与到期时间后直接恢复未过期租约（`net: dhcp restored … remaining …s`），后续按 T1/T2 与服务器确认；过期或损坏文件则走完整 DISCOVER。静态配置、`release`、NAK、过期都会删除租约文件并清零 `/proc/netdev` 的旧租约字段。
- **内核 DHCP 客户端**（`kernel/net.c/.h`）：开机自动 DISCOVER/OFFER/REQUEST/ACK 获取 IPv4、掩码、网关、DNS、租期；UDP 68→67 广播，失败保留原配置并回退，超时 1200 ms。新增 `net_dhcp()`、`net_dhcp_boot()`、`net_dhcp_tick()`、`net_dhcp_release()`、`net_set_config()`、`net_parse_ip()` 与 DHCP 选项解析/租约文本解析自检。
- **掩码/网关路由**：`ip_send_ex()` 支持广播 MAC、按 `netmask` 判断同网段、非同网段走 ARP 解析后的网关 MAC；修复旧遗留 TCP FIN/ACK 在静态配置后触发递归 `net_poll()` 重入同一 RX 槽位导致的内核异常（先消费描述符再分发）。
- **终端命令**：`ifconfig [eth0 <ip>[/prefix] [mask] [gateway] [dns]]` 支持关键字/位置参数静态配置；`dhcp [status|renew|release]` 获取/续租/释放，`status` 显示剩余时间、T1/T2、续租成功/失败/过期计数与持久化状态；`/proc/netdev` 增加 `netmask`、`dhcp`、`dhcp_server`、`lease_s`、`t1_s`、`t2_s`、`lease_age_s`、`lease_remaining_s`、`renew_stage`、`renew_ok`、`renew_fail`、`expired`、`persisted`；`ktest` 增至 14 项。详见 [`docs/DHCP.md`](docs/DHCP.md) 与 [`docs/DHCP-LEASE.md`](docs/DHCP-LEASE.md)。
- **无日志启动画面 + 透明 Logo**（`kernel/bootui.c`、`kernel/bootlogo.png`、`tools/mklogo.py`）：屏幕不再输出 `[ OK ]` 等启动日志文字；用户提供的 1024×1024 透明 PNG 被转为 384×384 RLE RGBA 嵌入内核，居中叠加在深色背景上并保留 alpha 透明效果；底部只留进度条。详见 [`docs/BOOT-SPLASH.md`](docs/BOOT-SPLASH.md)。

![dhcp status：自动续租与持久化](docs/dhcp-lease-status.png)
![ifconfig 显示 DHCP 自动续租状态](docs/dhcp-ifconfig.png)
![/proc/netdev 新字段](docs/dhcp-netdev.png)
![租约文件内容](docs/dhcp-lease-file.png)
![静态配置后租约字段清零](docs/dhcp-static-cleared.png)
![release 后租约字段清零](docs/dhcp-release.png)
![ping 与 /proc/netdev](docs/dhcp-ping.png)
![ktest 14/14](docs/ktest-14.png)

## 上一版：Rust 内核解压、内核网络透明解码、系统工具

- **Rust `no_std` 内核模块**：新增 `kernel/rust/netcodec.rs`（`omerta-inflate 1.0`），无 `std`、无动态分配器依赖，用内核 `kmalloc` 申请 Huffman 表；实现 gzip 头（含 FEXTRA/FNAME/FCOMMENT/FHCRC）、stored/fixed/dynamic DEFLATE、CRC32 + ISIZE 校验，导出 `omerta_gunzip()` 给 C 内核调用。`build.sh` 自动用 `rustc --target i586-unknown-linux-gnu` 编译，并为未链接的 `libcore` 边界符号生成 panic 桩。
- **内核网络层透明解码**：所有通用 HTTP/HTTPS 请求自动带 `Accept-Encoding: gzip`；`net_http_get()` 在返回前解开 `Transfer-Encoding: chunked` 与 `Content-Encoding: gzip`，保留 `Location` 和全部 `Set-Cookie`，重建响应头并附加 `X-Omerta-Decode` / `X-Omerta-Raw` / `X-Omerta-Plain`。浏览器、`wget` 以及后续应用拿到的都是明文正文，不需要各自实现解压。
- **新增系统命令**：`netstat`（别名 `httpstat`）显示解码请求数、成功/失败、chunked 次数、线上字节与解码后字节；`gunzip <file.gz> [out]` 调 Rust 模块解压并校验 CRC；`ifconfig`（别名 `ip` / `route`）显示网卡、IP、网关、DNS 与收发计数；`ping [-c N] host` 发 ICMP Echo 并统计 rtt/丢包；`wget <url> [path]` 最多跟随 6 跳重定向并落盘已解码的明文。
- **新增 `/proc` 接口**：`/proc/netstat` 与 `/proc/netdev`，System Monitor 新增 `NETDEC` 实时行（`N gz · N chunk · N B`），浏览器状态行显示 `· gzip` / `· chunked+gzip` 徽标。
- **自检**：`ktest` 增至 12 项，新增 Rust 解压探针（fixed/dynamic/stored 向量 + chunked+gzip 响应解码）；实测 12/12 通过。详细说明见 [`docs/RUST-NETCODEC.md`](docs/RUST-NETCODEC.md)。

![浏览器透明解码 gzip 并保留 Cookie](docs/rust-gzip.png)
![chunked + gzip 响应](docs/rust-chunked-gzip.png)
![gunzip 解压校验](docs/rust-gunzip.png)
![ifconfig / ping / wget](docs/net-tools.png)
![System Monitor NETDEC](docs/sysmon-netdec.png)
![ktest 12/12](docs/ktest-12.png)

## 上一版：浏览器多标签、页内查找、本地 HTML

- **多标签**：最多 6 个标签，`Ctrl+T` 新建、`Ctrl+W` 关闭、`Tab` 轮换；右上角「标签 N/M」点开就是标签面板，点行切换、点 `x` 关闭。每个标签记住自己的 URL 和滚动位置。
- **页内查找**：`Ctrl+F` 打开查找条，输入即高亮所有命中行，`Enter` 下一个、`Ctrl+Z` 上一个、`Esc` 关闭；查找条把正文下移 28 px，不会盖住第一行。
- **本地 HTML**：地址栏直接输入 `/home/user/xxx.html` 或 `file:///...` 就从 ext4 读文件渲染；文件开头如果带 HTTP 响应头会自动跳过，`Transfer-Encoding: chunked` 也会解开。
- **保存页面**：`Ctrl+S` 保存当前页，现在只存响应正文（剥离头部、解开 chunked），下载面板里点 `.html` 条目可直接重新打开，点 `.url` 条目会跳回原网址。

![多标签面板](docs/browser-tabs.png)
![页内查找命中高亮](docs/browser-find.png)
![空白标签提示](docs/browser-empty-tab.png)

## 更早：Cookie 会话、Ctrl+R、512 GiB 大磁盘识别

- **浏览器 Cookie**：响应头 `Set-Cookie` 按主机存进 24 条容量的会话 jar，落盘 `/home/user/browser-cookies.txt`；后续请求自动带 `Cookie:` 头，状态栏显示 `· Cookie N`。实测本地 `/set` → `/show` 往返拿到 `omerata=ok`。
- **Ctrl+R 刷新**：复用当前地址重新走完整 `browser_fetch()`，重定向、Cookie、文本渲染都重新执行。
- **自定义端口**：`http://host:8000/`、`https://host:8443/` 现在会真的连对应端口，`Host:` 头带上非默认端口；此前端口被直接丢弃，只能访问 80/443。
- **512 GiB 盘终于认得对**：AHCI `IDENTIFY` 之前把字节偏移当字偏移、LBA48 还做了 32 位以上的移位，512 GiB 盘被报成 0x0FFFFFFF 扇区（128 GiB 上限）。改成标准字 60/61 与 100/101 解析后，安装器显示 `512.0 GiB`，设备管理器“存储”页显示 `1073741824 扇区 / 512.0 GiB`。
- **安装器能用 USB 鼠标**：安装器模式补上 `uhci_init()` / `xhci_init()`，QEMU 的 `usb-tablet` 绝对坐标可以点按钮，不必再靠 PS/2 相对位移。
- **容量文案统一 GiB**：安装器磁盘页、确认页、安装进度页和设备管理器总览都按 GiB 显示；大于 64 MiB 的盘明确标注“系统占用前 64 MiB，其余 … 保持未分配”。

![安装器识别 512 GiB](docs/installer-512g.png)
![安装完成](docs/installer-done-512g.png)
![设备管理器：512.0 GiB](docs/device-storage-512g.png)
![Cookie 会话实测](docs/browser-cookie.png)

## 上一版：通用浏览器，任意域名 + HTTP/HTTPS + 重定向

- 地址栏不再只认百度：完整 URL、裸域名、裸关键词都能处理。`example.com` 自动补 `https://`；`omerataos` 自动转成百度搜索；空地址回百度首页。
- guest 自己完成 DNS、TCP、TLS 和 HTTP 读取，走 `kernel/net.c` 的通用网络层；不使用宿主 HTTP 代理，也不使用宿主 Chromium 远程帧。
- DNS 修复了 QNAME 终止符/QTYPE/QCLASS 布局，查询长度 29 字节；任意域名可解析，响应按源端口 53 接收。
- HTTPS 改为完整 CA 链校验：`kernel/ca_bundle.c` 内置 123 个 trust anchor，`br_ssl_client_init_full()` 按实际主机名发 SNI，并用 RTC 时间满足 `br_x509_minimal_set_time()`。TLS 1.2；证书错误会明确报错，不跳过校验。
- HTTP 已删除宿主代理优先分支和百度固定 IP；通用请求 HTTP/1.1，百度 WAP 搜索保留 HTTP/1.0 兼容路径。301/302/303/307/308 最多跟随 5 跳，支持 `//host/path`、`/path` 和相对 `Location`。
- 实测：`https://example.com` 200 / 928 B；`https://www.bing.com` 302 到 `https://cn.bing.com/` 200 / 19728 B；`http://github.com` 301 到 `https://github.com/` 200 / 393214 B；裸关键词 `omerataos` 出 8 条百度结果卡片；结果详情里“打开”可进入 `baijiahao.baidu.com` 外站。
- 百度搜索仍保留结果卡片、详情、复制、上一页/下一页；WAP 搜索兼容边缘固定为 `182.61.201.244`，其他域名正常走 DNS。

![通用浏览器：裸域名自动 HTTPS](docs/browser-bare-url.png)
![外站 HTTPS：Bing](docs/browser-external-bing.png)
![裸关键词百度搜索](docs/browser-search-generic.png)

完整实现、复现命令与边界见 [`docs/BROWSER.md`](docs/BROWSER.md)。


## 最新：MuJS 原生 JS 引擎 + 真正的 32px 大字

- **大字号不再放大 16px 点阵**：`gfx_text(..., 2)` 现在直接命中 `cjk32.dat` 的 32×32 4bpp 字形；ASCII 也改为原生 `font16x32`。此前“硬件概览”是把 16px 灰度图整块 2× 复制，边缘会糊成 2×2 方块，这是本次修复的根因。
- **32px 覆盖扩到应用**：`tools/mkcjk2.py` 现在同时扫描 `kernel/*.c`、`apps/*.c` 和 `tools/rootfs/www/*.html`，设备管理器、浏览器等外部 app 的标题字也进入 32px 图集。
- **MuJS 原生 JS 引擎**：浏览器不再使用 jsmini 手写解释器，改为在 ring3 内链接 MuJS ES5.1 引擎（`apps/mujs/` + `apps/mujs_port/` + `apps/mujs_bridge.c`）。支持数组、对象、JSON、RegExp、闭包、try/catch 和 `var`；`let/const` 在词法层按 `var` 兼容处理。本地页实测输出 `JS OK - MuJS | 1+2+3+4=10 | twice(7)=14 | map=2,4,6,8 | JSON={"doubled":[2,4,6,8],"engine":"MuJS","sum":10} | regex=true`。细节与边界见 [`docs/JS-ENGINE.md`](docs/JS-ENGINE.md)。
- **品牌统一**：启动菜单、安装器、README、默认账户统一为 `OmerataOS` / `omerata`，不再使用旧名称，也不再把产品名写成带空格的 `Omerata OS`。

![32px 大字](docs/font-32px.png)
![MuJS 本地页实测](docs/browser-mujs-local.png)


## 桌面能力扩展：Dock、CAS 安装器、锁屏

这一轮继续把“像桌面系统”补上：

- **Dock 右键菜单**：右键图标弹出玻璃菜单，`Remove from Dock` / `Keep in Dock` 控制该应用是否出现在 Dock，写入 `dockhid` 持久化。
- **AppInstaller**：系统内建安装器，扫描 `/home/user/Apps/*.capp`，只允许通过它把 CAS 包发布到 `/bin/<id>.app`。
- **installer-only API**：`OMERATA-API-2` 新增 `install_request`、`install_allowed`、`writefile`、`lock_now`、`is_locked`、`dock_visible`、`dock_set_visible`。外部应用调用 `writefile` 写 `/bin/` 会被拒绝（返回 -3），安装只能走 AppInstaller。
- **Omerata Dev**：内置应用编辑器，可直接写 CAS 文本包、`Ctrl+S` 保存到 `/home/user/Apps/hello.capp`，再 `Install via AppInstaller`。
- **本地账户与锁屏**：启动时可选锁屏；全屏高斯模糊 + 深色 tint + 玻璃卡片，显示大时钟、账户头像、密码框、错误提示。默认账户 `omerata / omerata`，设置里可开关启动锁屏、调整自动锁时长并 `Lock now`。
- **设置新增 Users & Lock、Apps & Installer**：控制启动锁屏、自动锁、允许安装策略，并可直接打开安装器/Dev。
- **图标重绘**：System 改为银色显示器，Settings 改为 macOS 风格银灰齿轮，Browser 改为白色罗盘。Notification Centre 不再注册到 Dock/Launchpad。

![锁屏](docs/lock-screen.png)
![桌面](docs/desktop-pre101.png)


## PRE1.0.1：Plan A SMP、UHCI 兼容、通知中心

这一版把双核真正带进桌面，并把通知做成可被应用调用的系统能力。

### Plan A：BSP + AP，BSP 独占 legacy 设备
`kernel/smp.c` 扫描 ACPI MADT、启用 BSP LAPIC、把 AP trampoline 放到 `0x6000`，用 INIT/SIPI 拉起 AP。AP 入口设置 `TPR=0x20`，屏蔽 0x20–0x2F 全部 legacy PIC 向量与 LINT0/LINT1，因此 PIT、PS/2、UHCI 只可能落在 BSP。`timer_irq()` 与 `uhci_poll()` 还有 `smp_is_bsp()` 守卫，从结构上保证单 owner，而不是靠时序。

实测 `-smp 2` 串口：
`smp: ap 1 online, lapic id 1` / `smp: 1 ap(s) started` / `smp: plan-a active: bsp owns pic/timer/uhci, aps take ipi 0x30`。
System 面板显示 `CPUs 2 cores`、`APs online 1`。AP 目前是 park + IPI 响应，不参与窗口调度；不把它说成已经有多核并行任务。

### UHCI 兼容
UHCI 控制器在双核下正常初始化；修掉了 `timer_delay_ms()` 依赖 IRQ 的问题（改为直接读 PIT 通道 0 忙等），因此即使 UHCI 控制传输卡住也会超时返回，不再冻结整个启动。挂 `usb-tablet` 时控制器能初始化、系统继续进入双核桌面，串口给出 `uhci: ctrl 80/6 ret=-2` 后回退；tablet 枚举本身仍未成功，输入继续由 PS/2 提供。没有把“能启动”说成“tablet 已工作”。

![UHCI + SMP 桌面](docs/uhci-smp.png)

### 通知与通知 API
新增 `kernel/notify.c/.h`：
- API：`appapi.notify_post(title, body, icon)`，外部 `.app` 与内置应用共用；
- 4 条横幅队列 + 14 条历史环形队列；
- 横幅背景每帧调用 `gfx_frost_live(..., blur=18)`，对横幅下方的窗口/壁纸做实时二维降采样高斯模糊，再加半透明白色 tint；
- 进入 280 ms 用 `ease_out_back`（带 overshoot 的弹出），停留 5.2 s，退出 240 ms 用 `ease_in_cubic`；
- Settings 新增 Notifications 页：总开关、弹簧动画/实时高斯模糊/队列说明、发送测试通知；
- 新增内置应用 Notification Centre（520×440），列出最近通知、相对时间，并可再发一条测试通知。通知被静音时只进历史、不出横幅。

![通知横幅：实时高斯模糊 + 弹出动画](docs/notify-banner.png)

![Notification Centre](docs/notification-centre.png)


### PRE1.0.1：通知文字抗锯齿、qemu64 / 主流 CPU

通知标题不再直接放大 8×16 点阵，而是把 24×48 灰度字形用双线性 alpha 重采样到 16×32（`gfx_text_aa()`）；正文继续用 3×3 box filter 降到 8×16。横幅标题、Notification Centre 行标题都走这条路径，斜线和圆弧边缘是连续灰度，不是硬阶梯。

CPU 侧不依赖 AVX、SSE4、TSC 或 x2APIC：启动只用 `cpuid` 探测长模式，FPU 走 x87，计时走 PIT。默认启动脚本改用 `-cpu qemu64`，同时实测 `-cpu qemu64`、`-cpu Nehalem`、`-cpu Haswell`、`-cpu max` 都能双核进桌面；真实机器可直接用 `-cpu host` 或原生启动。

![qemu64 + 通知抗锯齿](docs/pre101-banner.png)

![Notification Centre 抗锯齿标题](docs/pre101-notifications.png)

---

## Preview 0.9：曲线窗口过渡、Dock 弹跳、Virtio-GPU 2D

这一轮把桌面动画和显示后端补上，版本号从 `1.0` 改为 `Preview 0.9`。

### 1. macOS 风格曲线过渡

窗口打开不再只是线性淡入：`win_rect()` 用 `ease_out_cubic` 驱动一个二次曲线路径，窗口从 Dock 图标的 74×56 小矩形出发，沿弧线抬升、放大，最后落到目标窗口矩形，历时 320 ms；关闭时用 `ease_in_cubic` 沿反弧线缩回 Dock 图标。窗口内容、阴影和标题栏一起参与几何插值，不是截图缩放。

### 2. Dock 图标先跳两下再出窗

`app_launch()` 现在先进入 `launch_pending`：点击 Dock 后 420 ms 内图标做两次抛物线弹跳（每次 22 px 幅度），弹跳结束才创建窗口并开始 320 ms 曲线过渡。启动瞬间的 `gui: launch browser: two dock hops` / `window opens` 会写进串口日志。

![Dock 弹跳](docs/dock-hop.png)
![窗口从 Dock 曲线展开](docs/window-emerge.png)

### 3. Virtio-GPU 2D 渲染后端

新增 `kernel/virtio_gpu.c`：走 modern virtio-pci 的 common/notify capability，协商 `VIRTIO_F_VERSION_1`，建立 control queue，创建 1024×768 `B8G8R8A8_UNORM` resource、挂接 3 MiB guest backing、`SET_SCANOUT`，每帧用 `TRANSFER_TO_HOST_2D` + `RESOURCE_FLUSH` 提交。GUI 的 `paint()` 在 GPU 可用时把整个合成目标切到 GPU backing（`gfx_target_begin`），绘制完再 flush；没有 virtio-gpu 时自动回退 VBE LFB。

```bash
./run-gpu.sh     # -vga none -device virtio-vga，唯一的显示就是 GPU scanout
```

实测串口：`vgpu: display info rc=0`、`vgpu: resource 1024x768 B8G8R8A8 ready`。这不是 3D/virgl 加速，也没有 GPU shader；它是 2D resource + host scanout 的后端，窗口和 Dock 动画的合成仍在 guest 内完成，输出走 virtio-gpu。

![Virtio-GPU 桌面](docs/virtio-gpu-desktop.png)

### 4. POSIX 文件 API 子集

新增 `kernel/posix.h` / `kernel/posix.c`：`open`、`read`、`write`、`lseek`、`close`、`unlink`，带 `O_RDONLY/O_WRONLY/O_RDWR/O_CREAT/O_TRUNC/O_APPEND` 与 `errno`。它是内核内链接的 POSIX 风格文件 API，不是完整 libc，也没有用户态 syscall ABI；启动时会做一次 `/README.txt` 的 open/read/close 自检，串口输出 `posix: open/read/close /README.txt -> 32 bytes`。

### 5. 仍然未完成

- Virtio-GPU 只有 2D resource/scanout，无 3D、virgl、GPU 合成；动画合成仍在 guest。
- POSIX 只是文件 API 子集，不是 libc/syscall 兼容层。
- 远程 Chromium 浏览器依赖宿主机 `tools/webview.py` + `tools/http_proxy.py`；guest 内仍无原生 JS/DOM/CSS/TLS/媒体栈。
- UHCI HID tablet 枚举仍 STALL，输入继续用 PS/2；视频连续播放未实现。

## 1. 快速开始

```bash
cd /home/user/OmerataOS
./build.sh            # 编译引导 + 内核，生成 out/omerata.img
./run.sh              # QEMU 启动（需要 qemu-system-i386）
```

依赖：`nasm`、`gcc`（支持 `-m32`）、`binutils`、Rust 工具链（`rustc`，需先 `rustup target add i586-unknown-linux-gnu`，用于编译 `kernel/rust/netcodec.rs`）、`qemu-system-i386`、`e2fsprogs`（`mkfs.ext4`）、`python3-pil`（重新生成字体时用）。

> 镜像目录所在文件系统若不支持 QEMU 的文件锁，运行参数要带 `file.locking=off`（`run.sh` 已包含）。

### Q35 + AHCI 启动配置

```bash
cd /home/user/OmerataOS
LD_LIBRARY_PATH=tools/qemu/usr/lib/x86_64-linux-gnu:tools/qemu/lib/x86_64-linux-gnu \
QEMU_MODULE_DIR=/home/user/OmerataOS/tools/qemu/usr/lib/x86_64-linux-gnu/qemu \
/home/user/OmerataOS/tools/qemu/usr/bin/qemu-system-i386 \
  -L tools/qemu/usr/share/qemu \
  -machine q35 -m 256 -smp 1 -accel tcg,thread=single \
  -drive file=out/omerata.img,format=raw,if=ide,file.locking=off \
  -vga std -display gtk \
  -netdev user,id=n0,guestfwd=tcp:10.0.2.100:8888-cmd:/home/user/OmerataOS/tools/proxy.sh \
  -device e1000,netdev=n0
```

要点：

- **机器类型必须是 `q35`**，磁盘用 `if=ide` 挂到 ICH9 SATA（QEMU 会出现在 `00:1f.2`，内核按 PCI class `0x0106`、function 2 扫描）。
- **显示必须用 `-vga std`**：内核走 VBE 1024×768×32，`virtio-gpu` / `-vga none` 不在支持范围。
- **`-smp 1`**：Q35 + TCG 多核在早期启动阶段会明显变慢；单核最稳，进入桌面后可再调。
- **`file.locking=off`**：镜像所在文件系统不支持 QEMU 文件锁时必需。
- 首次冷启动在 TCG 下较慢（约 40–50 秒才进桌面），不是死机；串口会持续输出 `gui:` 日志。

---

## 2. 磁盘布局（omerata.img，64 MiB 原始镜像）

| LBA | 偏移 | 内容 |
|-----|------|------|
| 0 | 0 KiB | **stage1**：512 字节 MBR，INT 13h 扩展读加载 stage2 |
| 1–32 | 0.5 KiB | **stage2**：16 KiB 实模式引导（A20 / VBE / 内核装载 / 进保护模式） |
| 64–8255 | 32 KiB | **kernel.bin 装载窗口**：8192 扇区（4 MiB），实际文件 1,011,098 B / 1976 扇区（r7），链接地址 `0x100000`；`.bss` 位于 `0x500000..0x600000` |
| 8256–98303 | 4 MiB + 32 KiB | **ext4 分区**：90048 扇区（46,104,576 B），4 KiB 块、extent 树、无日志、无 metadata_csum，卷标 `OMERATA`；`/bin/browser.app` 与 `/www/index.html` 都在这里 |
| 98304–131071 | 48 MiB | **EFI 系统分区**：16 MiB FAT16，`\EFI\BOOT\BOOTX64.EFI` |

块设备按 **virtio-blk → AHCI（ICH9/Q35）→ ATA PIO** 顺序探测；Q35 下走 AHCI，读写 LBA 8256 起的 ext4 分区。AHCI 使用 IDENTIFY 和 PIO READ/WRITE SECTORS 命令（QEMU 的 ICH9 对 READ/WRITE DMA EXT 的 PRDT 路径不返回数据，PIO 路径稳定）。

> **4 MiB 内核窗口（r4）**：`kernel/link.ld` 的 `.text` 位于 `0x100000`，`.bss` 固定在 `0x500000`，镜像上限 `0x500000`（4 MiB / 8192 扇区）。`boot/stage2.asm` 中的 `k_sectors` 占位由 `build.sh` 按 `kernel.bin` 实际大小回填，不再固定 2048 扇区；UEFI/BIOS/CD/软盘四条路径统一跳到 `jmp 0x08:0x100000`。所有内存布局常量集中在 `kernel/layout.h`。ext4 分区随之后移到 LBA 8256（90048 扇区），仍然严格位于内核窗口之后，避免内核增长时覆盖文件分区。

---

## 3. 启动流程（阶段引导）

```
stage1 (MBR, 实模式)
  ├─ 初始化段寄存器 / 栈 0x7C00
  ├─ INT 13h AH=42h：LBA 1 → 0x0000:8000（16 KiB）
  └─ jmp 0x0000:8000

stage2 (实模式, ORG 0x8000)
  ├─ [1/4] A20 使能（端口 0x92 fast A20）
  ├─ [2/4] 分块读内核 768 扇区 LBA 64 → 0x10000（每块 16 扇区，失败重试 3 次）
  ├─ [3/4] VBE：4F00 取控制器信息 → 复制模式表 → 4F01 逐个筛选
  │        条件：supported + LFB + 32bpp + direct color
  │        评分：1024x768x32 > 800x600x32 > 其它；4F02 带 0x4000 设模式
  ├─ [4/4] 在 0x5000 写 boot info（magic 'CONL'、fb 物理地址、pitch、宽高、bpp、启动盘）
  └─ lgdt → CR0.PE → 远跳 0x08:pm32 → 设段/栈 → jmp 0x10000

kernel (C, 保护模式)
  ├─ 清 BSS，栈 0x80000
  ├─ 串口 0x3F8 日志 → gfx_init(线性帧缓冲)
  ├─ IDT 256 项 / PIC 重映射 0x20,0x28 / PIT 100 Hz / RTC 读墙上时间
  ├─ 无日志启动画面：深色底 + 透明 Logo + 底部细进度条（启动日志只写串口）
  ├─ PS/2 键盘（IRQ1）+ 鼠标（IRQ12，带点击边沿队列）+ ATA PIO + ext4 挂载
  └─ shell → 淡入桌面（gui_run）
```

---

## 4. 图形界面

- **帧缓冲**：VBE 线性帧缓冲，32bpp，默认 1024×768（QEMU `-vga std`）。
- **开机画面**（`bootui.c`）：全屏无日志启动页；中央是用户提供的透明背景圆环 Logo（384×384 RLE RGBA，alpha 合成到 `RGB(6,7,9)` 深色底），底部居中一条 440×6 的白色圆角细进度条与深色轨道；屏幕不打印任何启动日志文字，串口与 dmesg 仍保留诊断日志。
- **顶栏**：macOS 风格的半透明菜单栏（30 px），左侧 logo + 菜单项，中间是当前焦点窗口名，右侧日期与时钟。
- **抗锯齿**：所有圆角/圆/描边都用 8×8 整数超采样覆盖率（`gfx_rrect_aa` / `gfx_border_aa` / `gfx_circle_aa`），
  窗口主体在 `gfx_frost_rrect()` 里逐像素解算圆角覆盖率——不再是“整行位移”的阶梯边。
  图标在 192×192 离屏画布（`gfx_target_begin`）上按 4× 绘制，再 4×4 盒式降采样成 48×48，
  绘制时用 16 点覆盖率做边缘抗锯齿；`icon_draw()` 再从 48 px 缓存**双线性重采样**到任意显示尺寸（整数权重，无浮点），
  所以 Dock 40–56 px、菜单 26 px、标题栏 18 px 的边缘都是平滑的，缩放时图标不再跳像素。
- **正文 3× 超采样**：正文字形不是 13 px 位图，而是 39 px 字模（`font24x48`）下采样 3×3 → 8×16，
  每个最终像素带 9 个采样；再做一次平方根 gamma 把细竖笔的重量补回来。曲线字（b/o/e/g）不再靠单像素台阶表示。
- **字体**：`tools/mkfont.py` 从 DejaVu Sans Mono / Bold 生成两套 **8 位灰度（256 级 alpha）** 字形：
  - `font8x16`（95 个 ASCII 字形，正文与终端）
  - `font16x32`（粗体标题字，开机 logo 与窗口大标题）

  渲染时按 alpha 与背景做逐像素混合，所以小字号不再有 1-bit 位图的硬锯齿。
- **毛玻璃**：桌面壁纸在启动时预计算一份高斯模糊副本（3 遍盒式模糊近似高斯，半径 22），
  窗口主体用 `gfx_frost_rrect()` 一次遍历完成“取样 + 着色 + 圆角”，所以拖动窗口也只是一遍拷贝；
  Dock 每帧对**它下面的真实像素**做 `gfx_blur_rrect()`（先糊再按圆角裁剪，普通矩形模糊会在四角留下硬边），
  窗口滑到 Dock 下面时能透过玻璃看到被雾化的内容；开始菜单在弹出瞬间把背后一屏糊好缓存，之后悬停高亮不再重算。
  `gfx_blur_buffer()` 改成了三趟**零拷贝乒乓**（先横后竖，结果天然落回原缓冲），去掉了每趟两次全帧 memcpy，半径上限提到 16。
  壁纸上叠了极淡的斜向细纹：桌面上看是清晰的斜线，透过玻璃就变成模糊的柔光，这是毛玻璃最直观的证据。
- **窗口管理器**：任意数量 app 窗口，Z 序、点击置顶、标题栏拖动、蓝钮关闭、三层抗锯齿投影、14 px 圆角、
  标题栏内嵌 app 图标。
- **Dock**：底部悬浮**扁平**深色玻璃栏（单块背板 + 1 px 白色细描，无上下渐变、无 gloss 高光线），
  14 格：Apple 菜单 + Launchpad + 12 个应用图标；悬停时图标上浮并出现白色高亮胶囊，正在运行的应用下方有蓝色圆点。
- **设置**：macOS 风格侧栏，8 个条目各带彩色小图标（Appearance/Desktop/Display/Sound/Network/Storage/Date & Time/About），
  右侧为外观选项：6 色 accent、窗口透明度滑条、Dock 尺寸三段选择。
- **鼠标**：PS/2 三字节包；光标用“保存-恢复”增量重绘，移动鼠标不再触发全屏重绘；按键走边沿队列，快速点击不会丢。

### 操作

| 操作 | 效果 |
|------|------|
| 拖动窗口标题栏 | 移动窗口 |
| 红灯 / `Cmd+W` | 关闭窗口 |
| 黄灯 / `Cmd+M` | 最小化到 Dock |
| 绿灯 | 全屏 / 还原 |
| `F3` / `F4` | 调度中心 |
| 左上角热区 | 停留约 280 ms 打开调度中心 |
| 右下角热区 | 停留约 280 ms 显示 / 恢复桌面 |
| `F6` / 控制中心“舞台管理器” | 开启或关闭舞台管理器，左侧舞台栏切换前台应用 |
| Dock 的 C | 打开 / 收起开始菜单 |
| Dock 图标 | 启动对应 app |
| 键盘输入 | 发给当前焦点窗口的 app |
| `Ctrl+S` | Editor 存盘（写回 ext4） |
| 方向键 | Files 选择条目 / Editor 移动光标 |

---

## 5. 应用 API

当前 ABI：`OMERATA-API-9`。完整字段表、syscall、安全边界和版本历史见
[`docs/API.md`](docs/API.md)；当前版本变更见 [`docs/API-9.md`](docs/API-9.md)。
每次 API 变更都必须同步 API.md 与对应的 `API-<版本>.md`。

`kernel/app.h` 定义了唯一的应用描述结构，任何模块都可以注册一个 app：

```c
typedef struct app {
    const char *id, *title, *glyph;   /* 标识 / 窗口标题 / 兜底字母 */
    int  icon;                        /* icons.h 里的图标 id（Dock/菜单/标题栏） */
    const char *dock_name;            /* 简短名字 */
    int  w, h, x, y;                  /* 期望窗口尺寸与初始位置 */
    void (*init)(void);               /* 首次启动前调用一次 */
    void (*draw)(int x, int y, int w, int h);  /* 画客户区（已裁剪） */
    void (*key)(char c);              /* 焦点窗口收到键盘 */
    void (*click)(int x, int y);      /* 客户区左键，坐标已转换 */
    void (*close)(void);
    void (*focus)(int on);            /* 获得 / 失去焦点（1 / 0） */
    void (*wheel)(int dy);            /* 滚轮（占位，PS/2 四字节包可接） */
} app_t;

void app_register(const app_t *a);    /* 注册 */
void app_launch(const char *id);      /* 桌面实现：显示窗口并置顶 */
```

配套的控件层（`app_card` / `app_button` / `app_button_hover` / `app_section` / `app_kv` / `app_hint`）
让应用不必自己算像素：卡片、主/次按钮（自动带悬停态）、蓝色小节标题、键值行、底部提示条。
图标层（`icons_init` / `icon_draw`）对应用开放，`ICON_LOGO / ICON_TERM / ICON_FILES / ICON_EDITOR /
ICON_SYSTEM / ICON_ABOUT / ICON_FILE / ICON_FOLDER` 可直接用在任意尺寸。

桌面（`gui.c`）只管窗口、Dock、菜单、焦点与事件分发，**app 本身完全不接触窗口管理器**。
内置应用：

| app | 说明 |
|-----|------|
| `terminal` | 内置 shell，读写 ext4 |
| `files` | ext4 目录浏览器：图标行、↑↓ 选择、Enter 打开目录或文件、Backspace 上级、R 刷新 |
| `editor` | 文本编辑器：加载文件、插入/删除、方向键、`Ctrl+S` 直接 `fs_writefile` 存盘 |
| `system` | 系统信息面板（含 ext4 空闲块、运行时长、About/Reboot 按钮） |
| `about` | 关于窗口 |

新增内置 app 只需在 `apps.c` 里写一个 `app_t` 并在 `gui_run()` 里 `app_register()`。

### 5.1 可加载应用（应用放文件系统）

`kernel/appapi.h` 是给外部应用的稳定 ABI：应用不直接链接内核符号，而是收到一张
`appapi_t` 函数表（绘图、文字、裁剪、文件读取、HTTP、格式化、重绘请求）。加载流程：

```
ext4 /bin/browser.app  ->  app_load_external()
   ├─ 清零 0x02000000 起的 1 MiB 窗口
   ├─ fs_readfile() 把 flat binary 拷到 0x02000000
   ├─ 调用入口 app_entry(&app_api)
   └─ 返回 app_t*，app_register() 进桌面
```

`apps/browser_app.c` 由 `build.sh` 单独编译、链接到 `0x02000000`（`apps/app.ld`），
再由 `objcopy` 打成 flat binary 放进 `tools/rootfs/bin/browser.app`。所以 `kernel.bin`
里没有浏览器代码，只有加载器和 ABI 表；同一个 API 也可以继续把 Paint / Photos 迁出去。
应用内的 `.bss`（浏览器两个 72 KiB 页面缓冲）由加载器在 1 MiB 窗口内清零，不占文件体积。

---

## 6. 终端与可读写 ext4

提示符 `omerata:/$`：

```
help                  命令列表
ls [path]             列目录（[d] 目录蓝 / [f] 文件）
cd <path>             切换目录（支持 .. 规范化）
cat <file>            读取文件
write <path> <text>   创建或覆盖文件（走 ext4 写路径）
mkdir <path>          建目录
rm <path>             删除文件/空目录
pwd / mount / df      路径 / ext4 超级块 / 块使用
uname / about         内核与引导信息
uptime / echo / clear
reboot
```

ext4 驱动（`kernel/ext4.c`）既读也写：

- **读**：超级块、块组描述符、inode、extent 树（支持 depth>0 的索引节点递归）、目录项（filetype 与旧格式兼容）、路径解析。
- **写**：
  - 块 / inode 位图分配（同步更新组描述符与超级块的空闲计数）
  - extent 插入（连续块自动合并；inode 内嵌 4 个 extent 满后自动提升为 depth-1 索引树，索引项最多 4 个 leaf）
  - 截断（递归释放 extent 树的数据块与索引块；删除最后一个硬链接时同步清空 inode）
  - 目录项插入（rec_len 拆分 / 追加新目录块）、删除（rec_len 合并）
  - 对外 API：`fs_writefile` / `fs_mkdir` / `fs_unlink`

镜像故意用 `^metadata_csum` 构建，写入后不需要重算校验和；多次写入后 `e2fsck -fn` 仍为干净状态（`21/16256 files, 0.0% non-contiguous`）。

镜像内预置：`/README.txt`、`/etc/welcome.txt`、`/etc/motd`、`/etc/hostname`、`/home/user/notes.txt`、`/bin/hello.txt`。

---

## 7. 源码结构

```
OmerataOS/
├── boot/
│   ├── stage1.asm        512B MBR：读 stage2 并跳转
│   └── stage2.asm        实模式：A20 / 内核装载 / VBE / 保护模式
├── kernel/
│   ├── entry.asm         内核入口，清 BSS，设栈，call kmain
│   ├── link.ld           链接 0x10000
│   ├── main.c            kmain：初始化顺序 + 内核启动流程
│   ├── bootui.c/h        无日志启动页（透明 Logo + 进度条）
│   ├── bootlogo.png      开机 Logo 原始透明 PNG
│   ├── embed_logo.bin    RLE Logo 数据（tools/mklogo.py 生成）
│   ├── idt.c, isr.asm    IDT/PIC/异常与 IRQ 分发、panic 画面
│   ├── timer.c/h         PIT 100Hz + CMOS RTC(UTC) + 时区偏移 + 延时
│   ├── kbd.c             PS/2 键盘（Shift/Caps/Ctrl、方向键、Ctrl+字母）
│   ├── mouse.c           PS/2 鼠标（IRQ12、点击边沿队列）
│   ├── ata.c/h           ATA PIO LBA28 读 + 写
│   ├── ext4.c/h          ext4 读 + 写入（分配器 / extent / 目录 / 路径）
│   ├── gfx.c/h           帧缓冲、抗锯齿文字、圆角、混合、模糊、区域拷贝
│   ├── font.h            自动生成的两套 alpha 字形
│   ├── shell.c/h         终端缓冲 + 命令
│   ├── app.h             应用 API 定义
│   ├── apps.c            terminal / files / editor / system / about
│   ├── gui.c             桌面、窗口管理器、Dock、开始菜单、毛玻璃
│   ├── theme.h           白/黑/蓝主题常量
│   └── string.c          memset/memcpy/str*、串口日志、bump 堆
├── tools/
│   ├── mkfont.py         从 TTF 生成灰度 font.h
│   └── rootfs/           ext4 预置文件
├── build.sh              编译 + mkfs.ext4 + 拼装 img
├── run.sh                QEMU 启动
├── out/omerata.img       最终硬盘镜像
└── docs/                 截图
```

---

## 8. 已知限制

- **64 位**：当前仍是 32 位 i386 保护模式内核；`-cpu max` 只改变 QEMU CPU 型号，不会把内核变成 long mode。真正 64 位需要独立的长模式引导、分页和 64 位编译工具链。
- **HTTPS**：浏览器可输入 `https://`，由宿主 `tools/http_proxy.py` 做 TLS 终止后再以 HTTP 回传；guest 内部没有 TLS 栈，也不做证书校验。
- **JS**：已接入 MuJS ES5.1 引擎，支持数组、对象、JSON、RegExp、闭包、`try/catch`、`let/const` 兼容；DOM 仍是轻量桥（`getElementById/querySelector/document.write/addEventListener` 桩），事件、异步请求和完整 DOM 尚未实现，详见 `docs/JS-ENGINE.md`。

- ext4 没有日志（镜像用 `^has_journal`）、没有校验和；未实现 extent 分裂（单文件最多 4 个 extent、单 extent 最多 32767 块），未实现间接块。
- 驱动不做块缓存，每次读写直接走 ATA PIO；写入时会逐扇区等待驱动器空闲，因此比读取慢。
- SMP 多任务、分页、ring 3 外部应用；堆从 `0x700000` 到 `0x1F00000`（heap1，24 MiB），RAM 高于 96 MiB 时追加第二 bump arena（`0x6000000` 起）。
- 仅 32bpp VBE 模式；无 SSE/FPU 上下文保存。
- 字体为中文 CJK 字库（16px 全集 + 32px 标题子集），界面文案为中文。
- 合成器按约 50–60 fps 输出；帧缓冲优先启用 WC MTRR，并用 RAM shadow 做差异块回写。
  实体机卡顿的定位与优化见 [`docs/PERFORMANCE.md`](docs/PERFORMANCE.md)。
- 抗锯齿是 4×4 子采样（16 级覆盖率），极限大圆角仍能看到极轻微的梯级；要彻底消除需要浮点 SDF + 8×8 采样。
- DHCP 仅单租约；已支持 T1/T2 自动续租、过期自动重获取和 `/home/user/.dhcp.lease` 持久化。恢复未过期租约后直接应用，依赖后续 T1/T2 续租与服务器确认（不单独发 INIT-REBOOT）；静态配置不落盘（但会删除旧租约文件）；`timer_epoch()` 为 32 位秒（2038 年问题）。详见 [`docs/DHCP-LEASE.md`](docs/DHCP-LEASE.md)。
- 开机画面屏幕无文字日志；串口（`-serial`）和内核环仍会记录诊断日志，用于 dmesg/排障。修改 Logo PNG 后需执行 `python3 tools/mklogo.py kernel/bootlogo.png kernel/embed_logo.bin 384` 再构建。
- 窗口主体接近不透明（白色 252/255）以保证正文清晰，只有 Dock、开始菜单保留明显的玻璃质感。

---

## 9. 本轮细节（渲染 / 开机）

- **光标**：不再使用 18×22 手绘位图。改为 7 顶点箭头多边形，沿顶点法线外扩 1.15px 得到白色描边轮廓，
  再对每个像素做 4×4 子采样算覆盖率，把黑色主体与白色描边的覆盖率缓存成 `cur_col/cur_a`（16×22），
  每帧只做一次合成，因此斜边是渐变的而不是阶梯。
- **窗口按钮**：最小化 / 关闭按钮由整数圆 `gfx_circle` 换成 `gfx_circle_aa`（4×4 子采样），
  `-` 与 `×` 字形也走灰度笔画的抗锯齿路径，放大看边缘是柔的。
- **实时玻璃**：`gfx_frost_live(x,y,w,h,corner,blur,color,alpha)` 每次都从**当前帧缓冲**读区域，
  2×2 盒式降采样到半分辨率 → 模糊 → 双线性放大 → 着色 → 圆角覆盖写回。Dock 与开始菜单每帧现算
  （Dock 是深蓝黑 128 alpha，菜单是白 228 alpha），不再使用任何预模糊缓存，
  所以把窗口拖到 Dock 下面时，Dock 里的模糊内容会跟着窗口里的文字一起变。
- **开机画面**：纯日志，无 logo、无标题，共 43 步。`bootui_begin(total_steps)` 用 `timer_uptime_ms()`
  派生的种子把总时长随机定在 **10–15 s**，每步按"剩余时间 / 剩余步数"分配 60–900 ms 再加 0–30 ms 抖动。
  日志铺到屏幕底部、会**穿过**进度条区域；进度条最后绘制，带一块半透明深色圆角底板，
  所以码在滚动、进度条仍然清晰可读。
- **配色**：`[ OK ]` 用绿色 `RGB(52,199,89)`，`[FAIL]` / `[FALSE]` 用红色 `RGB(255,90,80)`，
  时间戳是灰色 `RGB(104,112,126)`，整个开机流程没有蓝色元素。
- **性能**：帧缓冲优先启用 WC MTRR；`gfx_present` 用 RAM shadow 比较只回写变化块，避免逐帧读 VRAM；合成器节流到约 50–60 fps。详见 [`docs/PERFORMANCE.md`](docs/PERFORMANCE.md)。

## Multi-core (SMP)

- ACPI RSDP scan (0xE0000–0x100000) → RSDT → MADT; LAPIC base taken from the MADT.
- The BSP enables its local APIC through `IA32_APIC_BASE` (MSR 0x1B) plus the
  spurious-vector register, then sends INIT followed by two SIPIs (vector 6 → 0x6000).
- The AP trampoline lives in `boot/ap.asm`: real mode → protected mode → `ap_entry()`.
  Every AP finds its mailbox slot by reading its own local APIC id (0x5F10 table),
  switches to its private 8 KiB stack (`0x9E000 - idx * 0x2000`), reloads the IDT,
  enables interrupts and parks in `sti; hlt` so IPIs wake it.
- Cross-core interrupt: `smp_ipi_all(0x30)`, vector 48 in the IDT, atomic ack counter.
- Run with `-smp 4`. Verified on QEMU 6.2: 3 APs online, 80 IPI broadcasts →
  240 acks (3 cores × 80).

Note: QEMU 6.2's MTTCG path hits an internal assertion (`mttcg_cpu_thread_fn`)
when the guest sends SIPI, so `run.sh` uses `-accel tcg,thread=single`. The APs are
still real extra CPUs; newer QEMU builds can be switched to `thread=multi`.

## Scheduler

- `kernel/sched.c`: fixed task table (20 slots), slot 0 is always the boot context.
- Preemptive round robin, quantum 4 ticks (40 ms at 100 Hz), selection walks the
  slot table so the desktop thread never drops out of the rotation.
- Each thread owns an 8 KiB kernel stack with a guard word (0xC0FFEE42) checked on
  every slice; switching happens on the IRQ0 stub, which returns a new `esp`.
- Worker threads in `kernel/threads.c`: `clock` (120 ms), `ipiprobe` (200 ms IPI
  broadcast), `diskio` (300 ms raw sector read). They sleep in `hlt`, so the GUI
  keeps its slices. Live counters are printed by the `cpu` shell command and by
  the System app (CPUs / Tasks / Switches / IPI acks).

## Virtio block (working)

`kernel/virtio.c` drives the legacy virtio-blk PCI function (0x1AF4:0x1001) through
I/O BAR0 with a split virtqueue sized from the device (256 entries):

- descriptors are the real 16-byte vring entries: 64-bit address, 32-bit length,
  flags, next. (The first version used a 32-bit address field, which shifted every
  entry and made QEMU answer "bogus descriptor".)
- avail/used rings are laid out the way the device expects: descriptors at the
  page-aligned base, avail ring right after `16 * qsz`, used ring on the next
  4 KiB boundary.
- every request is `header -> 512 byte buffer -> status byte`, polled on `used.idx`.
- `kernel/blk.c` only switches to virtio after reading LBA 0 and finding the
  0x55AA boot signature, otherwise it falls back to ATA PIO.

Verified: `blk: virtio-blk, 131072 sectors` (full 64 MiB), ext4 mounts, a file written
from the shell (`write /home/vio.txt ...`) is readable with `debugfs` afterwards and
`e2fsck -fn` stays clean.

## Fixes in this round

- Desktop repaint was 670 ms per frame and the menu-bar clock forced a full redraw
  every second, so the screen was permanently caught mid-paint (that is why labels
  and dock items looked missing). The top bar clock now shows hours:minutes and the
  window shadow is a single pass: frames settle in one paint.
- Launchpad cell label no longer depends on the About icon glyph.
- Dock clock/date block removed; the dock is now just icons, so the stray white
  capsule on the right is gone.
- Top bar extras (battery, wifi) are laid out left of the clock instead of under it.
- Window title bar icon is only drawn when the window is wider than 340 px.

## 本轮：扁平化 + 更细的抗锯齿 + 更快的模糊

- **Dock / 菜单栏扁平化**：删掉了 Dock 的“上半蓝下半黑”渐变、白色 gloss 线和底部亮线，只剩一块
  `RGB(12,18,30)` 半透明背板、26/255 的深色填充、1 px 白色描边和 18 px 圆角；菜单栏也去掉上下高光线，
  只保留 `RGB(10,16,28)` 毛玻璃 + 底部 1 px 白线。视觉上更接近 macOS Big Sur 之后的扁平 Dock。
- **角部抗锯齿 8×8**：`cover_inside()` / `cover_ring()` 从 4×4 double 采样改成 8×8 整数超采样
  （坐标放大 16 倍、每个子样本偏移 2 个单位，返回 `inside * 255 / 64`）。圆角与圆形边缘多了一倍灰度级，
  同时彻底去掉了逐像素 soft-float，圆角密集的窗口反而更快。
- **图标双线性**：`icon_draw()` 原来按 `sx = px * 48 / size` 最近邻取样，Dock 悬停放大时会跳像素；
  现在用整数权重双线性（`den = 2*size`，权重 0–8，四角像素通道加权 `>> 6`），右/下边界钳到 `RES-2`。
- **模糊零拷贝**：`gfx_blur_buffer()` 改成三趟 `box_blur_h(img,tmp)` → `box_blur_v(tmp,img)` 乒乓，
  结果直接落在原图，省掉 6 次全帧 memcpy；半径上限 12 → 16。
- **修掉一个内存越界**：`main.c` 的 `raceprobe` 用 `uint8_t tb[512]` 却 `blk_read(1026, 2, tb)` 读 1024 字节，
  越界 512 字节正好覆盖 `sched.c` 的静态任务表，导致 `cpu` 命令偶发显示 `Tasks 0 / switches 0`。缓冲改成 1024 字节后
  `Tasks 4 / Switches 208 / IPI acks 78` 稳定。

## 应用清单（15 个）

内置 14 个：terminal、files、editor、notes、calc、settings、system、about、clock、activity、calendar、mines、paint、photos。
外加从 ext4 加载的 **Browser**（`/bin/browser.app`，图标 id 18）。

- **Paint**：700×480 画布，12 色色板、三档笔刷、橡皮、清空；按住左键拖动即可连续作画
  （窗口管理器在按键按下期间强制逐帧重绘，应用可以在 `draw()` 里轮询 `mouse_left()` 做拖拽跟踪）。
- **Photos**：6 套壁纸预览，点缩略图切换大图；大图是实时绘制的渐变 + 高光，不依赖磁盘图片。
其中 clock 是数字时钟 + 秒表，activity 读 `sched_task_snapshot()` 显示每个任务的 CPU/IPI 次数，
calendar 画当月网格并高亮今天，mines 是 9×9 扫雷（方向键移动、F 揭示、空格插旗）。

## 本轮：Q35 AHCI + HTTPS 桥 + 极简 JS + 可加载应用

- **加载窗口（r4 更新）**：stage2 动态扇区数（当前 1913，上限 8192 / 4 MiB），内核 `0x100000..0x500000`，
  `.bss` `0x500000..0x600000`，页表 `0x600000`，BSP 栈 `0x620000`，AP 栈 `0x700000` 向下，
  ext4 起始 LBA 8256（4 MiB 装载窗口之后）。
- **e1000**：PCI 扫 bus0，认 `8086:100E`，MMIO BAR0，RX/TX 各 16 个描述符、2 KiB 缓冲；
  ARP / DNS / TCP / HTTP/1.0 手写在 `kernel/net.c`，固定 slirp 地址 10.0.2.15。
- **Browser**：HTML 标签剥离、`&amp;` 等实体解码、按单词折行、滚动、URL 输入、Go/Enter，以及历史/书签/下载/无痕；页面脚本由 MuJS 原生执行。
  支持 `http://` 和 `local://`（后者直接读 ext4，断网也能看 `/www/index.html`）。
- **应用文件化**：`kernel/appapi.h` + `kernel/apploader.c`，`/bin/browser.app` 由 ext4
  加载到 `0x02000000`；`kernel.bin` 从 296 KB 降到 291 KB，浏览器代码与 144 KiB 页面
  缓冲完全移出内核。
- **网络出口**：沙箱只允许 HTTP 代理，QEMU 用 `guestfwd=tcp:10.0.2.100:8888-cmd:tools/proxy.sh`
  把 guest 的 HTTP 请求桥到宿主 `urllib`；没有这层桥时浏览器自动回退直连。
- **HTTPS**：浏览器接受 `https://`，请求交给宿主 `tools/http_proxy.py` 做 TLS 终止；guest 内没有 TLS/证书校验。
- **JS**：本轮已由 MuJS 引擎取代此前的 jsmini 手写解释器。
- **AHCI**：PCI 扫 `00:1f.2` class `0x0106`，IDENTIFY + PIO READ/WRITE；Q35 `if=ide` 磁盘可挂载 ext4。
- **限制**：DNS 依赖 slirp/宿主，浏览器默认页用 `local://`；64 位内核尚未实现。

## 历史：更细的字、更多的应用

- 正文字模改为 3× 超采样（39 px → 8×16，9 个采样/像素），圆点、逗号、括号这类小笔画不再呈方块。
- `gfx_circle_aa` 同样升级成 8×8 整数采样，交通灯和 Dock 运行圆点边缘更圆。
- 壁纸斜纹改成「1 px 软边 + 2 px 芯」的三列混合，斜线不再有硬阶梯。
- 修掉一个真实 bug：图标缓存（18×48×48×4 = 166 KiB）和 Paint 的笔画表如果留在 BSS，
  会把 `__bss_end` 顶过 0x80000 压到内核栈（表现为开机黑屏）。两者都改成堆分配，
  `__bss_end` 回到 0x684e2。
- 窗口管理器原来只在鼠标经过 Dock / 菜单栏时重绘；按下左键拖动画布时不会刷新，
  Paint 只能画出第一个点。现在 `left` 按住时强制 `dirty = 1`，拖拽连续成线。
- 新增 Paint 与 Photos 两个应用（Dock 16 格）。

## v0.9.7 — Glacier wallpaper + Bilibili + CJK AA

- Wallpaper: `/www/wallpaper.raw` (1024x768, little-endian 0x00RRGGBB, 3 MB) loaded by `build_bg()`; falls back to procedural gradient if missing. Settings wallpaper 0 is `Glacier`.
- Anti-aliasing: `gfx_mask_blit()` alpha blits 18x18 GB2312 glyphs; `/www/cjk16.bin` (`CJ18`, 3755 glyphs, 1.2 MB) lazily loaded by the browser. Window shadow is three-layer `gfx_rrect_aa`.
- Browser: `BILI` button loads a Bilibili popular list through the host text adapter `http://10.0.2.2:8888/bili-text`; the adapter fetches `api.bilibili.com/x/web-interface/popular` and emits UTF-8 text. The browser renders ASCII with 8x16 and Chinese with 18x18 AA glyphs.
- Networking fixes: e1000 RX tail now points at the last freed descriptor; duplicate TCP segments are ACKed and dropped; host proxy is reached at `10.0.2.2:8888` (`tools/http_proxy.py`).
- App window: `APP_LOAD_MAX = 12 MiB`, browser BSS ~11.26 MiB (MuJS engine).
- Known limit: HTTPS/TLS and DNS are terminated/mediated by the host proxy. The native JS path is now MuJS ES5.1 (plus `let/const` compatibility); it does not implement arrow functions, template literals or classes, and the DOM bridge is intentionally small. Photo wallpaper adds ~3 MB PIO read at boot.

## v0.9.8 — Unicode atlas

- `/www/uni18.bin`: `UN18` container, 28,479 glyphs, 18x18 8-bit alpha, 9.0 MB. Covers ASCII, Latin-1, Greek, Cyrillic, CJK punctuation, Hiragana/Katakana, CJK Unified Ideographs and Extension A.
- Browser loads the atlas lazily and blits each glyph through `gfx_mask_blit()`, giving smooth anti-aliased Chinese instead of bitmap `?`.
- `APP_LOAD_MAX` raised to 12 MiB; browser BSS is ~9.7 MiB.
- Bilibili page falls back to `/www/bili.txt` (UTF-8 snapshot) when the host adapter body cannot be mapped; the rendered Chinese list is verified in `docs/browser-unicode-bili.jpg`.
- Not implemented yet: USB tablet (UHCI/HID) and video playback; those need separate drivers/container work.

## v0.9.9 — Chromium bridge (experimental)

- `tools/webview.py` runs a headless Chromium page at 760x432 and serves RGB565 frames on port 8889.
- The guest HTTP bridge (`tools/http_proxy.py`, port 8888) relays `/webview/*` to the Chromium bridge, so the browser app only needs plain HTTP.
- `apps/browser_app.c` has a `remote_mode`: for http/https URLs it fetchs `/webview/view?url=...`, blits the frame through `gfx_blit_rgb565`, and forwards clicks/scroll/keys back to Chromium.
- Verified: the Bilibili home page renders inside the Omerata browser window with the site's real JavaScript (`docs/browser-remote-bili.png`).
- Not complete: UHCI HID tablet enumeration (controller and port are found, but the first GET_DESCRIPTOR currently STALLs), and continuous video playback. The remote page can show a video frame, but the guest does not yet stream frames continuously.

## 浏览器基础功能（2026-12-03）

- 顶部栏提供 `<` / `>` 前进后退、`历史`、`书签`、`下载`、`无痕` 六个入口；`历史` 保留 30 条，`书签` 24 条，`下载` 16 条。
- 历史、书签、下载列表分别持久化到 `/home/user/browser-history.txt`、`browser-bookmarks.txt`、`browser-downloads.txt`；本地页下载写成 `download-N.html`，远程页写成 `download-N.url`。
- 无痕模式只停止写入浏览历史，书签和下载仍可用；状态栏会显示“无痕模式：不记录历史”。
- `browser.app` 在首帧绘制完成后由 `gui_run()` 预映射到 ring3，Dock 里直接出现 Browser 图标，不需要先开终端执行 `open browser`。
- 远程页点击坐标会加上 `frame_scroll`，在 300 px 高的裁剪视口滚动后仍能命中 Chromium 里的实际位置。


## 源码包

本轮随镜像同时交付 `OmerataOS-mujs-src.tar.gz`。解包后包含 `apps/mujs/`、`apps/mujs_port/`、`apps/mujs_bridge.c`、`apps/browser_app.c`、`build.sh`、`README.md` 与 `docs/JS-ENGINE.md`；不含 `tools/qemu`、`tools/nasm` 等第三方二进制工具，也不含构建生成的 `build/`、`out/`。
