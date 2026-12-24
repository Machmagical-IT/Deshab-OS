# 4 MiB 内核窗口与 ARP / hosts / DNS 缓存（r4）

本轮有两块改动：解除内核 1 MiB 装载上限并重排低端内存布局；在 `kernel/net.c` 中补上 ARP 邻居缓存、`/etc/hosts` 静态解析、DNS 正缓存与相应终端命令 / `/proc` 接口。

## 1. 内存布局（`kernel/layout.h`）

| 区域 | 地址 / 范围 | 说明 |
| --- | --- | --- |
| 内核镜像窗口 | `0x100000..0x500000` | 4 MiB（8192 扇区），`kernel.bin` 当前 979,234 B / 1913 扇区（23.3%） |
| `.bss` | `0x500000..0x600000` | 上限 1 MiB；当前 `__bss_end` 为 `0x569fac`，启动时校验不越界 |
| 页目录 | `0x600000` | 1 页（4 KiB） |
| 页表 | `0x601000..0x609000` | 8 页 |
| BSP 栈顶 | `0x620000` | 向下增长 |
| virtio-blk | `0x630000` / `0x634000` | vq arena / IO 区 |
| virtio-scsi | `0x640000` 起 64 KiB | arena / req / resp / data；旧 `0x1B0000` 实际落在新内核镜像范围内，已一并迁出 |
| UEFI 临时页表 | `0x680000` / `0x681000` / `0x682000` | PML4 / PDPT / PD |
| AP 栈 | `0x700000` 向下 | 8 个 AP × 8 KiB |
| heap1 | `0x700000..0x1F00000` | 24 MiB（旧 27 MiB） |
| heap2 | 96 MiB 起 | 仅在 RAM 高于 96 MiB 时追加 |

磁盘布局随之调整：

| LBA | 内容 |
| --- | --- |
| 0 | stage1（MBR） |
| 1–32 | stage2（`k_sectors` 占位由 `build.sh` 回填，当前 1913 扇区） |
| 64–8255 | kernel.bin 装载窗口（8192 扇区 / 4 MiB） |
| 8256–98303 | ext4 分区（90048 扇区 = 46,104,576 B，11256 个 4 KiB 块，卷标 `OMERATA`） |
| 98304–131071 | EFI 系统分区（16 MiB FAT16） |

`boot/stage2.asm` 不再固定读 2048 扇区：链接完成后 `build.sh` 读取 `kernel.bin` 实际字节数，回填 `k_sectors` 标记（`0x4B534543`）；上限 8192 扇区。`boot/stage1.asm`、`stage2*.asm`、`uefi*.asm`、`kernel/installer.c`、`kernel/main.c`、`apps/device_app.c` 中的 LBA 常量统一改为 `8256 / 90048`。

`main.c` 的 `raceprobe` 原来固定读 `blk_read(1026, 2, tb)`，换 LBA 后读到的是全零数据；现改为读 `EXT4_LBA + 2`（分区起点后 1024 B 的 ext4 超级块），串口日志输出 `main: raceprobe rc=0 ext4_magic=ef53`。

## 2. ARP 缓存

- 16 项缓存，TTL 300,000 ms；表项包含 IP、MAC、时间戳与使用标志。
- `arp_resolve(ip, mac)` 先查缓存（命中计 `arp_hits`），未命中才发 ARP 请求（计 `arp_misses`）。
- `handle_arp()` 同时处理 ARP 请求与应答：对任何 ARP 包学习发送者（计 `arp_learned`）；收到目标 IPv4 为本机的 ARP 请求时直接回 ARP 应答。
- `net_set_config()`（`ifconfig` 静态配置）与 `net_dhcp_release()`/重新绑定路径会清空 ARP 与 DNS 缓存。
- 新增大盘口接口：`net_arp_list(out, max)`、`net_arp_set(ip, mac)`、`net_arp_flush()`。

## 3. `/etc/hosts` 与解析优先级

默认 `/etc/hosts`（`tools/rootfs/etc/hosts`）：

```
127.0.0.1 localhost
10.0.2.2  host.lan gateway.lan
10.0.2.3  dns.lan
10.0.2.15 omerata.lan omerata
```

解析器特征：

- 每行 `IP 主机名 [别名...]`，`#` 后为注释；主机名匹配不区分大小写；
- 文件读入静态 3 KiB 缓冲（调用 `fs_readfile("/etc/hosts")`），文件不存在时直接回退 DNS；
- 命中计入 `hosts_hits`。

`net_resolve_ex(host, ip, source)` 的解析顺序与来源编号：

| source | 含义 |
| ---: | --- |
| 1 | IPv4 字面量 |
| 2 | `/etc/hosts` |
| 3 | DNS 缓存 |
| 4 | DNS 查询 |

`net_resolve(host, ip)` 是忽略来源的封装。`net_tcp_open()` 和 `net_http_get_raw()` 已改走 `net_resolve_ex()`，串口日志形如 `net: resolve example.com -> rc=0 src=4 ip=ac4293f3`。

## 4. DNS 正缓存

- 16 项，键为主机名（最长 63 字符），值为 IPv4 与过期毫秒时间。
- DNS 应答解析读取应答记录 TTL，并钳制到 30..3600 秒；过期自动跳过/失效。
- 每次 DNS 查询自增 `dns_id`；命中缓存计入 `dns_hits`，实际发送查询计入 `dns_queries`。
- 只缓存 A 记录的正结果，不缓存 NXDOMAIN/失败结果。

## 5. 终端、`/proc` 与统计

- `arp`：列出当前未过期邻居表项（IP、MAC、年龄）以及命中 / 未命中 / 学习计数。
- `arp -d`：清空 ARP 缓存。
- `arp <ip> <aa:bb:cc:dd:ee:ff>`：写入/更新静态表项（仍受 300 s TTL 约束）。
- `host <name>` / `nslookup <name>`：解析并显示来源，例如 `example.com -> 172.66.147.243 [DNS 查询]`，第二次为 `[DNS 缓存]`。
- `ifconfig` 新增两行缓存统计：`ARP 条数 / 命中 / 未命中 / 学习` 与 `DNS 缓存条数 / 命中 / 查询 / hosts 命中`。
- `/proc/arp`：列出 `ip  mac  age_s` 邻居表；`/proc/netdev` 增加 `arp_entries`、`arp_hits`、`arp_misses`、`arp_learned`、`dns_cache`、`dns_hits`、`dns_queries`、`hosts_hits`；两者的 VFS 大小改为 1024 字节。
- `ktest` 第 15 项「ARP/hosts」：验证 `net_arp_set/list/flush`、IPv4 字面量解析（source=1）与 `/etc/hosts` 中 `localhost` 解析（source=2）。

## 6. 实测结果（最终构建）

- 开机串口：`mem: image 100000..500000 window bss 500000..569fac`；`ext4: mounted 'OMERATA' bs=4096 blocks=11256`；`main: raceprobe rc=0 ext4_magic=ef53`；DHCP 绑定 `10.0.2.15`；进入桌面。
- `mem`：显示 4 MiB 窗口、423 KiB bss、页表 `600000-609000`、BSP `620000`、AP `700000 down`、heap1 24 MiB。
- `host localhost -> 127.0.0.1 [/etc/hosts]`；`host example.com` 首次 `[DNS 查询]`、第二次 `[DNS 缓存]`；`host omerata -> 10.0.2.15 [/etc/hosts]`。
- `arp` 显示学习到的网关 `10.0.2.2 52:55:a:0:2:2`；`arp 10.0.2.9 02:aa:bb:cc:dd:ee` 静态写入后 `ping -c 1 10.0.2.9` 命中缓存并超时退出（`ARP 1 条 / 命中 1 / 未命中 1 / 学习 3`）。
- `ping -c 2 example.com`：2/2 收到，rtt 310/315/320 ms；`cat /proc/arp` 列出表头与表项。
- `ktest`：15/15 全部通过。
- **ISO 安装**：QEMU i440fx + `ich9-ahci`，CD 走 legacy ATAPI、目标盘走 AHCI，64 MiB 空盘安装完成并通过整盘 CRC32 回读校验；安装得到磁盘与 `out/omerata.img` 的 SHA256 完全一致（`a9ce35797bf9dc6bcb8c0cda0c2c90ac3fd6007c0582710c7dc6391a2b9e9622`）。安装器界面显示新分区方案：引导与内核 LBA 0–8255（4128 KiB）、ext4 LBA 8256–98303（43.9 MiB）、EFI LBA 98304–131071（16.0 MiB）。
- **UEFI 启动**：`qemu-system-x86_64` + OVMF pflash（`edk2-x86_64-code.fd` + `edk2-i386-vars.fd`）启动最终 `omerata.img`；串口输出 `UEFI: Omerata loader`、`ext4: mounted 'OMERATA' bs=4096 blocks=11256`、`main: raceprobe rc=0 ext4_magic=ef53`，进入桌面。该 QEMU 11 / OVMF 组合在 TCG 下会触发 CPU 热插拔寄存器 bugcheck，实测命令加了 `-fw_cfg name=opt/org.tianocore/X-Cpuhp-Bugcheck-Override,string=yes` 跳过。

![mem 与 hosts/DNS 解析](r4-hosts-dns.png)
![ARP 邻居表与 ping](r4-arp-ping.png)
![ARP 静态表项与 ifconfig 缓存统计](r4-ifconfig-cache.png)
![ktest 15/15](ktest-15.png)
![ISO 安装器显示新分区布局](r4-iso-layout.png)
![ISO 安装完成并通过 CRC32 校验](r4-iso-done.png)
![UEFI 启动后桌面](r4-uefi.png)

## 7. 已知限制

- ARP 缓存固定 16 项、TTL 固定 300 s；表满时按最早时间戳槽位覆盖，没有独立的老化线程（查询时惰性判断过期）。
- hosts 文件限制 3 KiB，不支持 IPv6；DNS 只缓存 A 记录正结果，不缓存 TTL 过期后的负结果。
- 内核仍为 32 位；4 MiB 窗口只是装载上限，不是 64 位长模式。