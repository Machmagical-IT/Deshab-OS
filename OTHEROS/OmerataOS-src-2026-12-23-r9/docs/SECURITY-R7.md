# r7：内核漏洞审计与修复 + 内核堆金丝雀 / 安全审计计数

r6 加了 `fw` 与 `cron` 两个子系统；r7 回到内核本身：先做一轮**只读漏洞审计**，找到 8 处真实的内核内存安全问题并逐一修复，再把「堆保护」和「安全审计」做成可现场验证的功能（`heapcheck`、`secstat`、`secprobe`、`/proc/heap`、`/proc/sec`、`ktest` 第 19 项）。

本轮未改浏览器、UI、网络协议、Rust 模块；`kernel/ktest.c` 增至 19 项。

---

## 一、审计发现的漏洞与修复

| # | 位置 | 问题 | 修复 |
| --- | --- | --- | --- |
| V1 | `kernel/usermode.c` case 73 `audio_info` | 系统调用把 `a1` 直接当 `os_audio_t *` 传给 `audio_info()`，**没有 `user_ptr_ok`**；`audio_info()` 先 `memset(out,0,sizeof(*out))` 再写字段，ring3 应用传内核地址即构成**任意内核内存写**（清零 + 受控内容） | 入口校验 `user_ptr_ok(a1, sizeof(os_audio_t))`，非法返回 -1 |
| V2 | `kernel/usermode.c` case 79 `net_set_cookie` | 只校验 `user_ptr_ok(a1, 1)` 就交给 `net_set_cookie_header()`，后者按 `while (c[i] && i < 479)` 读；非 NUL 结尾或跨页的指针可让内核**越界读**，触发内核页错误并把内核内存塞进 HTTP `Cookie:` 请求头外发（**内核信息泄露**） | 改为 `str_ok(a1, 480)`：逐字节校验前缀在用户区间内且 479 字节内必须遇到 NUL |
| V3 | `kernel/ext4.c` `extent_map()` | 内联 extent 根在 `inode->i_block`（仅 60 字节，最多 4 项），`eh_entries` 直接来自磁盘且**未钳制** → 伪造 `eh_entries` 可让循环**越界读内核栈**；`depth>0` 时子节点块号 `blk` 未校验，`block_off(blk)` 可整数回绕 | 根节点上限 `(60-12)/12=4`、块节点 `(block_size-12)/12`；`eh_depth > 4` 拒绝；`blk==0 || blk>=fi.blocks` 拒绝；超限计 `ext4_bad` |
| V4 | `kernel/ext4.c` `fs_mount()` | 超级块字段零校验：`s_log_block_size` 移位可让 `block_size` 达 8192+ → `read_block()`/`dir_lookup_in()` 的 4096 字节**栈缓冲溢出**；`s_blocks_per_group==0` **除零**；`s_blocks` 过大让 `block_off()` 32 位回绕 | 校验 `log_block_size<=2`（1024/2048/4096）、blocks/inodes/bpg/ipg 非零、`blocks*block_size <= 46,104,576`（90048 扇区）、bpg/ipg 不超过 `block_size*8`；`fs_read_bytes()` 增加分区范围硬边界 |
| V5 | `kernel/ext4.c` `split_parent()` | 三个调用者（`fs_writefile`/`fs_mkdir`/`fs_unlink`）都是 `char name[64]`，`split_parent` 用 `strcpy(name, buf+slash+1)` 不限长度 → 单级组件 >63 字符即**内核栈溢出**（`fs_writefile` 的长度检查在调用之后，来不及） | `split_parent` 内检查单级名字 >63 直接返回 -1 并计 `ext4_bad` |
| V6 | `kernel/shell.c` `cmd_write` / `cmd_mkdir` / `cmd_rm` | 三者用 `char full[128]`，再 `strcpy(full,cwd); strcat(full,"/"); strcat(full,arg)`；`cwd` 最长 159、`write` 路径 95、`mkdir/rm` 参数可到 127 → 深目录下相对路径**栈缓冲区溢出** | 统一改用 `make_abs(path, full, sizeof(full))`，`full` 扩到 200 |
| V7 | `kernel/shell.c` `make_abs()` / `canonical()` / `shell_set_cwd()` | `make_abs` 的 `str_append(out, arg)` 无上限，cwd（159）+参数可写出 `out[]`；`canonical()` 直接 `(void)max` **忽略调用者给的 160 字节上限**，8×39 字符组件可拼出 319 字节写进 `cmd_cd` 的 `canon[160]` **栈溢出**，并溢出全局 `cwd[160]`；`shell_set_cwd` 的 `strcpy(cwd,path)` 同样无界 | `make_abs` 按 `max` 截断拼接；`canonical` 按其 `max` 逐段检查、放不下返回 -1（`cd` 报 `cd: path too long`），组件上限放宽到 63 字符；`shell_set_cwd` 用 `strncpy`+NUL |
| V8 | `kernel/net.c` `handle_tcp()` / `handle_ip()` | 首次数据段调试日志固定读 `p[hl]..p[hl+7]`，**载荷 1..7 字节时越界读最多 7 字节**；`handle_ip` 对 `tot < hl` 的畸形报文没有丢弃（仍按 `len` 处理）；HTTP 拷贝 `n = http_cap - http_len` 未防负值 | 载荷 ≥8 才打 8 字节，否则只打印首字节；`tot < hl` 直接丢弃并计 `net_bad`；`n<0` 钳 0 |

已复核确认原有校验到位的入口（未改动）：case 12/15/16/22/34/36/37/52/62/63–71/75、`dir_lookup_in` 的 `rec_len` 校验、TCP options 解析、UDP/DHCP/DNS 解析、`url_split` 的 host/path 截断。

## 二、新增：内核堆金丝雀（`kernel/string.c`）

内核对（arena1 24 MiB 首次适配 + arena2 顶针）每个堆块加 **16 字节尾部金丝雀**（4 个 dword：魔数、`块地址^魔数`、异或常量、取反），块步长 `BLK_HDR(16) + size + BLK_GUARD(16)`，保持 16 字节对齐。

- `kmalloc()`：分配/复用后布防金丝雀；**首次适配命中过大空闲块时切分**（多出 `HDR+GUARD+16` 才切），不再把 300 KiB 空闲块整个塞给 32 字节请求，金丝雀紧跟调用者实际申请长度。
- `kfree()`：
  - 非堆/不是 `NULL` 的指针 → 计 `heap_bad_free` + 限频日志 `heap: kfree ignored non-heap pointer`；
  - 块头魔数/长度异常 → `heap_bad_free` + `heap: kfree rejected corrupt header`；
  - 已释放块再次释放 → **双重释放拦截**，计 `heap_double_free` + `heap: double free blocked`；
  - 金丝雀不匹配 → **越界写检测**，计 `heap_overflow` + `heap: tail canary broken … overflow detected`（仍安全归还并合并）；
  - 释放前把载荷 `memset(0xDD)` 投毒，帮助暴露 use-after-free。
- `heap_block_size()`：返回存活块的载荷字节数（自检用来精确定位金丝雀）。
- `heap_stats()/heap_check()`：从 `HEAP_BASE` 按步长走完全部 arena1 块并遍历空闲链表，核对魔数、长度对齐、金丝雀、空闲链表节点是否都在堆内/确实未用、链表长度是否等于空闲块数。
- 合并（`heap_coalesce`）同步按新步长计算并重布金丝雀。

## 三、新增：安全审计计数与命令

- `kernel/ksec.c` / `ksec.h`：6 个计数器 `bad_ptr`、`heap_overflow`、`heap_double_free`、`heap_bad_free`、`ext4_bad`、`net_bad`；`sec_event()/sec_get()/sec_reset()/sec_format()/sec_selftest()`。
- `user_ptr_ok()` 每次拒绝（长度超 `APP_SIZE`、回绕、不在 app/栈/共享区）都会 `bad_ptr++`——V1/V2 等修复都经过它。
- 新命令：
  - `heapcheck`：打印扫描结果、块数（已用/空闲/空闲链表）、已用与空闲字节、两竞技场占用、结构异常计数、累计拦截（越界写/重复释放/非法释放），并调用 `heap_check()` 写日志。
  - `secstat`：打印 6 项审计计数 + `heap_check` 结果 + 说明。
  - `secprobe`：通过真实分发器 `syscall_dispatch()` 向 case 73 传 `0x100000`（内核映像）/`0x700000`（堆）/`0x600000`（页表），向 case 79 传 `0x100000`、`0x7FFFFFF0`（未映射），要求全部返回 -1 且 `bad_ptr` 至少 +5；再验证 `net_set_cookie(NULL)` 仍允许清空 Cookie。
- 新 `/proc` 文件：`/proc/heap`（`arena1_bytes/arena1_used/arena2_*/blocks/used_blocks/free_blocks/free_list/used_bytes/free_bytes/header_corrupt/guard_corrupt/list_bad/guard_hits/double_free/bad_free/status`）、`/proc/sec`（审计报告文本）；`/proc` 增至 **18** 项（`PROC_N 18`）。

## 四、自检与实测（r7 最终镜像）

- **ktest 19/19**（新增第 19 项「堆保护/指针」）：对 32 字节块在 `p1[bs]` 写 1 字节 → `kfree` 必须报 `tail canary broken … (size 32)` 且 `heap_overflow` +1；再次 `kfree` → `double free blocked` 且 `heap_double_free` +1；`kfree(0x12345678)` → `heap_bad_free` +1；重新分配 48 字节再释放，`heap_check()` 一致；`sec_selftest()` 验证 `user_ptr_ok` 对 app/栈/共享区边界、内核地址（映像/堆/页目录）、回绕与 `len>APP_SIZE` 的判定。串口逐项 `ktest: <名> OK` 共 19 条，截图 `docs/r7-ktest.png`。
- **secprobe**：5 个探针全部「已拒绝 (rc=-1)」，`非法指针拦截 5 次；bad_ptr 计数 0 -> 5`，`NULL 清除 Cookie 仍允许: OK`，结果 PASS（`docs/r7-heapcheck-secprobe.png`）。
- **heapcheck**：ktest 前 41 块（38 用 / 3 空 / 链表 3），`一致性 OK（所有已用块尾部金丝雀完好）`；ktest 后再次 `heapcheck` 仍 OK，累计拦截 越界写 1 / 重复释放 1 / 非法释放 1（`docs/r7-secstat.png`）。
- **路径/名字加固**：60 字符长目录连续嵌套（完整路径 132 字节，超过旧 `full[128]`）下 `mkdir`/`write`/`rm`/`cd` 均正常且无崩溃；70 字符单级目录名被 `split_parent` 拒绝（终端 `mkdir failed`，`secstat` 中 `ext4_bad` 由 0 变 1）；`/proc/heap`、`/proc/sec` 在终端 `cat` 正常。
- **回归**：BIOS 硬盘启动到桌面、Dock 打开终端与 **Browser**（`https://m.baidu.com/` TLS 443 直连、81087 B `chunked+gzip` 解码渲染，见 `docs/r7-browser.png`）；UEFI（OVMF pflash）串口 `UEFI: Omerata loader` → `ext4: mounted 'OMERATA'` → `main: raceprobe rc=0 ext4_magic=ef53` → `gui: desktop loop`；ISO 重新生成 68,218,880 B；`kernel.bin` 1,011,098 B（1976 扇区，占 4 MiB 窗口 24.1%）。

## 五、改动文件

| 文件 | 说明 |
| --- | --- |
| `kernel/ksec.c` / `kernel/ksec.h` | 新增：安全审计计数、报告、`user_ptr_ok` 边界自检 |
| `kernel/string.c` | 堆尾 16 字节金丝雀、切分空闲块、释放投毒、双释放/非法释放拦截、`heap_block_size/heap_stats/heap_check` |
| `kernel/kstd.h` | `heap_stats_t` 与堆检查接口 |
| `kernel/usermode.c` | case 73/79 指针校验；`user_ptr_ok` 拒绝计 `bad_ptr` |
| `kernel/ext4.c` | 超级块几何校验、`fs_read_bytes` 分区边界、`extent_map` 钳制/块号校验、`split_parent` 名字上限 |
| `kernel/net.c` | TCP 调试日志越界读、`tot<hl` 丢弃、负长度钳制、`net_bad` |
| `kernel/shell.c` | `make_abs`/`canonical`/`shell_set_cwd` 有界化；`cmd_write/mkdir/rm` 用 `make_abs`；新增 `heapcheck/secstat/secprobe` 命令、帮助与补全 |
| `kernel/vfs.c` | `/proc/heap`、`/proc/sec`，`PROC_N 18` |
| `kernel/ktest.c` | 第 19 项「堆保护/指针」 |
| `README.md`、`docs/SECURITY-R7.md`、`docs/API-8.md`、`docs/BOOT-SPLASH.md` | 文档与截图 |

## 六、验证用启动命令

```bash
# BIOS 硬盘
/home/user/OmerataOS/tools/qemu/usr/bin/qemu-system-i386 \
  -L /home/user/OmerataOS/tools/qemu/usr/share/qemu \
  -machine q35 -m 256 \
  -drive file=/home/user/OmerataOS/out/omerata.img,format=raw,if=ide,file.locking=off \
  -vga std
# 终端内依次：heapcheck → secprobe → ktest（约 2 分钟，19/19）→ heapcheck → secstat
```
