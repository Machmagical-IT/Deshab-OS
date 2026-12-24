# OmerataOS DHCP 客户端与网络配置

> 后续版本已补齐 **T1/T2 自动续租、过期自动重新获取、租约持久化**，并修复静态配置/`release` 后 `/proc/netdev` 残留旧租约字段；详见 [`DHCP-LEASE.md`](DHCP-LEASE.md)。本文记录首版 DHCP/静态配置实现。

本轮补的是内核网络子系统里最缺的一环：e1000 网卡不再写死 `10.0.2.15`，启动时自动走 DHCP，终端可以手动改静态 IPv4，`/proc/netdev` 能读到租约字段。浏览器本轮没有改动。

## 1. 内核改动

### `kernel/net.c` / `kernel/net.h`

新增接口：

```c
int  net_parse_ip(const char *s, uint32_t *out);
int  net_set_config(uint32_t ip, uint32_t mask, uint32_t gw, uint32_t dns);
int  net_dhcp(int timeout_ms);        /* DISCOVER → OFFER → REQUEST → ACK */
int  net_dhcp_release(void);          /* 发送 RELEASE（type 7） */
int  net_dhcp_selftest(void);         /* 合成 BOOTREPLY 选项解析自检 */
```

`net_info_t` 扩展字段：

```c
typedef struct {
    int ready;
    uint8_t mac[6];
    uint32_t ip, mask, gw, dns;
    int dhcp;                 /* 0 静态/默认, 1 已绑定, 2 已释放 */
    uint32_t dhcp_server;
    uint32_t lease_s, t1_s, lease_age_s;
    uint32_t rx_frames, tx_frames, rx_bytes, tx_bytes;
} net_info_t;
```

### DHCP 报文与状态机

- 传输：UDP 源端口 `68` → 目的端口 `67`，源 IP `0.0.0.0`、目的 IP `255.255.255.255`，目的 MAC `FF:FF:FF:FF:FF:FF`，BOOTP `flags` 置 `0x8000`（广播回复）。
- 载荷固定 300 字节，magic cookie `99.130.83.99`，选项：
  - `53` Message Type：`1` DISCOVER、`3` REQUEST、`7` RELEASE；
  - `61` Client Identifier（类型 1 + MAC，6 字节）；
  - `55` Parameter Request List：subnet mask / router / DNS / lease / T1 / T2；
  - `50` Requested IP、`54` Server Identifier（REQUEST 时携带；server 为 0 时省略）；
  - `255` End，其余填 0。
- 解析 BOOTREPLY：校验 `op=2, htype=1, hlen=6`、xid、chaddr、magic cookie；解析 `OFFER(2)` / `ACK(5)` / `NAK(6)`，读取 `yiaddr`、`siaddr` 和选项 `53/54/1/3/6/51/58/59`。
- 时序：先 DISCOVER 等 OFFER，再 REQUEST 等 ACK；每 650 ms 重发一次，超时：开机自动 `1200 ms`，终端 `dhcp` 命令 `3500 ms`。
- 原子应用：收到 ACK 前不改 `my_ip` 等当前配置；失败或 NAK 时恢复原 `dhcp_state`，保留旧地址。
- 成功应用：写入 `my_ip / netmask_ip / gw_ip / dns_ip / dhcp_server / dhcp_lease_s / dhcp_t1_s / dhcp_acquired_ms`，`dhcp_state=2`，`gw_valid=0`（下次访问外网重新解析网关 MAC），并打印
  `net: dhcp bound <ip> mask <m> gw <g> dns <d> lease <s>s srv <s>`。
- 默认值兜底：未给掩码按 `/24`，未给租期按 3600 s，未给 T1 按租期一半；网关缺省时 DNS 退到网关。

### 广播、掩码与路由（`ip_send_ex`）

原来的 `ip_send()` 只能按 `(dst >> 8) == (my_ip >> 8)` 判断同网段并用网关 MAC 发包。现拆成：

```c
static int ip_send_ex(uint32_t src, uint32_t dst, uint8_t proto,
                      const uint8_t *payload, int len,
                      const uint8_t *dmac_fixed);
```

- `dmac_fixed` 非空：DHCP 广播等直接指定目的 MAC。
- `dst == 255.255.255.255`：广播 MAC。
- `(dst & netmask_ip) == (my_ip & netmask_ip)`：同网段先 ARP；网关或 slirp DNS 特例直接使用网关 MAC。
- 其它走网关：`gw_valid==0` 时先 `ensure_gateway()` → `arp_resolve(gw_ip)`。
- 原 `ip_send()` 变成 `ip_send_ex(my_ip, ...)` 的封装，原有 TCP/ICMP/DNS 调用保持兼容。

### 修复：处理包期间递归 `net_poll()` 导致旧 FIN 包被无限重入

最终联调发现一个真实挂死点：`ifconfig eth0 10.0.2.40 ...` 改成静态地址后，如果 RX 环里还留着开机自检的连接 FIN/ACK，执行 `dhcp` 时：

1. `net_poll()` 读到槽位 8 的旧 TCP FIN/ACK，`handle_tcp()` 回 ACK；
2. 此时 `gw_valid=0`，`ip_send_ex()` → `ensure_gateway()` → `arp_resolve()` → **递归 `net_poll()`**；
3. 原实现先调用 `handle_frame()`，之后才清 `d->status`、推进 `rx_next`，递归 `net_poll()` 又读到同一个槽位 8，再次回 ACK → 再递归，最终栈溢出，串口只剩 `EXCEPTION`。

修复（`net_poll()`）：先把当前帧复制到本地缓冲，立即清 `d->status`、推进 `rx_next` 并写 `E1000_RDT`，然后才调用 `handle_frame()`。这样递归处理不会重读同一描述符，也避免把槽位释放给硬件后被立刻覆写。修复后静态配置再 `dhcp` 可以正常拿回 `10.0.2.15`。

### 开机自动 DHCP（`kernel/main.c`）

`net_init()==0` 后调用 `net_dhcp(1200)`：

- 成功：`[ OK ] net: e1000 DHCP 10.0.2.15/255.255.255.0`
- 失败：回退默认静态地址并打印 `[ OK ] net: e1000 static ip (DHCP timeout)`

## 2. 终端命令与 `/proc/netdev`

### `ifconfig`

- `ifconfig` / `ifconfig eth0` / `ifconfig -a`：显示 MAC、IPv4/掩码/网关/DNS、配置状态（DHCP 已租约 · 服务器 · 租期 · 已用 / 已释放 / 静态未绑定）、RX/TX。
- 支持前缀与关键字两种写法：
  - `ifconfig eth0 10.0.2.40/24`
  - `ifconfig eth0 10.0.2.40 255.255.255.0 10.0.2.2 10.0.2.3`（位置参数：IP 掩码 网关 DNS）
  - `ifconfig eth0 10.0.2.40 netmask 255.255.255.0 gateway 10.0.2.2 dns 10.0.2.3`
  - 关键字也可用 `mask` / `gw`；`ifconfig eth0 dhcp` 等价 `dhcp`。
- 非法地址、前缀不在 1..32、网关不在当前子网都会报错且不修改配置。

### `dhcp [status|renew|release]`

- 无参数或 `renew` / `up` / `discover`：广播 DISCOVER，等待 OFFER/ACK；失败保留原配置。
- `status`：显示绑定状态、IP/掩码/网关/DNS、服务器、租期和已用秒数；未绑定或已释放有单独提示。
- `release`：发送 RELEASE 广播并进入已释放状态（保留当前 IPv4，可再次 `dhcp`）。
- `help` / `man` / Tab 补全都已加入 `dhcp`。

### `/proc/netdev`

新增字段（`kernel/vfs.c`）：

```text
netmask:     255.255.255.0
dhcp:        1                # 0 静态，1 已绑定，2 已释放
dhcp_server: 10.0.2.2
lease_s:     86400
t1_s:        43200
lease_age_s: 14
```

`vfs_stat()` 中 `/proc/netdev` 大小由 256 扩到 448 字节；`ifconfig` 与 `/proc/netdev` 共用 `net_info()`，字段一致。

## 3. `ktest` 自检

`ktest` 从 12 项增至 13 项，新增第 13 项「DHCP」：构造合成 BOOTREPLY（192.168.50.23 / server 192.168.50.1 / 掩码 / 网关 / DNS / 租期 3600 / T1 1800 / T2 3150）调用 `dhcp_parse`，校验 OFFER 各字段后恢复全局状态。

## 4. 实测（最终构建，QEMU q35 + e1000，`-smp 2`）

| 项目 | 结果 |
| --- | --- |
| 开机自动 DHCP | `net: dhcp bound 10.0.2.15 mask 255.255.255.0 gw 10.0.2.2 dns 10.0.2.3 lease 86400s srv 10.0.2.2` |
| 启动摘要 | `[ OK ] net: e1000 DHCP 10.0.2.15/255.255.255.0` |
| `ifconfig` | `DHCP 已租约 · 服务器 10.0.2.2 · 租期 86400 s · 已用 … s` |
| 静态位置参数 | `ifconfig eth0 10.0.2.40 255.255.255.0 10.0.2.2 10.0.2.3` 成功 |
| 静态后再 `dhcp`（原挂死路径） | 成功重新绑定 `10.0.2.15`，不再异常/挂死 |
| `dhcp release` → `dhcp` | `net: dhcp released 10.0.2.15`，随后 `dhcp bound` |
| `ping -c 2 example.com` | DNS 104.20.23.154，2/2 收到，丢包 0%，rtt 320 ms |
| `cat /proc/netdev` | `netmask` / `dhcp:1` / `dhcp_server` / `lease_s:86400` / `t1_s:43200` / `lease_age_s` 正确 |
| `ktest` | 13/13 通过，含 DHCP 选项解析探针 |

![ifconfig 显示 DHCP 租约](docs/dhcp-ifconfig.png)
![静态配置后 dhcp 重新绑定](docs/dhcp-reacquire.png)
![dhcp release 后重新获取](docs/dhcp-release.png)
![ping 域名](docs/dhcp-ping.png)
![/proc/netdev 租约字段](docs/dhcp-netdev.png)
![ktest 13/13](docs/ktest-13.png)

## 5. 硬限制（首版；后续版本已更新见 [`DHCP-LEASE.md`](DHCP-LEASE.md)）

- 首版仅单个租约、不落盘持久化；后续版本已增加 `/home/user/.dhcp.lease` 与重启恢复。
- 首版不实现后台自动续租定时器；后续版本已在桌面主循环加入 T1/T2/过期状态机。
- 只支持广播式 DHCP（无 relay/INIT-REBOOT）；选项解析只覆盖用到的 53/54/1/3/6/51/58/59，DNS 只取第一个。
- 静态配置只改运行期变量，不写回配置文件；后续版本在静态配置/释放时会清空旧租约字段并删除租约文件。