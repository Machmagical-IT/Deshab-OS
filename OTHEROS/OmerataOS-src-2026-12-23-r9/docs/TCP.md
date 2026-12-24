# TCP 可靠传输层（r5）

r4 及之前的 TCP 是「单连接、发后不管」：`tcp_send()` 组包交给 `ip_send()` 就返回，按 SYN/FIN/载荷长度推进序号；收包只认 SYN|ACK、顺序载荷和 FIN，**完全忽略 ACK**，没有重传、没有 RST、不跟踪对端窗口。丢一个包整条连接就静默卡死。r5 把它补成一个最小但完整的可靠传输层。

## 1. 状态机

`kernel/net.c`：

```
enum { TCP_CLOSED, TCP_SYN_SENT, TCP_ESTAB, TCP_FIN_WAIT, TCP_RESET };
```

- `tcp_connect()`：ISN 不再固定为 `0x12345678`，改为 `0x12345678 + uptime_ms * 2654435761`（每次连接不同，避免旧连接残包串线）。进入 `SYN_SENT` 后 3 s 内每 600 ms 重发一次 SYN（重发复用同一 ISN），计入 `syn_retries`。
- 收到 SYN|ACK：校验 `ack == isn + 1`（不符回 RST），解析 TCP 选项里的 MSS（kind 2 / len 4，钳到 536..1460 且只取比本地上限小的值），置 `ESTABLISHED` 并回 ACK。
- 收到 RST：`rst_rx++`，连接置 `RESET`、`tcp_dead=1`、清空重传队列；上层 `net_tcp_read/write` 立即返回 -1，不再空等超时。
- 不属于本连接的包（端口不符、连接已关闭）：只要不是 RST 且目的 IP 是本机单播，就按 RFC 793 回 RST（来包带 ACK → `seq=ack` 的纯 RST；否则 `RST|ACK`，`ack=seq+payload+SYN+FIN`），让对端快速拆链而不是反复重传。计入 `rst_tx`。
- `net_tcp_close()`：发 FIN|ACK 进入 `FIN_WAIT`，600 ms 内等 FIN 被确认（`snd_una >= fin_seq+1`），300 ms 未确认重发一次 FIN；结束后回到 `CLOSED`（被 RST 则保持 `RESET`）。

## 2. 重传队列与 RTO

```
#define TXQ_N   12        /* 环形队列容量：12 段 */
#define TXQ_SEG 1200      /* 每段最大载荷 */
typedef struct { uint32_t seq, tx_ms; uint16_t len, retries; uint8_t data[1200]; } txseg_t;
```

- 所有带载荷的 `tcp_send()` 先入队再上线；队列满时忙等 `net_poll()`（5 s 预算），连接已死立即失败。
- `tcp_retrans_tick()` 挂在 `net_poll()` 开头（`static busy` 防重入）：队首段超过 `tcp_rto_ms` 未确认就重发，`retries++`、RTO 翻倍（300→600→1200→2400 封顶）；重传 6 次仍无 ACK 判连接死亡（`timeouts++`、`RESET`、清队列、写内核日志）。
- 累计 ACK：`tcp_apply_ack()` 用回绕安全的 `seq_lt/seq_le`（`(int32_t)(a-b)`）判断 `snd_una < ack <= snd_nxt`，`txq_ack()` 只弹出**整段被确认**的段；部分 ACK 保留整段、下次整段重发（不做段内拆分，保持简单）。新 ACK 会把 RTO 复位回 300 ms 并重置队首计时。
- 快速重传：连续 3 个纯重复 ACK（`ack==snd_una`、无载荷、头长 20、无 SYN/FIN/RST）立即重发队首段，不等 RTO，计入 `fast_retrans`。
- 零窗口：对端通告 `win==0` 时停发数据，按 RTO 节流发零窗口探测（`seq=snd_una-1` 的纯 ACK），收到窗口更新后自动恢复。
- 每个收到的本连接包都刷新 `tcp_peer_win`；`net_tcp_write()` 的分片上限取 `min(1200, peer_mss, peer_win - inflight)`，队满/窗满忙等，发完再等队列排空（15 s 总预算）——TLS 握手与 HTTPS 正文走这条路，每个 flight 多等约 1 RTT 换可靠交付。原始 HTTP GET 仍走 `tcp_send()` 直发，但由重传 tick 兜底。

## 3. 丢包注入调试

`tcptest <0-8>`（`net_tcp_drop_arm(n)`）：接下来 n 个**新数据段**只入队、不上线（序号照常推进），模拟链路丢包；队列里的段仍会按 RTO 重传，因此可以亲眼看到「注入 → 超时 → 重传 → 对端 ACK → 下载成功」。SYN/FIN/纯 ACK 不受注入影响。串口会打印：

```
tcp: inject drop seq=5e7f7d1f len=309
tcp: retransmit seq=5e7f7d1f len=309 try=1 rto=300
```

## 4. 连接可见性：`ss` 与 `/proc/tcp`

`ss`（别名 `tcpstat`）打印当前连接与开机累计统计；`/proc/tcp` 是同一份数据的 key:value 文本（约 450 B），可 `cat`、可被应用读取：

```
state: reset
local: 10.0.2.15:49155
peer: 10.0.2.2:9
snd_una: …  snd_nxt: …  rcv_nxt: …
peer_win: 8192  peer_mss: 1200  rto_ms: 300
inflight: 0  queued: 0
retrans: 1  syn_retries: 0  fast_retrans: 0  timeouts: 0  dup_acks: 0
rst_rx: 1  rst_tx: 2  dropped: 1
bytes_sent: 1933  bytes_acked: 1933  bytes_recv: 38975
open_ok: 3  open_fail: 1
```

字段含义：`inflight/queued` 为未确认字节数与在队段数；`bytes_sent/acked/recv` 为提交上线、被对端确认、收到的载荷字节；`open_ok/open_fail` 为 `tcp_connect` 成败次数（RST 拒绝计失败）。

## 5. 自检

`ktest` 第 16 项「TCP 重传」调 `net_tcp_selftest()`：序号回绕比较（`0xFFFFFFF0 < 0x10`）、入队/在途字节、旧 ACK 不弹段、整段 ACK 弹出、部分 ACK 保留尾段、40 轮环形复用、超长段拒绝。自检用**静态**临时队列（14 KiB 的 `txq_t` 放栈上会溢出 8 KiB 任务栈），不碰活连接。每项结果同时写内核日志（`ktest: <名> OK/FAIL`），串口与 `dmesg` 可直接核对。

## 6. 实测（QEMU 11 + slirp，e1000）

- `ktest` 16/16 通过（串口逐项 `ktest: … OK`）。
- `tcptest 1` + `wget http://example.com/ …`：串口 `inject drop` → `retransmit … try=1 rto=300`，下载仍成功落盘（577 B 明文），`ss` 显示重传 1、注入丢弃 1、提交=确认字节。
- `wget https://example.com/ …`：TLS 握手与正文走可靠 write，HTTP 200、chunked+gzip 内核解码落盘，回归通过。
- `wget http://10.0.2.2:9/`（拒绝端口）：slirp 回 RST，串口 `tcp: RST received, connection aborted`，`wget` 立即报 `TCP connect failed` 而非空等 3 s；`ss` 状态 RESET、`rst_rx 1`、`open_fail 1`。
- 开机浏览器首页 HTTPS 抓取（m.baidu.com）在新 TCP 层下正常完成，chunked+gzip 解码与 Cookie 落盘不变。

## 7. 已知限制

- 仍是**单连接**模型：同一时刻只有一条 TCP 连接（浏览器/wget/DNS-over-TCP 串行使用），没有 listen/accept、没有并发 socket 表。
- 不做段内部分重传（部分 ACK 整段重发）、不做 SACK、不做拥塞窗口（只跟踪对端通告窗口）；RTO 为固定起点 300 ms 的指数退避，未做 RTT 采样平滑。
- 接收侧仍按「顺序载荷才收、乱序/重复直接回 ACK 丢弃」处理，没有接收重组队列；TLS 接收环满时超出部分丢弃（沿用 r4 行为）。
- `tcptest` 只注入新数据段，不注入 SYN/FIN/ACK；要验证 SYN 重试需外部丢包（slirp 不支持注入）。