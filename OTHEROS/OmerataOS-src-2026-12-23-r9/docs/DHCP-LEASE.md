# DHCP 自动续租（T1/T2/过期重获取）与租约持久化

本轮把 DHCP 从“能拿到地址”补成“长期可用”：绑定后由内核桌面主循环驱动状态机，在 T1 自动续租、T2 自动重绑定、租约过期自动清空并重新 DISCOVER；租约写入 ext4 的 `/home/user/.dhcp.lease`，重启直接恢复未过期租约；静态配置与 `release` 会清理租约字段和租约文件。

## 1. 状态机与定时

`kernel/net.c` 新增全局状态：

- `dhcp_auto`：DHCP 是否接管配置（静态配置或 `release` 后为 0）。
- `dhcp_async`：异步获取阶段，`0` 无、`1` 已发 DISCOVER 等 OFFER、`2` 已发 REQUEST 等 ACK。
- `dhcp_renew_stage`：`0` 空闲、`1` T1 续租（unicast）、`2` T2 重绑定（broadcast）。
- `dhcp_renew_ok/fail/expired`、`dhcp_persist` 统计与持久化状态。

`kernel/gui.c` 桌面主循环顶部调用 `net_dhcp_tick()`（内部 10 ms 节流），先 `net_poll()` 排空网卡 RX，再推进状态机。`kernel/main.c` 开机改调 `net_dhcp_boot(1200)`。

### 时间点

- **T1（默认 `lease/2`，或服务器选项 58）**：发送 unicast `REQUEST` 到 `dhcp_server:67`，`ciaddr=my_ip`，选项不带 50/54，`flags` 不置广播；`ip_send_ex` 会 ARP 解析服务器/网关。每 2 s 重发，日志 `net: dhcp T1 renewing`。
- **T2（默认 `lease*7/8`，或服务器选项 59）**：将 `dhcp_renew_stage` 切到 2，发送 broadcast `REQUEST`（`ciaddr=my_ip`、广播标志 0x8000）到 `255.255.255.255:67`，每 2 s 重发，日志 `net: dhcp T2 rebinding`。
- **收到 ACK**：`dhcp_renew_apply()` 用新 ACK 覆盖 IP/掩码/网关/DNS/服务器/T1/T2，用未携带选项时保留当前租约值，重置 `acquired_ms`、保存新租约，日志 `net: dhcp renewed …` 或 `net: dhcp rebound …`。
- **收到 NAK**：`dhcp_renew_fail++`，清空租约字段/删除租约文件，立即进入异步 DISCOVER，日志 `net: dhcp renew NAK`。
- **到达 lease 仍未收到 ACK**：`dhcp_expired++`，清空字段/删除租约文件，进入异步获取，日志 `net: dhcp lease expired, discovering`。
- **异步获取**：`dhcp_start_acquire()` 发 DISCOVER（每 2 s 重发）→ 收到 OFFER 发 REQUEST（每 2 s 重发）→ 收到 ACK 调 `dhcp_apply_lease(..., "bound")` 重新绑定并保存。若收到 NAK 则重新 DISCOVER。

`dhcp_norm_times()` 兜底：租期缺省 3600 s、最长 30 天；T1 缺省 `lease/2`；T2 缺省 `t1 + 3/4*(lease-t1)`，始终满足 `t1 < t2 < lease`。

## 2. 租约持久化

路径：`/home/user/.dhcp.lease`，文本格式（`OMDHCP1` 首行）：

```text
OMDHCP1
ip=167772687
mask=4294967040
gw=167772674
dns=167772675
server=167772674
lease=86400
t1=43200
t2=75600
expires=1797749712
mac0=82
mac1=84
mac2=0
mac3=18
mac4=52
mac5=86
```

- `expires` 是 UTC 秒（`timer_epoch()` 由 RTC 本地时间减去时区得到，开机由 RTC 初始化）。
- `dhcp_save_lease()` 在每次 bind/renew/rebind 后调用 `fs_writefile()` 写入并 `dhcp_persist=1`，日志 `net: dhcp lease saved expires=…`。
- `dhcp_unlink_lease()` 在静态配置、`release`、NAK、过期/租约文件损坏时删除文件并 `dhcp_persist=0`。
- 开机 `net_dhcp_boot()`：读取并校验 `OMDHCP1` 头、字段与 MAC；未过期则**直接恢复** `my_ip/netmask/gw/dns/server/lease/t1/t2`，用 `剩余租期` 反推 `age` 设置 `dhcp_acquired_ms`，保留原文件，日志
  `net: dhcp restored 10.0.2.15 … remaining 86382s …`。若已过期则打印 `saved lease expired` 后走完整 DISCOVER；文件损坏打印 `lease file invalid` 并忽略。
- 恢复后的租约继续按 T1/T2 定时在后台向服务器确认：若满 T1 时租约年龄已超过 T1，首个 tick 会立即发起续租/重绑定；若仍未恢复成功，到期即自动重新 DISCOVER。

## 3. 字段清理

- `net_set_config()`：`dhcp_state=0`、`dhcp_auto=0`、清除 `dhcp_server/lease_s/t1_s/t2_s/acquired_ms`、`dhcp_unlink_lease()`、`gw_valid=0`，`/proc/netdev` 显示 `dhcp:0`、`dhcp_server:0.0.0.0`、`lease_s/t1_s/t2_s/lease_age_s/lease_remaining_s:0`、`persisted:0`。
- `net_dhcp_release()`：发送 RELEASE 后同样清零字段、删除租约文件、`dhcp:2`；保留当前 IPv4 便于立即 `dhcp` 重新获取。
- `net_info_t` 扩展：`t2_s`、`lease_remaining_s`、`renew_stage`、`renew_ok`、`renew_fail`、`expired`、`persisted`。

## 4. 终端与 `/proc/netdev`

- `dhcp status` 增加剩余时间、T1/T2、续租成功/失败/过期次数、续租状态、`/home/user/.dhcp.lease` 持久化状态。
- `ifconfig` 增加自动续租状态行与持久化提示；租约过期重新获取期间显示“正在重新获取”。
- `/proc/netdev` 新增字段（`vfs_stat` 大小 448 → 640 字节）：
  `t2_s`、`lease_remaining_s`、`renew_stage`、`renew_ok`、`renew_fail`、`expired`、`persisted`。
- `ktest` 增至 14 项：新增第 14 项「租约持久化」，构造合法 `OMDHCP1` 文本并校验解析（IP/掩码/网关/DNS/服务器/租期/T1/T2/到期/MAC），同时验证坏头被拒绝。

## 5. 实测（最终构建，QEMU q35 + e1000）

### 5.1 开机获取、重启恢复（QEMU user/slirp）

```text
# 第一次启动
net: dhcp bound 10.0.2.15 mask 255.255.255.0 gw 10.0.2.2 dns 10.0.2.3 lease 86400s t1 43200s t2 75600s srv 10.0.2.2
net: dhcp lease saved expires=1797749375

# 同一磁盘直接重启
net: dhcp restored 10.0.2.15 mask 255.255.255.0 gw 10.0.2.2 dns 10.0.2.3 lease 86400s t1 43200s t2 75600s remaining 86382s srv 10.0.2.2
```

### 5.2 T1 自动续租（slirp，临时把 `.dhcp.lease` 改成 lease=24/t1=6/t2=15）

```text
net: dhcp restored 10.0.2.15 ... lease 24s t1 6s t2 15s remaining 22s ...
net: dhcp T1 renewing
net: dhcp lease saved expires=1797749445
net: dhcp renewed 10.0.2.15 mask 255.255.255.0 gw 10.0.2.2 dns 10.0.2.3 lease 86400s t1 43200s t2 75600s srv 10.0.2.2
```

### 5.3 T2 重绑定（自建 QEMU socket-net 原始 DHCP 服务端：忽略 unicast RENEW，仅回复 broadcast REBIND；lease=40 t1=24 t2=32）

服务端记录：`RENEW -> ignored` ×4 → `REBIND -> ACK`；内核串口：

```text
net: dhcp bound 10.0.2.15 ... lease 40s t1 24s t2 32s srv 10.0.2.2
net: dhcp T1 renewing
net: dhcp T2 rebinding
net: dhcp lease saved expires=1797663331
net: dhcp rebound 10.0.2.15 ... lease 40s t1 24s t2 32s srv 10.0.2.2
```

### 5.4 租约过期自动重新获取（服务端忽略 RENEW/REBIND，只回复 DISCOVER/selecting REQUEST；lease=40 t1=24 t2=32）

服务端记录：`RENEW -> ignored` ×4 → `REBIND -> ignored` ×4 → `DISCOVER -> OFFER` → `SELECT -> ACK`；内核串口：

```text
net: dhcp T1 renewing
net: dhcp T2 rebinding
net: dhcp lease expired, discovering
net: dhcp lease saved expires=1797663276
net: dhcp bound 10.0.2.15 ... lease 40s t1 24s t2 32s srv 10.0.2.2
```

### 5.5 交互回归（slirp）

| 项目 | 结果 |
| --- | --- |
| `dhcp status` | 显示绑定、已用/剩余、T1/T2、续租计数 0/0/0、持久化已写入 `/home/user/.dhcp.lease` |
| `cat /proc/netdev` | `t2_s:75600`、`lease_remaining_s`、`renew_stage:0`、`renew_ok/renew_fail/expired`、`persisted:1` |
| `cat /home/user/.dhcp.lease` | `OMDHCP1` 租约文本完整可读 |
| 静态配置 `ifconfig eth0 10.0.2.40 255.255.255.0 10.0.2.2 10.0.2.3` | 成功；`/proc/netdev` 中 `dhcp:0`，服务器/租期/T1/T2/remaining 全为 0，`persisted:0` |
| 静态后 `dhcp`（原挂死路径） | 重新绑定 `10.0.2.15`，无异常 |
| `dhcp release` + `dhcp status` | 显示已释放、无活动租约、租约文件已清除；`/proc/netdev` 中 `dhcp:2`、租约数字全 0、`persisted:0` |
| `ping -c 2 example.com` | 2/2 收到，丢包 0%，rtt 190/255/320 ms |
| `ktest` | 14/14 通过，含「租约持久化」项 |

## 6. 截图

![dhcp status：续租计数与持久化](docs/dhcp-lease-status.png)
![ifconfig 自动续租状态](docs/dhcp-ifconfig.png)
![/proc/netdev 新字段](docs/dhcp-netdev.png)
![租约文件内容](docs/dhcp-lease-file.png)
![静态配置后租约字段清零](docs/dhcp-static-cleared.png)
![静态后 dhcp 重新绑定](docs/dhcp-reacquire.png)
![release 后 /proc/netdev 字段清零](docs/dhcp-release.png)
![release 后 dhcp status](docs/dhcp-release-status.png)
![ping 域名](docs/dhcp-ping.png)
![ktest 14/14](docs/ktest-14.png)

## 7. 已知限制

- 仅单租约、单个 DHCP 客户端状态；仅广播式 DISCOVER/INIT 获取，续租为 unicast REQUEST，重绑定/过期重获取为 broadcast。
- 恢复时直接信任未过期的本地租约，不执行 INIT-REBOOT 探测；确认依赖 T1/T2 的后续续租流程（QEMU slirp 不响应不带服务器标识的 INIT-REBOOT 请求，因此改为恢复后按 T1/T2 确认）。
- `expires` 依赖 RTC 时钟；若系统时钟被大幅回拨，租约可能被判定为未过期。`timer_epoch()` 使用 32 位秒，2038 年后需扩展。
- 静态配置不写入独立配置文件，重启仍按 DHCP 获取（但静态配置时已删除旧 `.dhcp.lease`）。
- `/proc/netdev` 新字段使 `vfs_stat` 大小变为 640 字节。