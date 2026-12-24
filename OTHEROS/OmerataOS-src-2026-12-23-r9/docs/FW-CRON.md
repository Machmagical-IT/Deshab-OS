# 内核防火墙 `fw` 与计划任务 `cron`（r6）

r5 把 TCP 补成可靠传输层；r6 换方向补两个和 TCP 无关的系统级子系统：

1. **内核包过滤防火墙 `fw`**（`kernel/fw.c` / `kernel/fw.h`）——在 IPv4 收发路径上做首条匹配过滤，带规则表、默认策略、计数、持久化、`/proc/fw` 和 `ktest`。
2. **cron 计划任务**（`kernel/cron.c` / `kernel/cron.h`）——解析 `/home/user/.crontab` 五段式规则，桌面主循环每分钟检查一次，经 shell 执行命令，带 `/proc/cron`、`cron run` 手动触发和 `ktest`。

本轮未改浏览器、UI、TCP 层与 Rust 模块；`kernel/ktest.c` 增至 18 项。

---

## 一、内核包过滤防火墙 `fw`

### 规则模型

- 规则表固定 16 槽（`FW_RULES 16`），每条规则：`action`（allow / deny）、`proto`（`any` / `icmp` / `tcp` / `udp`）、目的端口 `port`（`0` 表示任意；icmp 忽略端口）、命中计数 `hits`。
- **首条匹配胜出**；没有规则命中时由方向默认策略决定：`default in` / `default out`（出厂均为 `allow`）。
- 判定是纯函数 `fw_eval(rules, n, def_in, def_out, dir, proto, port, &hit)`，收发路径只调用 `fw_allow()` 拿 1/0 并累加计数。
- `fw on/off` 是总开关；`off` 时数据包直接放行（规则保留）。

### 收发钩子（`kernel/net.c`）

| 位置 | 取端口方式 | 拒绝时行为 |
| --- | --- | --- |
| `ip_send_ex()` 开头（出站） | tcp/udp 载荷前 4 字节里的目的端口 | 返回 `-1`，调用方照常走超时/报错 |
| `handle_ip()` 头部长度校验后（入站） | `p + hl` 处 tcp/udp 头的目的端口 | 直接 `return` 丢弃，不进 TCP/UDP/ICMP 处理 |

- ARP 是独立以太类型，不经 `handle_ip`，不受过滤；默认策略为 allow 时 DHCP/HTTP/HTTPS/DNS/ICMP 行为与 r5 完全一致。
- 丢弃日志限速：每个方向前 3 次 + 每 128 次打印一条 `fw: drop out proto=tcp port=80 total=N`。

### 命令 `fw`

```
fw                                  显示状态、默认策略、计数、规则表（同 fw list）
fw add allow|deny tcp|udp|any <端口|any>   追加规则（端口 1..65535）
fw add allow|deny icmp              追加 icmp 规则（icmp 无端口，可省略）
fw del <n>                          删除第 n 条（槽位号，空缺不复用直到 flush）
fw flush                            清空全部规则
fw default in|out allow|deny         修改方向默认策略
fw on | fw off                      启用 / 停用过滤
```

- 每次修改立即写回 `/home/user/.fw.conf`，开机在 ext4 挂载后（`net_init` 之前）由 `fw_load()` 读回，串口日志 `fw: loaded N rules (enabled=1 in=allow out=allow)`；无文件时日志 `fw: no saved rules, default allow in/out`。
- 配置文件格式（纯文本，可手改）：

```
# OmerataOS firewall (rewritten by the fw command)
enabled 1
default in allow
default out allow
rule deny tcp 80
```

### `/proc/fw`

`/proc` 目录增至 16 项（新增 `fw`、`cron`）。`/proc/fw` 输出：

```
enabled: 1
default_in: allow
default_out: allow
in_pass: 69
in_drop: 0
out_pass: 71
out_drop: 5
rules: 1
r1: deny tcp 80 hits=5
```

### 自检（ktest 第 17 项「防火墙」）

纯规则求值测试，不改全局状态：首条匹配 deny、方向无关命中、udp 端口通配、catch-all `any any`、移除规则后回落默认、出/入站默认策略互相独立、端口 0 只匹配端口为 0 的规则。

---

## 二、cron 计划任务

### 文件与格式

`/home/user/.crontab`（不存在时回退读 `/etc/crontab`），每行：

```
分 时 日 月 周  命令
```

- 字段支持：`*`、单值（`30`）、范围（`1-5`）、列表（`1,3,5`）、步长（`*/15`、`10-20/5`，也可与列表组合）。
- 周字段 0 与 7 都表示周日（`7` 会归一成 bit 0）；日/月字段按 AND 同时匹配（不做 classic cron 的 dom/dow OR 语义），够日常使用且行为直观。
- `#` 开头与空行忽略；坏行计入 `bad_lines`，不中断其它行。
- 最多 8 个任务（`CRON_JOBS 8`），命令最长 95 字符（`CRON_CMD 96`）；分钟掩码用 `uint64_t`（0..59 共 60 位，32 位放不下——本轮编译期踩到并修掉）。
- 时间来自 `timer_epoch()`（UTC 秒，减去 `timer_timezone()` 换算本地）与 `time_now()` / `date_now()`；星期由本地 epoch 天数 `(days + 4) % 7` 得到（1970-01-01 是周四，0=周日）。

### 调度与执行

- `gui_run()` 桌面主循环里紧跟 `net_dhcp_tick()` 调用 `cron_tick()`；首次调用只记录当前分钟作为基准，之后分钟变化（`timer_epoch()/60` 与上次不同）时检查所有任务。
- 到期任务调用 `cron_run(i)`：更新 `runs/last_job/last_cmd/last_time`，`klog("cron: run job N at HH:MM:SS: <命令>")`，然后 `shell_auto(cmd)`——把命令逐字符喂给终端 shell 并回车，输出直接出现在终端回滚区，可含 `>` 重定向（`execute()` 负责解析），结束后再记一条 `cron: job N finished`。
- `cron on/off` 只暂停调度，任务与计时基准保留；`cron reload` 重新读取文件并覆盖内存中的任务表（开机 `cron_init()` 也会读一次，日志 `cron: loaded N jobs from /home/user/.crontab (K bad lines)`）。

### 命令 `cron`

```
cron / cron list / cron status   状态、任务数、已执行次数、坏行、上次执行、任务列表
cron reload                      重新读取 /home/user/.crontab
cron run <n>                     立即执行第 n 条任务（1-based）
cron on | cron off               启用 / 暂停调度
```

### `/proc/cron`

```
enabled: 1
jobs: 2
bad_lines: 0
runs: 2
last_job: 2
last_time: 17:46:00
last_cmd: wget http://example.com/ /home/user/cron.html
job1: * * * * * echo cron-ok
job2: * * * * * wget http://example.com/ /home/user/cron.html
```

任务规格由位掩码反向格式化：全选显示 `*`，连续 ≥3 个合并成 `a-b`，两个连续显示 `a,b`。

### 自检（ktest 第 18 项「cron 解析」）

`*`、`*/15`、单值、列表、`10-20/5`、超过 32 位的高分钟位（`58`）、周字段 `7`→周日、`1-5`、非法输入拒绝（空、字母、`60`、`*/0`、`5-3`、`1,`、`1--2`）、注释/空行返回码、缺命令返回 -1、两条完整行解析（掩码 + 命令文本，含尾随空格裁剪）、到期谓词（分/时/周命中与不命中）。

---

## 三、实测记录（QEMU 11 + slirp + e1000，BIOS 桌面终端）

1. **ktest 18/18**：串口逐项 `ktest: <名> OK`，包括 `ktest: 防火墙 OK`、`ktest: cron 解析 OK`；终端截图见 `docs/ktest-18.png`。
2. **`fw add deny tcp 80` → 出站拦截**：`wget http://example.com/ /home/user/fwt.html` 立即报 `wget: 请求失败 TCP connect failed`；串口 `fw: drop out proto=tcp port=80 total=1..3` 与 `tcp: SYN retry 1..4`；`fw` 显示规则 `#1 deny tcp 80 命中 5`、出站丢弃 5（截图 `docs/r6-fw.png`）。
3. **`fw del 1` 恢复**：同一条 `wget` 成功——`HTTP 200`、`chunked+gzip` 内核解码、落盘 577 字节。
4. **`fw add deny icmp` → 入/出站 ICMP 拦截**：`ping -c 1 10.0.2.2` 报 `请求超时`、丢包率 100%（截图 `docs/r6-fw-icmp.png`）。
5. **`/proc/fw`**：`enabled/default_in/default_out/in_pass/in_drop/out_pass/out_drop/rules` 与 `rN: <action> <proto> <port> hits=N` 全部正确。
6. **cron 整点自动触发**：写入两行 crontab 后 `cron reload` 显示 `已加载 2 个任务（坏行 0）`。等到分钟翻转（本次 34.4 s 后），串口：

```
cron: run job 1 at 17:46:00: echo cron-ok
cron: job 1 finished
cron: run job 2 at 17:46:00: wget http://example.com/ /home/user/cron.html
cron: job 2 finished
```

   终端显示 `echo cron-ok` 的输出 `cron-ok` 与 `wget` 的 200/577 字节结果；`cron` 显示 `已执行 2 · 上次 #2 17:46:00 wget ...`（截图 `docs/r6-cron.png`），`/proc/cron` 字段一致（截图 `docs/r6-cron-proc.png`）。
7. **断电重启后的持久化**：不敲任何键再次启动同一镜像，串口 `fw: loaded 1 rules (enabled=1 in=allow out=allow)`（flush 后留下的 `deny tcp 443` 规则，开机浏览器访问 HTTPS 时被拦：`fw: drop out proto=tcp port=443 total=1..3`）、`cron: loaded 2 jobs from /home/user/.crontab (0 bad lines)`，并在 17:47:00 再次自动触发两条任务——证明规则/任务跨重启保留且 cron 从桌面循环启动后无需交互即可工作。

### 已知限制

- 规则只匹配 IPv4 的协议 + 目的端口，没有源地址/网段、接口、状态跟踪（conntrack）或连接级日志。
- 入站端口匹配的是**目的端口**（发往本机服务的端口）；出站匹配的也是目的端口；icmp 一律按端口 0 匹配。
- cron 只有分钟粒度，最小 60 s 间隔；日与周同时限定时按 AND 匹配；任务在 GUI 主循环（单线程协作调度）里同步执行，长命令（例如下载）执行期间桌面不刷新；命令输出只进终端缓冲区与内核日志，没有邮件/日志文件落盘。
- 时间依赖 RTC（QEMU 默认跟随宿主机）；没有 NTP 同步。

## 四、相关文件

| 文件 | 说明 |
| --- | --- |
| `kernel/fw.c` / `fw.h` | 规则表、`fw_eval`/`fw_allow`、持久化、`fw_selftest` |
| `kernel/cron.c` / `cron.h` | 字段解析、crontab 加载、`cron_tick`/`cron_run`、格式化、`cron_selftest` |
| `kernel/net.c` | `ip_send_ex()` 出站钩子、`handle_ip()` 入站钩子 |
| `kernel/gui.c` | 桌面循环调用 `cron_tick()` |
| `kernel/main.c` | `fw_init(); fw_load(); cron_init();` |
| `kernel/vfs.c` | `/proc/fw`、`/proc/cron`，`PROC_N 16` |
| `kernel/shell.c` | `fw` / `cron` 命令、帮助、补全 |
| `kernel/ktest.c` | 第 17、18 项自检 |
| `docs/r6-*.png`、`docs/ktest-18.png` | 实测截图 |