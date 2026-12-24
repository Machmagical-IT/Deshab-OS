#include "kstd.h"
#include "net.h"
#include "rustmod.h"
#include "ext4.h"
#include "fw.h"
#include "ksec.h"

/* One Cookie header shared by the browser and any future caller.  The
   browser owns the jar; the network layer only pastes the header in. */
static char req_cookie[480];
void net_set_cookie_header(const char *c)
{
    int i = 0;
    if (c) { while (c[i] && i < (int)sizeof(req_cookie) - 1) { req_cookie[i] = c[i]; i++; } }
    req_cookie[i] = 0;
}

static void req_add_cookie(char *req, int cap)
{
    if (!req_cookie[0]) return;
    int n = (int)strlen(req);
    if (n < 4) return;
    n -= 4;                          /* strip the final CRLFCRLF */
    req[n] = 0;
    ksnprintf(req + n, cap - n, "\r\nCookie: %s\r\n\r\n", req_cookie);
}
#include "timer.h"
#include "bearssl.h"

/* ------------------------------------------------------------------ PCI */
static uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11)
                  | ((uint32_t)func << 8) | (off & 0xFC);
    outl(0xCF8, addr);
    return inl(0xCFC);
}
static void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v)
{
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11)
                  | ((uint32_t)func << 8) | (off & 0xFC);
    outl(0xCF8, addr);
    outl(0xCFC, v);
}

/* --------------------------------------------------------------- e1000 */
#define E1000_CTRL   0x0000
#define E1000_STATUS 0x0008
#define E1000_TCTL   0x0400
#define E1000_TDBAL  0x3800
#define E1000_TDBAH  0x3804
#define E1000_TDLEN  0x3808
#define E1000_TDH    0x3810
#define E1000_TDT    0x3818
#define E1000_TIPG   0x0410
#define E1000_RDBAL  0x2800
#define E1000_RDBAH  0x2804
#define E1000_RDLEN  0x2808
#define E1000_RDH    0x2810
#define E1000_RDT    0x2818
#define E1000_RCTL   0x0100
#define E1000_RAL0   0x5400
#define E1000_RAH0   0x5404

typedef struct {
    uint64_t addr;
    uint16_t len, csum;
    uint8_t status, errors;
    uint16_t special;
} __attribute__((packed)) rx_desc_t;

typedef struct {
    uint64_t addr;
    uint16_t len;
    uint8_t cso, cmd;
    uint8_t status, css;
    uint16_t special;
} __attribute__((packed)) tx_desc_t;

#define RING_N 16
static rx_desc_t rx_ring[RING_N] __attribute__((aligned(16)));
static tx_desc_t tx_ring[RING_N] __attribute__((aligned(16)));
static uint8_t rx_buf[RING_N][2048] __attribute__((aligned(16)));
static uint8_t tx_buf[RING_N][2048] __attribute__((aligned(16)));

static volatile uint32_t *mmio;
static uint32_t my_ip, gw_ip, dns_ip, netmask_ip = 0xFFFFFF00u;
static uint32_t rx_frames, tx_frames, rx_bytes, tx_bytes;
/* DHCP client state: 0 none/static, 1 selecting, 2 bound, 3 released */
static int dhcp_state;
static int dhcp_negotiating;
static uint32_t dhcp_xid;
static int dhcp_rxmsg;                       /* 2 OFFER, 5 ACK, 6 NAK */
static uint32_t dhcp_offer_ip, dhcp_offer_server, dhcp_offer_mask;
static uint32_t dhcp_offer_gw, dhcp_offer_dns, dhcp_offer_lease, dhcp_offer_t1, dhcp_offer_t2;
static uint32_t dhcp_ack_ip, dhcp_ack_server, dhcp_ack_mask;
static uint32_t dhcp_ack_gw, dhcp_ack_dns, dhcp_ack_lease, dhcp_ack_t1, dhcp_ack_t2;
static uint32_t dhcp_server, dhcp_lease_s, dhcp_t1_s, dhcp_t2_s, dhcp_acquired_ms;
static uint32_t dhcp_xid_ctr = 0x4F4D0001u;
#define DHCP_LEASE_PATH "/home/user/.dhcp.lease"
static int dhcp_auto;                 /* DHCP owns the configuration       */
static int dhcp_async;                /* 0 none, 1 DISCOVER, 2 REQUEST     */
static int dhcp_renew_stage;          /* 0 none, 1 T1 renew, 2 T2 rebind   */
static uint32_t dhcp_async_last_tx_ms, dhcp_async_req_ip, dhcp_async_req_srv;
static uint32_t dhcp_renew_last_tx_ms;
static uint32_t dhcp_renew_ok, dhcp_renew_fail, dhcp_expired;
static int dhcp_persist;
static uint32_t dhcp_tick_last_ms;
static int icmp_got, icmp_got_ttl, icmp_got_len;
static uint16_t icmp_id = 0x4F4D, icmp_seq;
static uint8_t mac[6];
static int nic_ok;
static int rx_next, tx_next;
void net_poll(void);
static char last_err[64];

static inline void wr(int reg, uint32_t v) { mmio[reg / 4] = v; }
static inline uint32_t rd(int reg) { return mmio[reg / 4]; }

static void mac_default(void)
{
    mac[0] = 0x52; mac[1] = 0x54; mac[2] = 0x00;
    mac[3] = 0x12; mac[4] = 0x34; mac[5] = 0x56;
}

int net_init(void)
{
    for (int slot = 0; slot < 32; slot++) {
        uint32_t id = pci_read32(0, (uint8_t)slot, 0, 0x00);
        if ((id & 0xFFFF) != 0x8086) continue;
        uint16_t dev = (uint16_t)(id >> 16);
        if (!(dev == 0x100E || dev == 0x100F || dev == 0x10D3)) continue;
        uint32_t bar = pci_read32(0, (uint8_t)slot, 0, 0x10) & ~0xFu;
        if (!bar || (pci_read32(0, (uint8_t)slot, 0, 0x10) & 1)) continue;
        mmio = (volatile uint32_t *)bar;
        uint32_t cmd = pci_read32(0, (uint8_t)slot, 0, 0x04);
        pci_write32(0, (uint8_t)slot, 0, 0x04, cmd | 0x6);

        /* soft reset, wait for the internal clock to settle */
        wr(E1000_CTRL, rd(E1000_CTRL) | 0x04000000);
        for (volatile int i = 0; i < 200000; i++) ;
        wr(E1000_CTRL, 0x00000060);   /* SLU | ASDE */

        uint32_t ral = rd(E1000_RAL0), rah = rd(E1000_RAH0);
        if ((rah & 0xFFFF) || (ral & 0xFFFFFF))
            for (int i = 0; i < 6; i++) mac[i] = (uint8_t)((i < 4 ? ral >> (i * 8) : rah >> ((i - 4) * 8)) & 0xFF);
        else
            mac_default();
        wr(E1000_RAL0, (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) |
                       ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24));
        wr(E1000_RAH0, 0x80000000u | (uint32_t)mac[4] | ((uint32_t)mac[5] << 8));

        for (int i = 0; i < RING_N; i++) {
            rx_ring[i].addr = (uint64_t)(uint32_t)rx_buf[i];
            rx_ring[i].status = 0;
            tx_ring[i].addr = (uint64_t)(uint32_t)tx_buf[i];
            tx_ring[i].status = 0x01; /* free */
        }
        wr(E1000_RDBAL, (uint32_t)rx_ring); wr(E1000_RDBAH, 0);
        wr(E1000_RDLEN, RING_N * sizeof(rx_desc_t));
        wr(E1000_RDH, 0); wr(E1000_RDT, RING_N - 1);
        wr(E1000_RCTL, 0x04008002 | 0x30);   /* EN | BAM | SECRC | UPE | MPE | 2048 */

        wr(E1000_TDBAL, (uint32_t)tx_ring); wr(E1000_TDBAH, 0);
        wr(E1000_TDLEN, RING_N * sizeof(tx_desc_t));
        wr(E1000_TDH, 0); wr(E1000_TDT, 0);
        wr(E1000_TCTL, 0x000400FA);
        wr(E1000_TIPG, 0x0060200A);
        rx_next = 0; tx_next = 0;
        my_ip  = (10u << 24) | (0u << 16) | (2u << 8) | 15u;
        gw_ip  = (10u << 24) | (0u << 16) | (2u << 8) | 2u;
        dns_ip = (10u << 24) | (0u << 16) | (2u << 8) | 3u;   /* QEMU slirp DNS */
        nic_ok = 1;
        klog("net: e1000 %04x at %08x, mac %02x:%02x:%02x:%02x:%02x:%02x",
             dev, (uint32_t)bar, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return 0;
    }
    klog("net: no e1000 found");
    return -1;
}

int net_ready(void) { return nic_ok; }
void net_mac(uint8_t out[6]) { for (int i = 0; i < 6; i++) out[i] = mac[i]; }

/* ------------------------------------------------------------- helpers */
static uint16_t csum16(const uint8_t *p, int len, uint32_t sum)
{
    while (len > 1) { sum += ((uint32_t)p[0] << 8) | p[1]; p += 2; len -= 2; }
    if (len) sum += (uint32_t)p[0] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

static int eth_send(const uint8_t *dst, uint16_t type, const uint8_t *payload, int len)
{
    if (!nic_ok || len > 1500) return -1;
    int i = tx_next;
    tx_desc_t *d = &tx_ring[i];
    for (int k = 0; k < 200000 && !(d->status & 0x01); k++) ;
    uint8_t *b = tx_buf[i];
    for (int k = 0; k < 6; k++) { b[k] = dst[k]; b[6 + k] = mac[k]; }
    b[12] = (uint8_t)(type >> 8); b[13] = (uint8_t)type;
    for (int k = 0; k < len; k++) b[14 + k] = payload[k];
    d->len = (uint16_t)(14 + len);
    d->cso = 0; d->cmd = 0x0B; d->status = 0; d->css = 0; d->special = 0;
    tx_next = (tx_next + 1) % RING_N;
    wr(E1000_TDT, tx_next);
    for (int k = 0; k < 1000000 && !(d->status & 0x01); k++) ;
    tx_frames++;
    tx_bytes += (uint32_t)(14 + len);
    return 0;
}

/* --------------------------------------------------------------- ARP/IP */
static uint8_t gw_mac[6];
static int gw_valid;

static void ip4(uint32_t *v, int a, int b, int c, int d)
{
    *v = ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)c << 8) | d;
}

static uint32_t arp_want;
static uint8_t arp_mac[6];
static int arp_done;

/* ARP cache: avoids a blocking ARP round-trip for every packet to a local
   peer.  Entries expire after five minutes; replies and requests both teach
   the table, and requests addressed to our IPv4 are answered. */
#define ARP_CACHE_N 16
#define ARP_TTL_MS  300000u
typedef struct {
    uint32_t ip;
    uint8_t  mac[6];
    uint32_t ts;
    uint8_t  used;
} arp_ent_t;
static arp_ent_t arp_cache[ARP_CACHE_N];
static uint32_t arp_hits_cnt, arp_misses_cnt, arp_learned_cnt;

static void arp_cache_flush_internal(void)
{
    for (int i = 0; i < ARP_CACHE_N; i++) {
        arp_cache[i].used = 0;
        arp_cache[i].ip = 0;
        arp_cache[i].ts = 0;
    }
}

static int arp_cache_lookup(uint32_t ip, uint8_t *out)
{
    uint32_t now = timer_uptime_ms();
    for (int i = 0; i < ARP_CACHE_N; i++) {
        arp_ent_t *e = &arp_cache[i];
        if (!e->used || e->ip != ip) continue;
        if (now - e->ts > ARP_TTL_MS) { e->used = 0; continue; }
        for (int k = 0; k < 6; k++) out[k] = e->mac[k];
        e->ts = now;
        arp_hits_cnt++;
        return 0;
    }
    return -1;
}

static void arp_cache_store(uint32_t ip, const uint8_t *m)
{
    if (!ip || ip == 0xFFFFFFFFu) return;
    uint32_t now = timer_uptime_ms();
    int slot = -1, oldest = 0;
    uint32_t oldest_ts = 0xFFFFFFFFu;
    for (int i = 0; i < ARP_CACHE_N; i++) {
        arp_ent_t *e = &arp_cache[i];
        if (e->used && e->ip == ip) { slot = i; break; }
        if (!e->used && slot < 0) slot = i;
        if (e->used && e->ts < oldest_ts) { oldest_ts = e->ts; oldest = i; }
    }
    if (slot < 0) slot = oldest;
    arp_ent_t *e = &arp_cache[slot];
    if (!e->used || e->ip != ip) arp_learned_cnt++;
    e->ip = ip; e->ts = now; e->used = 1;
    for (int k = 0; k < 6; k++) e->mac[k] = m[k];
}

void net_arp_flush(void)
{
    arp_cache_flush_internal();
}

int net_arp_set(uint32_t ip, const uint8_t mac_in[6])
{
    if (!ip || ip == 0xFFFFFFFFu || !mac_in) return -1;
    arp_cache_store(ip, mac_in);
    return 0;
}

int net_arp_list(net_arp_entry_t *out, int max)
{
    uint32_t now = timer_uptime_ms();
    int n = 0;
    for (int i = 0; i < ARP_CACHE_N && n < max; i++) {
        arp_ent_t *e = &arp_cache[i];
        if (!e->used || now - e->ts > ARP_TTL_MS) continue;
        out[n].ip = e->ip;
        for (int k = 0; k < 6; k++) out[n].mac[k] = e->mac[k];
        out[n].age_s = (now - e->ts) / 1000u;
        n++;
    }
    return n;
}

static void arp_tx(const uint8_t *dst_eth, const uint8_t *tha, uint32_t target, int reply)
{
    uint8_t p[28];
    p[0] = 0; p[1] = 1; p[2] = 8; p[3] = 0; p[4] = 6; p[5] = 4;
    p[6] = 0; p[7] = reply ? 2 : 1;
    for (int i = 0; i < 6; i++) p[8 + i] = mac[i];
    p[14] = (uint8_t)(my_ip >> 24); p[15] = (uint8_t)(my_ip >> 16);
    p[16] = (uint8_t)(my_ip >> 8);  p[17] = (uint8_t)my_ip;
    for (int i = 0; i < 6; i++) p[18 + i] = tha ? tha[i] : 0;
    p[24] = (uint8_t)(target >> 24); p[25] = (uint8_t)(target >> 16);
    p[26] = (uint8_t)(target >> 8);  p[27] = (uint8_t)target;
    eth_send(dst_eth, 0x0806, p, 28);
}

static void arp_send(uint32_t target, int reply)
{
    static const uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    arp_tx(reply ? arp_mac : bcast, reply ? arp_mac : 0, target, reply);
}

static int arp_resolve(uint32_t ip, uint8_t *out);
static int ensure_gateway(void);
static int parse_ip_literal(const char *s, uint32_t *out);
static int dns_lookup(const char *host, uint32_t *out);
static int ip_send_ex(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *payload, int len,
                      const uint8_t *dmac_fixed)
{
    if (len > 1500) return -1;
    {
        uint16_t fport = 0;
        if ((proto == 6 || proto == 17) && len >= 4)
            fport = (uint16_t)(((uint16_t)payload[2] << 8) | payload[3]);
        if (!fw_allow(FW_DIR_OUT, proto, fport)) return -1;
    }
    uint8_t pkt[20 + 1500];
    pkt[0] = 0x45; pkt[1] = 0; pkt[2] = (uint8_t)((20 + len) >> 8); pkt[3] = (uint8_t)(20 + len);
    pkt[4] = 0x12; pkt[5] = 0x34; pkt[6] = 0x40; pkt[7] = 0; pkt[8] = 64; pkt[9] = proto;
    pkt[10] = pkt[11] = 0;
    pkt[12] = (uint8_t)(src >> 24); pkt[13] = (uint8_t)(src >> 16); pkt[14] = (uint8_t)(src >> 8); pkt[15] = (uint8_t)src;
    pkt[16] = (uint8_t)(dst >> 24); pkt[17] = (uint8_t)(dst >> 16); pkt[18] = (uint8_t)(dst >> 8); pkt[19] = (uint8_t)dst;
    uint16_t c = csum16(pkt, 20, 0);
    pkt[10] = (uint8_t)(c >> 8); pkt[11] = (uint8_t)c;
    for (int i = 0; i < len; i++) pkt[20 + i] = payload[i];
    uint8_t dmac[6];
    if (dmac_fixed) {
        for (int i = 0; i < 6; i++) dmac[i] = dmac_fixed[i];
    } else if (dst == 0xFFFFFFFFu) {
        for (int i = 0; i < 6; i++) dmac[i] = 0xFF;
    } else if ((dst & netmask_ip) == (my_ip & netmask_ip)) {
        int ok = 0;
        /* slirp virtual hosts (DNS) do not answer ARP: use the gateway MAC */
        if (gw_valid && (dst == gw_ip || (dst == 0x0A000203u && dns_ip == dst))) {
            for (int i = 0; i < 6; i++) dmac[i] = gw_mac[i];
            ok = 1;
        } else if (arp_resolve(dst, dmac) == 0) {
            ok = 1;
        }
        if (!ok && gw_valid) for (int i = 0; i < 6; i++) dmac[i] = gw_mac[i];
        if (!ok && !gw_valid) return -1;
    } else {
        if (!gw_valid && ensure_gateway() < 0) return -1;
        for (int i = 0; i < 6; i++) dmac[i] = gw_mac[i];
    }
    return eth_send(dmac, 0x0800, pkt, 20 + len);
}

static void ip_send(uint32_t dst, uint8_t proto, const uint8_t *payload, int len)
{
    (void)ip_send_ex(my_ip, dst, proto, payload, len, 0);
}

static int arp_resolve(uint32_t ip, uint8_t *out)
{
    if (ip == my_ip) { for (int i = 0; i < 6; i++) out[i] = mac[i]; return 0; }
    if (gw_valid && ip == gw_ip) { for (int i = 0; i < 6; i++) out[i] = gw_mac[i]; return 0; }
    if (arp_cache_lookup(ip, out) == 0) return 0;
    arp_misses_cnt++;
    arp_want = ip; arp_done = 0;
    arp_send(ip, 0);
    uint32_t t0 = timer_uptime_ms();
    while (!arp_done && timer_uptime_ms() - t0 < 800) {
        net_poll();
    }
    if (!arp_done) { klog("net: arp timeout for %x", (unsigned)ip); return -1; }
    arp_cache_store(ip, arp_mac);
    klog("net: arp %x -> %02x:%02x:%02x:%02x:%02x:%02x", (unsigned)ip,
         arp_mac[0], arp_mac[1], arp_mac[2], arp_mac[3], arp_mac[4], arp_mac[5]);
    for (int i = 0; i < 6; i++) out[i] = arp_mac[i];
    return 0;
}

static int ensure_gateway(void)
{
    if (gw_valid) return 0;
    if (arp_resolve(gw_ip, gw_mac) < 0) return -1;
    gw_valid = 1;
    return 0;
}

/* ---------------------------------------------------------------- TCP */
#define LOCAL_PORT 49152
static uint32_t tcp_seq, tcp_ack, tcp_peer_ip;
static uint16_t tcp_peer_port, tcp_local_port;
static uint16_t tcp_local_next = 49152;
static int tcp_connected, tcp_fin;

/* r5 reliability layer: state machine, retransmit queue and counters. */
enum { TCP_CLOSED = 0, TCP_SYN_SENT, TCP_ESTAB, TCP_FIN_WAIT, TCP_RESET };
static int tcp_state, tcp_dead;
static uint32_t tcp_isn, tcp_snd_una;
static uint16_t tcp_peer_win = 8192, tcp_peer_mss = 1200;
static uint32_t tcp_rto_ms = 300, tcp_probe_ms;
static int tcp_dup_acks, tcp_drop_next;
static uint32_t tcp_st_retrans, tcp_st_synretry, tcp_st_fastretx, tcp_st_timeouts,
                tcp_st_dupack, tcp_st_rst_rx, tcp_st_rst_tx, tcp_st_dropped,
                tcp_st_sent, tcp_st_acked, tcp_st_recv, tcp_st_open_ok, tcp_st_open_fail;

#define TXQ_N   12
#define TXQ_SEG 1200
typedef struct {
    uint32_t seq, tx_ms;
    uint16_t len, retries;
    uint8_t  data[TXQ_SEG];
} txseg_t;
typedef struct { txseg_t seg[TXQ_N]; int head, count; } txq_t;
static txq_t tcp_txq;

static int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static int seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }

static void txq_reset(txq_t *q) { q->head = 0; q->count = 0; }
static txseg_t *txq_oldest(txq_t *q) { return q->count ? &q->seg[q->head] : 0; }
static int txq_push(txq_t *q, uint32_t seq, const uint8_t *data, int len, uint32_t now)
{
    if (q->count >= TXQ_N || len <= 0 || len > TXQ_SEG) return 0;
    txseg_t *s = &q->seg[(q->head + q->count) % TXQ_N];
    s->seq = seq; s->len = (uint16_t)len; s->retries = 0; s->tx_ms = now;
    for (int i = 0; i < len; i++) s->data[i] = data[i];
    q->count++;
    return 1;
}
static int txq_inflight(const txq_t *q)
{
    int n = 0;
    for (int i = 0; i < q->count; i++) n += q->seg[(q->head + i) % TXQ_N].len;
    return n;
}
/* Release fully acknowledged segments; returns newly acknowledged bytes.
   A partial ACK keeps the segment: the retransmit sends it whole again. */
static uint32_t txq_ack(txq_t *q, uint32_t ack)
{
    uint32_t got = 0;
    while (q->count) {
        txseg_t *s = &q->seg[q->head];
        if (!seq_le(s->seq + s->len, ack)) break;
        got += s->len;
        q->head = (q->head + 1) % TXQ_N;
        q->count--;
    }
    return got;
}

static char *http_out;
static int   http_cap, http_len;

/* TLS stream mode: received TCP payload is appended to a ring buffer
   instead of the one-shot HTTP buffer.  BearSSL's simplified I/O
   wrapper consumes it through net_tcp_read(). */
#define TLS_RX_MAX 32768
static unsigned char tls_rx[TLS_RX_MAX];
static int tls_rx_head, tls_rx_tail;
static int tls_mode;
static int tls_first;

static void tcp_send_raw(uint32_t seq, uint32_t ackv, uint8_t flags,
                         const uint8_t *data, int len)
{
    uint8_t p[20 + TXQ_SEG];
    p[0] = (uint8_t)(tcp_local_port >> 8); p[1] = (uint8_t)tcp_local_port;
    p[2] = (uint8_t)(tcp_peer_port >> 8);  p[3] = (uint8_t)tcp_peer_port;
    p[4] = (uint8_t)(seq >> 24); p[5] = (uint8_t)(seq >> 16); p[6] = (uint8_t)(seq >> 8); p[7] = (uint8_t)seq;
    p[8] = (uint8_t)(ackv >> 24); p[9] = (uint8_t)(ackv >> 16); p[10] = (uint8_t)(ackv >> 8); p[11] = (uint8_t)ackv;
    p[12] = 0x50; p[13] = flags; p[14] = 0x20; p[15] = 0x00;
    p[16] = p[17] = 0; p[18] = p[19] = 0;
    for (int i = 0; i < len; i++) p[20 + i] = data[i];
    uint32_t sum = ((my_ip >> 16) & 0xFFFF) + (my_ip & 0xFFFF)
                  + ((tcp_peer_ip >> 16) & 0xFFFF) + (tcp_peer_ip & 0xFFFF)
                  + 6 + (20 + len);
    uint16_t c = csum16(p, 20 + len, sum);
    p[16] = (uint8_t)(c >> 8); p[17] = (uint8_t)c;
    ip_send(tcp_peer_ip, 6, p, 20 + len);
}

static int tcp_send(uint8_t flags, const uint8_t *data, int len)
{
    if (len > TXQ_SEG) len = TXQ_SEG;
    if (len > 0) {
        uint32_t t0 = timer_uptime_ms();
        while (tcp_txq.count >= TXQ_N) {
            if (tcp_dead || timer_uptime_ms() - t0 > 5000u) return -1;
            net_poll();
        }
        if (!txq_push(&tcp_txq, tcp_seq, data, len, timer_uptime_ms())) return -1;
        tcp_st_sent += (uint32_t)len;
        if (tcp_drop_next > 0) {          /* debug loss injection: queued, not sent */
            tcp_drop_next--; tcp_st_dropped++;
            klog("tcp: inject drop seq=%x len=%d", (unsigned)tcp_seq, len);
            tcp_seq += (uint32_t)len;
            return 0;
        }
    }
    tcp_send_raw(tcp_seq, tcp_ack, flags, data, len);
    if (flags & 0x02) tcp_seq++;
    if (flags & 0x01) tcp_seq++;
    if (len) tcp_seq += (uint32_t)len;
    return 0;
}

/* Answer stray segments (closed port / old connection) with a RST so the
   peer tears down quickly instead of retransmitting into the void. */
static void tcp_rst_reply(const uint8_t *iph, const uint8_t *p, int len)
{
    uint32_t peer = ((uint32_t)iph[12] << 24) | ((uint32_t)iph[13] << 16) | ((uint32_t)iph[14] << 8) | iph[15];
    uint32_t us   = ((uint32_t)iph[16] << 24) | ((uint32_t)iph[17] << 16) | ((uint32_t)iph[18] << 8) | iph[19];
    if (us != my_ip || !peer || !nic_ok) return;      /* never RST broadcasts */
    int hl = (p[12] >> 4) * 4;
    int payload = len - hl; if (payload < 0) payload = 0;
    uint32_t seq = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7];
    uint32_t ack = ((uint32_t)p[8] << 24) | ((uint32_t)p[9] << 16) | ((uint32_t)p[10] << 8) | p[11];
    uint8_t flags = p[13];
    uint8_t r[20];
    r[0] = p[2]; r[1] = p[3];            /* our port = their destination port */
    r[2] = p[0]; r[3] = p[1];            /* their port = their source port    */
    uint32_t rseq, rack; uint8_t rflags;
    if (flags & 0x10) { rseq = ack; rack = 0; rflags = 0x04; }
    else {
        rseq = 0;
        rack = seq + (uint32_t)payload + ((flags & 0x02) ? 1u : 0u) + ((flags & 0x01) ? 1u : 0u);
        rflags = 0x14;
    }
    r[4] = (uint8_t)(rseq >> 24); r[5] = (uint8_t)(rseq >> 16); r[6] = (uint8_t)(rseq >> 8); r[7] = (uint8_t)rseq;
    r[8] = (uint8_t)(rack >> 24); r[9] = (uint8_t)(rack >> 16); r[10] = (uint8_t)(rack >> 8); r[11] = (uint8_t)rack;
    r[12] = 0x50; r[13] = rflags; r[14] = 0; r[15] = 0;
    r[16] = r[17] = 0; r[18] = r[19] = 0;
    uint32_t sum = ((my_ip >> 16) & 0xFFFF) + (my_ip & 0xFFFF)
                  + ((peer >> 16) & 0xFFFF) + (peer & 0xFFFF) + 6 + 20;
    uint16_t c = csum16(r, 20, sum);
    r[16] = (uint8_t)(c >> 8); r[17] = (uint8_t)c;
    ip_send(peer, 6, r, 20);
    tcp_st_rst_tx++;
}

/* Retransmit timer, pumped from net_poll(): RTO backoff on the oldest
   unacked segment, zero-window probes while the peer advertises 0. */
static void tcp_retrans_tick(void)
{
    static int busy;
    if (busy || !tcp_connected || tcp_dead) return;
    busy = 1;
    uint32_t now = timer_uptime_ms();
    txseg_t *s = txq_oldest(&tcp_txq);
    if (s && tcp_peer_win == 0) {
        if (now - tcp_probe_ms >= tcp_rto_ms) {
            tcp_probe_ms = now;
            tcp_send_raw(tcp_snd_una - 1u, tcp_ack, 0x10, 0, 0);
        }
    } else if (s && now - s->tx_ms >= tcp_rto_ms) {
        if (s->retries >= 6) {
            tcp_st_timeouts++;
            tcp_dead = 1; tcp_connected = 0; tcp_state = TCP_RESET;
            txq_reset(&tcp_txq);
            klog("tcp: retransmit budget exhausted, connection reset");
        } else {
            s->retries++; s->tx_ms = now;
            tcp_st_retrans++;
            klog("tcp: retransmit seq=%x len=%u try=%u rto=%u",
                 (unsigned)s->seq, (unsigned)s->len, (unsigned)s->retries, (unsigned)tcp_rto_ms);
            tcp_send_raw(s->seq, tcp_ack, 0x18, s->data, s->len);
            tcp_rto_ms *= 2; if (tcp_rto_ms > 2400u) tcp_rto_ms = 2400u;
        }
    }
    busy = 0;
}

/* Cumulative ACK processing + duplicate-ACK fast retransmit. */
static void tcp_apply_ack(uint32_t ack, int payload, uint8_t flags, int hl)
{
    if (seq_lt(tcp_snd_una, ack) && seq_le(ack, tcp_seq)) {
        uint32_t got = txq_ack(&tcp_txq, ack);
        tcp_snd_una = ack;
        tcp_st_acked += got;
        tcp_rto_ms = 300; tcp_dup_acks = 0;
        txseg_t *s = txq_oldest(&tcp_txq);
        if (s) s->tx_ms = timer_uptime_ms();
    } else if (ack == tcp_snd_una && payload == 0 && hl == 20 &&
               !(flags & 0x07) && tcp_txq.count) {
        tcp_st_dupack++;
        if (++tcp_dup_acks == 3) {
            txseg_t *s = txq_oldest(&tcp_txq);
            if (s && tcp_peer_win) {
                tcp_st_fastretx++;
                s->tx_ms = timer_uptime_ms();
                klog("tcp: fast retransmit seq=%x", (unsigned)s->seq);
                tcp_send_raw(s->seq, tcp_ack, 0x18, s->data, s->len);
            }
        }
    }
}

static int tcp_connect(uint32_t ip, uint16_t port)
{
    ensure_gateway();
    if (!gw_valid) return -1;
    tcp_peer_ip = ip; tcp_peer_port = port;
    tcp_local_port = tcp_local_next++;
    if (tcp_local_next > 60999) tcp_local_next = 49152;
    tcp_isn = 0x12345678u + timer_uptime_ms() * 2654435761u;
    tcp_seq = tcp_isn; tcp_ack = 0;
    tcp_connected = 0; tcp_fin = 0; tcp_dead = 0;
    tcp_state = TCP_SYN_SENT;
    tcp_snd_una = tcp_isn;
    tcp_peer_win = 8192; tcp_peer_mss = 1200;
    tcp_rto_ms = 300; tcp_dup_acks = 0; tcp_probe_ms = 0;
    txq_reset(&tcp_txq);
    tcp_send(0x02, 0, 0);
    uint32_t t0 = timer_uptime_ms(), last = t0;
    while (!tcp_connected && !tcp_dead && timer_uptime_ms() - t0 < 3000) {
        net_poll();
        uint32_t now = timer_uptime_ms();
        if (!tcp_connected && !tcp_dead && now - last >= 600u) {
            last = now;
            tcp_st_synretry++;
            klog("tcp: SYN retry %u", (unsigned)tcp_st_synretry);
            tcp_seq = tcp_isn;              /* SYN retransmits reuse the ISN */
            tcp_send(0x02, 0, 0);
        }
    }
    if (tcp_dead) { tcp_st_open_fail++; return -3; }
    if (!tcp_connected) { tcp_state = TCP_CLOSED; tcp_st_open_fail++; return -2; }
    tcp_st_open_ok++;
    return 0;
}

/* ------------------------------------------------------------ TCP stream */
int net_tcp_open(const char *host, int port)
{
    uint32_t ip = 0;
    if (!host || !host[0]) return -1;
    if (parse_ip_literal(host, &ip) != 0)
        if (net_resolve(host, &ip) != 0) return -1;
    tls_mode = 1;
    tls_first = 1;
    tls_rx_head = tls_rx_tail = 0;
    if (tcp_connect(ip, (uint16_t)port) < 0) { tls_mode = 0; return -1; }
    return 0;
}

int net_tcp_write(const void *data, int len)
{
    if (!tcp_connected || tcp_dead || len <= 0) return -1;
    const unsigned char *p = (const unsigned char *)data;
    int done = 0;
    uint32_t t0 = timer_uptime_ms();
    while (done < len) {
        if (tcp_dead || timer_uptime_ms() - t0 > 12000u) return -1;
        int inflight = txq_inflight(&tcp_txq);
        int win = (int)tcp_peer_win;
        if (tcp_txq.count >= TXQ_N || inflight >= win) { net_poll(); continue; }
        int chunk = len - done;
        if (chunk > TXQ_SEG) chunk = TXQ_SEG;
        if (chunk > (int)tcp_peer_mss) chunk = (int)tcp_peer_mss;
        if (chunk > win - inflight) chunk = win - inflight;
        if (tcp_send(0x18, p + done, chunk) < 0) return -1;
        done += chunk;
    }
    while (tcp_txq.count) {                 /* reliable write: wait for the ACKs */
        if (tcp_dead || timer_uptime_ms() - t0 > 15000u) return -1;
        net_poll();
    }
    return len;
}

int net_tcp_read(void *data, int max, int timeout_ms)
{
    if (!data || max <= 0) return 0;
    if (tcp_dead) return -1;
    uint32_t t0 = timer_uptime_ms();
    while (timer_uptime_ms() - t0 < (uint32_t)timeout_ms) {
        if (tls_first) {
            while (tls_rx_tail != tls_rx_head && tls_rx[tls_rx_tail] == 0)
                tls_rx_tail = (tls_rx_tail + 1) % TLS_RX_MAX;
            if (tls_rx_tail != tls_rx_head) tls_first = 0;
        }
        if (tls_rx_tail != tls_rx_head) {
            int n = 0;
            unsigned char *d = (unsigned char *)data;
            while (n < max && tls_rx_tail != tls_rx_head) {
                d[n++] = tls_rx[tls_rx_tail];
                tls_rx_tail = (tls_rx_tail + 1) % TLS_RX_MAX;
            }
            return n;
        }
        if (tcp_fin || tcp_dead) return -1;
        net_poll();
    }
    return -1;
}

void net_tcp_close(void)
{
    if (tcp_connected && !tcp_dead) {
        uint32_t fin_seq = tcp_seq;
        tcp_send(0x11, 0, 0);
        tcp_state = TCP_FIN_WAIT;
        uint32_t t0 = timer_uptime_ms();
        int resent = 0;
        while (!tcp_dead && timer_uptime_ms() - t0 < 600u) {
            net_poll();
            if (seq_le(fin_seq + 1u, tcp_snd_una)) break;   /* FIN acknowledged */
            if (!resent && timer_uptime_ms() - t0 >= 300u) {
                resent = 1;
                tcp_seq = fin_seq;
                tcp_send(0x11, 0, 0);
            }
        }
    }
    tcp_connected = 0;
    if (!tcp_dead) tcp_state = TCP_CLOSED;
    tls_mode = 0;
}

void net_tcp_info(net_tcp_info_t *t)
{
    if (!t) return;
    t->state = (uint32_t)tcp_state;
    t->local_ip = my_ip; t->peer_ip = tcp_peer_ip;
    t->local_port = tcp_local_port; t->peer_port = tcp_peer_port;
    t->snd_una = tcp_snd_una; t->snd_nxt = tcp_seq; t->rcv_nxt = tcp_ack;
    t->peer_win = tcp_peer_win; t->peer_mss = tcp_peer_mss; t->rto_ms = tcp_rto_ms;
    t->inflight = (uint32_t)txq_inflight(&tcp_txq); t->queued = (uint32_t)tcp_txq.count;
    t->retrans = tcp_st_retrans; t->syn_retries = tcp_st_synretry;
    t->fast_retrans = tcp_st_fastretx; t->timeouts = tcp_st_timeouts;
    t->dup_acks = tcp_st_dupack; t->rst_rx = tcp_st_rst_rx; t->rst_tx = tcp_st_rst_tx;
    t->dropped = tcp_st_dropped;
    t->bytes_sent = tcp_st_sent; t->bytes_acked = tcp_st_acked; t->bytes_recv = tcp_st_recv;
    t->open_ok = tcp_st_open_ok; t->open_fail = tcp_st_open_fail;
}

void net_tcp_drop_arm(int n)
{
    if (n < 0) n = 0;
    if (n > 8) n = 8;
    tcp_drop_next = n;
}

/* Pure-logic self test for the reliability layer: wraparound sequence
   comparison, retransmit-queue ACK advance, partial ACKs and ring reuse.
   Runs on a scratch queue so a live connection is never disturbed. */
int net_tcp_selftest(void)
{
    static txq_t q;                 /* static: 14 KiB would overflow an 8 KiB task stack */
    if (!seq_lt(0xFFFFFFF0u, 0x10u) || seq_lt(0x10u, 0xFFFFFFF0u)) return 0;
    if (!seq_le(7u, 7u) || seq_le(8u, 7u)) return 0;
    txq_reset(&q);
    uint8_t d[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    if (!txq_push(&q, 100, d, 8, 0)) return 0;
    if (!txq_push(&q, 108, d, 8, 0)) return 0;
    if (!txq_push(&q, 116, d, 4, 0)) return 0;
    if (txq_inflight(&q) != 20) return 0;
    if (txq_ack(&q, 100) != 0 || q.count != 3) return 0;
    if (txq_ack(&q, 108) != 8 || txq_inflight(&q) != 12) return 0;
    if (txq_ack(&q, 118) != 8 || txq_inflight(&q) != 4) return 0;
    txseg_t *s = txq_oldest(&q);
    if (!s || s->seq != 116 || s->len != 4) return 0;
    if (txq_ack(&q, 120) != 4 || q.count != 0) return 0;
    for (int i = 0; i < 40; i++) {
        if (!txq_push(&q, (uint32_t)(200 + i * 8), d, 8, 0)) return 0;
        if (txq_ack(&q, (uint32_t)(208 + i * 8)) != 8) return 0;
    }
    if (q.count != 0) return 0;
    if (txq_push(&q, 300, d, TXQ_SEG + 1, 0)) return 0;
    return 1;
}

/* ---------------------------------------------------------------- DNS */
static uint16_t dns_id = 0x4321;
static uint32_t dns_result;
static uint32_t dns_result_ttl;
static int dns_done;

/* Positive DNS cache (TTL from the answer, clamped to 30..3600 s). */
#define DNS_CACHE_N 16
static char dns_cache_host[DNS_CACHE_N][64];
static uint32_t dns_cache_ip[DNS_CACHE_N];
static uint32_t dns_cache_exp[DNS_CACHE_N];
static uint32_t dns_cache_hits_cnt, dns_query_cnt, hosts_hits_cnt;

static int host_ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
    }
    return *a == 0 && *b == 0;
}

static void dns_cache_flush(void)
{
    for (int i = 0; i < DNS_CACHE_N; i++) {
        dns_cache_host[i][0] = 0;
        dns_cache_ip[i] = 0;
        dns_cache_exp[i] = 0;
    }
}

static int dns_cache_get(const char *host, uint32_t *out)
{
    uint32_t now = timer_uptime_ms();
    for (int i = 0; i < DNS_CACHE_N; i++) {
        if (!dns_cache_host[i][0] || !host_ci_eq(host, dns_cache_host[i])) continue;
        if ((int32_t)(dns_cache_exp[i] - now) <= 0) { dns_cache_host[i][0] = 0; continue; }
        *out = dns_cache_ip[i];
        dns_cache_hits_cnt++;
        return 0;
    }
    return -1;
}

static void dns_cache_put(const char *host, uint32_t ip)
{
    if (!host || !host[0] || !ip) return;
    uint32_t ttl = dns_result_ttl;
    if (ttl < 30u) ttl = 30u;
    if (ttl > 3600u) ttl = 3600u;
    uint32_t now = timer_uptime_ms();
    int slot = -1, oldest = 0;
    uint32_t oldest_exp = 0xFFFFFFFFu;
    for (int i = 0; i < DNS_CACHE_N; i++) {
        if (dns_cache_host[i][0] && host_ci_eq(host, dns_cache_host[i])) { slot = i; break; }
        if (!dns_cache_host[i][0] && slot < 0) slot = i;
        if (dns_cache_host[i][0] && dns_cache_exp[i] < oldest_exp) {
            oldest_exp = dns_cache_exp[i]; oldest = i;
        }
    }
    if (slot < 0) slot = oldest;
    int n = 0;
    while (host[n] && n < 63) { dns_cache_host[slot][n] = host[n]; n++; }
    dns_cache_host[slot][n] = 0;
    dns_cache_ip[slot] = ip;
    dns_cache_exp[slot] = now + ttl * 1000u;
}

static int dns_cache_entries(void)
{
    uint32_t now = timer_uptime_ms();
    int n = 0;
    for (int i = 0; i < DNS_CACHE_N; i++)
        if (dns_cache_host[i][0] && (int32_t)(dns_cache_exp[i] - now) > 0) n++;
    return n;
}

static void dns_parse(const uint8_t *p, int len);

static int dns_make_query(const char *host, uint8_t *q, int *qlen)
{
    dns_id++;
    for (int i = 0; i < 12; i++) q[i] = 0;
    q[0] = (uint8_t)(dns_id >> 8); q[1] = (uint8_t)dns_id;
    q[2] = 0x01; q[3] = 0x00; q[4] = 0; q[5] = 1;
    int p = 12, hi = 0;
    while (host[hi]) {
        int len = 0;
        while (host[hi + len] && host[hi + len] != '.') len++;
        if (len < 1 || len > 63 || p + len + 5 >= 144) return -1;
        q[p++] = (uint8_t)len;
        for (int k = 0; k < len; k++) q[p++] = (uint8_t)host[hi + k];
        hi += len;
        if (host[hi] == '.') hi++;
    }
    q[p++] = 0;              /* QNAME terminator */
    q[p++] = 0; q[p++] = 1;  /* QTYPE  A */
    q[p++] = 0; q[p++] = 1;  /* QCLASS IN */
    *qlen = p;
    klog("dns q len=%d: %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x", p, q[0],q[1],q[2],q[3],q[4],q[5],q[6],q[7],q[8],q[9],q[10],q[11],q[12],q[13],q[14],q[15],q[16],q[17],q[18],q[19],q[20],q[21],q[22],q[23],q[24],q[25],q[26],q[27],q[28]);
    return 0;
}

static int dns_tcp_lookup(const char *host, uint32_t srv, uint32_t *out)
{
    uint8_t q[144], wire[146], resp[2048];
    int p;
    if (dns_make_query(host, q, &p) != 0) return -1;
    wire[0] = (uint8_t)(p >> 8); wire[1] = (uint8_t)p;
    for (int i = 0; i < p; i++) wire[2 + i] = q[i];

    tls_mode = 0;
    if (tcp_connect(srv, 53) < 0) return -1;
    http_out = (char *)resp; http_cap = sizeof(resp); http_len = 0; tcp_fin = 0;
    tcp_send(0x18, wire, 2 + p);
    uint32_t t0 = timer_uptime_ms();
    int rlen = -1;
    while (timer_uptime_ms() - t0 < 6000) {
        if (http_len >= 2) {
            rlen = ((int)(unsigned char)resp[0] << 8) | (unsigned char)resp[1];
            if (rlen > 0 && http_len >= 2 + rlen) break;
        }
        net_poll();
        if (tcp_fin) break;
    }
    if (rlen < 0 || http_len < 2 + rlen) { tcp_send(0x11, 0, 0); tls_mode = 0; return -3; }
    dns_done = 0; dns_result = 0;
    dns_parse((const uint8_t *)resp + 2, rlen);
    tcp_send(0x11, 0, 0);
    tls_mode = 0;
    if (!dns_done) return -3;
    *out = dns_result;
    return 0;
}

static int dns_lookup(const char *host, uint32_t *out)
{
    uint8_t q[144];
    int p;
    if (dns_cache_get(host, out) == 0) return 0;
    dns_result_ttl = 60;
    if (dns_make_query(host, q, &p) != 0) return -1;
    dns_query_cnt++;

    uint8_t udp[8 + 144];
    udp[0] = 0x9C; udp[1] = 0x40;         /* source 40000 */
    udp[2] = 0; udp[3] = 53;
    udp[4] = (uint8_t)((8 + p) >> 8); udp[5] = (uint8_t)(8 + p);
    udp[6] = udp[7] = 0;
    for (int i = 0; i < p; i++) udp[8 + i] = q[i];

    ensure_gateway();
    if (!gw_valid) return -1;
    uint32_t servers[2] = { dns_ip, 0xDF050505u /* 223.5.5.5 */ };
    for (int si = 0; si < 2; si++) {
        dns_done = 0; dns_result = 0;
        klog("dns: udp query %s id=%x srv=%x", host, (unsigned)dns_id, (unsigned)servers[si]);
        udp[6] = udp[7] = 0;
        {
            uint32_t sum = ((my_ip >> 16) & 0xFFFF) + (my_ip & 0xFFFF)
                          + ((servers[si] >> 16) & 0xFFFF) + (servers[si] & 0xFFFF)
                          + 17 + (8 + p);
            uint16_t c = csum16(udp, 8 + p, sum);
            udp[6] = (uint8_t)(c >> 8); udp[7] = (uint8_t)c;
        }
        ip_send(servers[si], 17, udp, 8 + p);
        uint32_t t0 = timer_uptime_ms();
        while (!dns_done && timer_uptime_ms() - t0 < 2200) net_poll();
        if (dns_done) { *out = dns_result; dns_cache_put(host, *out); return 0; }
        klog("dns: udp timeout %s srv=%x", host, (unsigned)servers[si]);
    }

    klog("dns: tcp fallback %s", host);
    if (dns_tcp_lookup(host, 0xDF050505u, out) == 0) { dns_cache_put(host, *out); return 0; }
    if (dns_tcp_lookup(host, 0x72727272u, out) == 0) { dns_cache_put(host, *out); return 0; }
    ksnprintf(last_err, sizeof(last_err), "DNS timeout");
    return -3;
}

/* ------------------------------------------------------------ input path */
static void handle_arp(const uint8_t *p, int len)
{
    if (len < 28) return;
    if (p[4] != 6 || p[5] != 4) return;      /* Ethernet/IPv4 only */
    int op = ((int)p[6] << 8) | p[7];
    uint8_t smac[6];
    for (int i = 0; i < 6; i++) smac[i] = p[8 + i];
    uint32_t sip = ((uint32_t)p[14] << 24) | ((uint32_t)p[15] << 16) | ((uint32_t)p[16] << 8) | p[17];
    uint32_t tip = ((uint32_t)p[24] << 24) | ((uint32_t)p[25] << 16) | ((uint32_t)p[26] << 8) | p[27];
    /* Learn from both requests and replies; ignore zero/garbage senders. */
    arp_cache_store(sip, smac);
    if (sip == gw_ip) {
        for (int i = 0; i < 6; i++) gw_mac[i] = smac[i];
        gw_valid = 1;
    }
    if (op == 1) {                            /* request */
        if (tip == my_ip) arp_tx(smac, smac, sip, 1);  /* answer peer directly */
        return;
    }
    if (op != 2) return;                      /* reply */
    if (sip == arp_want) {
        for (int i = 0; i < 6; i++) arp_mac[i] = smac[i];
        arp_done = 1;
    }
}

static void dns_parse(const uint8_t *p, int len)
{
    if (len < 12) return;
    uint16_t id = ((uint16_t)p[0] << 8) | p[1];
    if (id != dns_id) return;
    int qd = ((int)p[4] << 8) | p[5];
    int an = ((int)p[6] << 8) | p[7];
    int i = 12;
    for (int q = 0; q < qd; q++) {
        while (i < len && p[i]) { if ((p[i] & 0xC0) == 0xC0) { i += 2; break; } i += p[i] + 1; }
        /* qname terminator (1) + qtype (2) + qclass (2) */
        i += 5;
    }
    for (int a = 0; a < an && i + 12 <= len; a++) {
        if ((p[i] & 0xC0) == 0xC0) i += 2;
        else { while (i < len && p[i]) i += p[i] + 1; i++; }
        if (i + 10 > len) return;
        int type = ((int)p[i] << 8) | p[i + 1];
        uint32_t ttl = ((uint32_t)p[i + 4] << 24) | ((uint32_t)p[i + 5] << 16) |
                       ((uint32_t)p[i + 6] << 8) | p[i + 7];
        int rdlen = ((int)p[i + 8] << 8) | p[i + 9];
        i += 10;
        if (type == 1 && rdlen == 4 && i + 4 <= len) {
            dns_result = ((uint32_t)p[i] << 24) | ((uint32_t)p[i + 1] << 16) | ((uint32_t)p[i + 2] << 8) | p[i + 3];
            dns_result_ttl = ttl;
            dns_done = 1;
            return;
        }
        i += rdlen;
    }
}

static uint16_t udp_checksum(uint32_t src, uint32_t dst, const uint8_t *u, int ulen)
{
    uint32_t sum = ((src >> 16) & 0xFFFFu) + (src & 0xFFFFu)
                 + ((dst >> 16) & 0xFFFFu) + (dst & 0xFFFFu)
                 + 17u + (uint32_t)ulen;
    return csum16(u, ulen, sum);
}

static int udp_send_ex(uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                       const uint8_t *data, int len, const uint8_t *dmac)
{
    if (len < 0 || len > 1472) return -1;
    uint8_t u[8 + 1500];
    u[0] = (uint8_t)(sport >> 8); u[1] = (uint8_t)sport;
    u[2] = (uint8_t)(dport >> 8); u[3] = (uint8_t)dport;
    u[4] = (uint8_t)((8 + len) >> 8); u[5] = (uint8_t)(8 + len);
    u[6] = u[7] = 0;
    for (int i = 0; i < len; i++) u[8 + i] = data[i];
    uint16_t c = udp_checksum(src, dst, u, 8 + len);
    if (!c) c = 0xFFFF;
    u[6] = (uint8_t)(c >> 8); u[7] = (uint8_t)c;
    return ip_send_ex(src, dst, 17, u, 8 + len, dmac);
}

/* ---------------------------------------------------------------- DHCP */
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

#define DHCP_F_BCAST   1u
#define DHCP_F_REQIP   2u
#define DHCP_F_SRVID   4u
#define DHCP_F_CIADDR  8u

static int dhcp_build_ex(uint8_t *b, int msgtype, uint32_t xid, uint32_t req_ip,
                         uint32_t server, uint32_t ciaddr, uint32_t flags)
{
    memset(b, 0, 300);
    b[0] = 1;                                      /* BOOTREQUEST */
    b[1] = 1;                                      /* Ethernet */
    b[2] = 6;                                      /* MAC length */
    put_be32(b + 4, xid);
    if (flags & DHCP_F_BCAST) { b[10] = 0x80; b[11] = 0x00; }
    if (flags & DHCP_F_CIADDR) put_be32(b + 12, ciaddr);
    for (int i = 0; i < 6; i++) b[28 + i] = mac[i];
    b[236] = 99; b[237] = 130; b[238] = 83; b[239] = 99;
    int p = 240;
    b[p++] = 53; b[p++] = 1; b[p++] = (uint8_t)msgtype;
    b[p++] = 61; b[p++] = 7; b[p++] = 1;
    for (int i = 0; i < 6; i++) b[p++] = mac[i];
    b[p++] = 55; b[p++] = 8;
    b[p++] = 1; b[p++] = 3; b[p++] = 6; b[p++] = 15;
    b[p++] = 51; b[p++] = 54; b[p++] = 58; b[p++] = 59;
    if (flags & DHCP_F_REQIP) {
        b[p++] = 50; b[p++] = 4; put_be32(b + p, req_ip); p += 4;
    }
    if ((flags & DHCP_F_SRVID) && server) {
        b[p++] = 54; b[p++] = 4; put_be32(b + p, server); p += 4;
    }
    b[p++] = 255;
    return 300;
}

static int dhcp_build(uint8_t *b, int msgtype, uint32_t xid, uint32_t req_ip, uint32_t server)
{
    uint32_t flags = DHCP_F_BCAST;
    if (msgtype == 3 || msgtype == 7) flags |= DHCP_F_REQIP | DHCP_F_SRVID;
    if (msgtype == 7) flags |= DHCP_F_CIADDR;
    return dhcp_build_ex(b, msgtype, xid, req_ip, server, msgtype == 7 ? req_ip : 0, flags);
}

/* Parse one BOOTREPLY.  Called from handle_udp() while a transaction is
   active; fills the offer_* or ack_* slots depending on message type. */
static void dhcp_parse(const uint8_t *d, int len)
{
    if (!dhcp_negotiating || len < 240) return;
    if (d[0] != 2 || d[1] != 1 || d[2] != 6) return;          /* BOOTREPLY */
    if (be32(d + 4) != dhcp_xid) return;
    for (int i = 0; i < 6; i++) if (d[28 + i] != mac[i]) return;
    if (d[236] != 99 || d[237] != 130 || d[238] != 83 || d[239] != 99) return;
    uint32_t yi = be32(d + 16), si = be32(d + 20);
    int mtype = 0;
    uint32_t mask = 0, gw = 0, dns = 0, srv = 0, lease = 0, t1 = 0, t2 = 0;
    int p = 240;
    while (p < len) {
        uint8_t code = d[p++];
        if (code == 0) continue;
        if (code == 255) break;
        if (p >= len) break;
        int ol = d[p++];
        if (p + ol > len) break;
        if (code == 53 && ol >= 1) mtype = d[p];
        else if (code == 54 && ol >= 4) srv = be32(d + p);
        else if (code == 1 && ol >= 4) mask = be32(d + p);
        else if (code == 3 && ol >= 4) gw = be32(d + p);
        else if (code == 6 && ol >= 4) dns = be32(d + p);
        else if (code == 51 && ol >= 4) lease = be32(d + p);
        else if (code == 58 && ol >= 4) t1 = be32(d + p);
        else if (code == 59 && ol >= 4) t2 = be32(d + p);
        p += ol;
    }
    if (!srv) srv = si;
    if (mtype == 2) {
        dhcp_rxmsg = 2;
        dhcp_offer_ip = yi; dhcp_offer_server = srv;
        dhcp_offer_mask = mask; dhcp_offer_gw = gw; dhcp_offer_dns = dns;
        dhcp_offer_lease = lease; dhcp_offer_t1 = t1; dhcp_offer_t2 = t2;
    } else if (mtype == 5) {
        dhcp_rxmsg = 5;
        dhcp_ack_ip = yi; dhcp_ack_server = srv;
        dhcp_ack_mask = mask; dhcp_ack_gw = gw; dhcp_ack_dns = dns;
        dhcp_ack_lease = lease; dhcp_ack_t1 = t1; dhcp_ack_t2 = t2;
    } else if (mtype == 6) {
        dhcp_rxmsg = 6;
    }
}

/* --------------------------------------------------- lease persistence */
typedef struct {
    uint32_t ip, mask, gw, dns, server, lease, t1, t2, expires;
    uint8_t mac[6];
} dhcp_disk_t;

static int dhcp_kv_num(const char *buf, const char *key, uint32_t *out)
{
    size_t kl = strlen(key);
    const char *p = buf;
    while (*p) {
        if (!strncmp(p, key, kl)) {
            p += kl;
            uint32_t v = 0;
            int n = 0;
            while (*p >= '0' && *p <= '9') {
                if (v > 429496729u) return -1;
                v = v * 10u + (uint32_t)(*p - '0');
                p++; n++;
            }
            if (n && (*p == '\n' || *p == '\r' || *p == 0)) { *out = v; return 0; }
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    return -1;
}

static int dhcp_parse_lease_buf(const char *buf, uint32_t len, dhcp_disk_t *d)
{
    if (!buf || !d || len < 8 || strncmp(buf, "OMDHCP1\n", 8) != 0) return -1;
    memset(d, 0, sizeof(*d));
    if (dhcp_kv_num(buf, "ip=", &d->ip) || dhcp_kv_num(buf, "mask=", &d->mask) ||
        dhcp_kv_num(buf, "gw=", &d->gw) || dhcp_kv_num(buf, "dns=", &d->dns) ||
        dhcp_kv_num(buf, "server=", &d->server) || dhcp_kv_num(buf, "lease=", &d->lease) ||
        dhcp_kv_num(buf, "t1=", &d->t1) || dhcp_kv_num(buf, "t2=", &d->t2) ||
        dhcp_kv_num(buf, "expires=", &d->expires))
        return -1;
    for (int i = 0; i < 6; i++) {
        char k[8] = "mac0=";
        k[3] = (char)('0' + i);
        uint32_t v = 0;
        if (dhcp_kv_num(buf, k, &v) || v > 255u) return -1;
        d->mac[i] = (uint8_t)v;
        if (d->mac[i] != mac[i]) return -2;
    }
    if (!d->ip || d->ip == 0xFFFFFFFFu || !d->lease || !d->expires) return -1;
    return 0;
}

static int dhcp_load_lease(dhcp_disk_t *d)
{
    const fs_info_t *fi = fs_info();
    if (!fi || !fi->mounted) return 0;
    char buf[512];
    uint32_t sz = 0;
    if (fs_readfile(DHCP_LEASE_PATH, buf, sizeof(buf) - 1, &sz) != 0 || !sz) return 0;
    buf[sz] = 0;
    int r = dhcp_parse_lease_buf(buf, sz, d);
    return r == 0 ? 1 : -1;
}

static void dhcp_unlink_lease(void)
{
    const fs_info_t *fi = fs_info();
    if (fi && fi->mounted) fs_unlink(DHCP_LEASE_PATH);
    dhcp_persist = 0;
}

static int dhcp_save_lease(void)
{
    const fs_info_t *fi = fs_info();
    if (!fi || !fi->mounted) { dhcp_persist = 0; return -1; }
    char b[384];
    uint32_t exp = timer_epoch() + dhcp_lease_s;
    ksnprintf(b, sizeof(b),
        "OMDHCP1\nip=%u\nmask=%u\ngw=%u\ndns=%u\nserver=%u\n"
        "lease=%u\nt1=%u\nt2=%u\nexpires=%u\n"
        "mac0=%u\nmac1=%u\nmac2=%u\nmac3=%u\nmac4=%u\nmac5=%u\n",
        (unsigned)my_ip, (unsigned)netmask_ip, (unsigned)gw_ip, (unsigned)dns_ip,
        (unsigned)dhcp_server, (unsigned)dhcp_lease_s, (unsigned)dhcp_t1_s,
        (unsigned)dhcp_t2_s, (unsigned)exp,
        (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
        (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
    int rc = fs_writefile(DHCP_LEASE_PATH, b, (uint32_t)strlen(b));
    dhcp_persist = (rc == 0);
    if (rc == 0) klog("net: dhcp lease saved expires=%u", (unsigned)exp);
    else klog("net: dhcp lease save failed rc=%d", rc);
    return rc;
}

static void dhcp_clear_fields(void)
{
    dhcp_server = 0;
    dhcp_lease_s = dhcp_t1_s = dhcp_t2_s = 0;
    dhcp_acquired_ms = 0;
}

static void dhcp_norm_times(uint32_t lease, uint32_t *t1, uint32_t *t2)
{
    if (!lease) lease = 3600u;
    if (!*t1 || *t1 >= lease) *t1 = lease > 1 ? lease / 2u : 1u;
    if (!*t2 || *t2 <= *t1 || *t2 >= lease) {
        uint32_t span = lease - *t1;
        *t2 = *t1 + span - span / 4u;
        if (*t2 <= *t1) *t2 = *t1;
        if (*t2 >= lease) *t2 = lease > 1 ? lease - 1u : 1u;
    }
}

static uint32_t dhcp_new_xid(void)
{
    dhcp_xid = dhcp_xid_ctr++ ^ (timer_uptime_ms() * 2654435761u);
    if (!dhcp_xid) dhcp_xid = 0x4F4D0001u;
    return dhcp_xid;
}

static int dhcp_apply_lease(uint32_t ip, uint32_t mask, uint32_t gw, uint32_t dns,
                            uint32_t srv, uint32_t lease, uint32_t t1, uint32_t t2,
                            int renew_mode, const char *tag)
{
    if (!ip || ip == 0xFFFFFFFFu) return -1;
    if (!mask) mask = renew_mode ? netmask_ip : 0xFFFFFF00u;
    if (!mask) mask = 0xFFFFFF00u;
    if (!gw) gw = gw_ip;
    if (!dns) dns = gw ? gw : dns_ip;
    if (!srv) srv = dhcp_server;
    if (!lease) lease = (renew_mode && dhcp_lease_s) ? dhcp_lease_s : 3600u;
    if (lease > 30u * 86400u) lease = 30u * 86400u;
    dhcp_norm_times(lease, &t1, &t2);
    my_ip = ip; netmask_ip = mask; gw_ip = gw; dns_ip = dns;
    dhcp_server = srv;
    dhcp_lease_s = lease;
    dhcp_t1_s = t1;
    dhcp_t2_s = t2;
    dhcp_acquired_ms = timer_uptime_ms();
    dhcp_state = 2;
    dhcp_auto = 1;
    dhcp_async = 0;
    dhcp_renew_stage = 0;
    dhcp_negotiating = 0;
    dhcp_rxmsg = 0;
    gw_valid = 0;
    dhcp_save_lease();
    klog("net: dhcp %s %u.%u.%u.%u mask %u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u lease %us t1 %us t2 %us srv %u.%u.%u.%u",
         tag,
         (my_ip >> 24) & 255u, (my_ip >> 16) & 255u, (my_ip >> 8) & 255u, my_ip & 255u,
         (mask >> 24) & 255u, (mask >> 16) & 255u, (mask >> 8) & 255u, mask & 255u,
         (gw_ip >> 24) & 255u, (gw_ip >> 16) & 255u, (gw_ip >> 8) & 255u, gw_ip & 255u,
         (dns_ip >> 24) & 255u, (dns_ip >> 16) & 255u, (dns_ip >> 8) & 255u, dns_ip & 255u,
         (unsigned)lease, (unsigned)t1, (unsigned)t2,
         (srv >> 24) & 255u, (srv >> 16) & 255u, (srv >> 8) & 255u, srv & 255u);
    return 0;
}

/* Run a full DHCP DISCOVER/OFFER/REQUEST/ACK transaction.  Existing
   configuration is left untouched until the ACK arrives. */
int net_dhcp(int timeout_ms)
{
    if (!nic_ok) return -1;
    if (timeout_ms <= 0) timeout_ms = 2500;
    static const uint8_t bcast_mac[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    uint8_t pkt[300];
    int prev_state = dhcp_state;
    dhcp_new_xid();
    dhcp_negotiating = 1; dhcp_state = 1;
    dhcp_async = 0; dhcp_renew_stage = 0;
    dhcp_rxmsg = 0;
    dhcp_offer_ip = dhcp_offer_server = dhcp_offer_mask = 0;
    dhcp_offer_gw = dhcp_offer_dns = dhcp_offer_lease = 0;
    dhcp_offer_t1 = dhcp_offer_t2 = 0;

    uint32_t t0 = timer_uptime_ms(), last = 0;
    int got_offer = 0;
    while (timer_uptime_ms() - t0 < (uint32_t)timeout_ms) {
        uint32_t now = timer_uptime_ms();
        if (!last || now - last > 650u) {
            dhcp_build(pkt, 1, dhcp_xid, 0, 0);
            udp_send_ex(0, 0xFFFFFFFFu, 68, 67, pkt, 300, bcast_mac);
            last = now;
        }
        net_poll();
        if (dhcp_rxmsg == 2) { got_offer = 1; break; }
        if (dhcp_rxmsg == 6) break;
    }
    if (!got_offer || !dhcp_offer_ip) {
        dhcp_negotiating = 0;
        dhcp_state = prev_state;
        return -2;
    }
    if (!dhcp_offer_server) dhcp_offer_server = dhcp_server;
    if (!dhcp_offer_mask) dhcp_offer_mask = 0xFFFFFF00u;

    dhcp_rxmsg = 0;
    dhcp_ack_ip = dhcp_ack_server = dhcp_ack_mask = 0;
    dhcp_ack_gw = dhcp_ack_dns = dhcp_ack_lease = 0;
    dhcp_ack_t1 = dhcp_ack_t2 = 0;
    t0 = timer_uptime_ms(); last = 0;
    while (timer_uptime_ms() - t0 < (uint32_t)timeout_ms) {
        uint32_t now = timer_uptime_ms();
        if (!last || now - last > 650u) {
            dhcp_build(pkt, 3, dhcp_xid, dhcp_offer_ip, dhcp_offer_server);
            udp_send_ex(0, 0xFFFFFFFFu, 68, 67, pkt, 300, bcast_mac);
            last = now;
        }
        net_poll();
        if (dhcp_rxmsg == 5) break;
        if (dhcp_rxmsg == 6) { dhcp_negotiating = 0; dhcp_state = prev_state; return -3; }
    }
    dhcp_negotiating = 0;
    if (dhcp_rxmsg != 5) { dhcp_state = prev_state; return -4; }

    uint32_t ip = dhcp_ack_ip ? dhcp_ack_ip : dhcp_offer_ip;
    uint32_t mask = dhcp_ack_mask ? dhcp_ack_mask : dhcp_offer_mask;
    uint32_t gw = dhcp_ack_gw ? dhcp_ack_gw : dhcp_offer_gw;
    uint32_t dns = dhcp_ack_dns ? dhcp_ack_dns : dhcp_offer_dns;
    uint32_t srv = dhcp_ack_server ? dhcp_ack_server : dhcp_offer_server;
    uint32_t lease = dhcp_ack_lease ? dhcp_ack_lease : dhcp_offer_lease;
    uint32_t t1 = dhcp_ack_t1 ? dhcp_ack_t1 : dhcp_offer_t1;
    uint32_t t2 = dhcp_ack_t2 ? dhcp_ack_t2 : dhcp_offer_t2;
    return dhcp_apply_lease(ip, mask, gw, dns, srv, lease, t1, t2, 0, "bound");
}

int net_dhcp_release(void)
{
    if (!nic_ok || dhcp_state != 2) return -1;
    uint8_t pkt[300];
    dhcp_build(pkt, 7, dhcp_xid_ctr++, my_ip, dhcp_server);
    uint32_t dst = dhcp_server ? dhcp_server : 0xFFFFFFFFu;
    const uint8_t *dm = 0;
    uint8_t bm[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    if (dst == 0xFFFFFFFFu) dm = bm;
    udp_send_ex(my_ip, dst, 68, 67, pkt, 300, dm);
    dhcp_state = 3;
    dhcp_auto = 0;
    dhcp_async = 0;
    dhcp_renew_stage = 0;
    dhcp_negotiating = 0;
    dhcp_rxmsg = 0;
    gw_valid = 0;
    dhcp_clear_fields();
    dhcp_unlink_lease();
    klog("net: dhcp released %u.%u.%u.%u", (my_ip >> 24) & 255u, (my_ip >> 16) & 255u,
         (my_ip >> 8) & 255u, my_ip & 255u);
    return 0;
}

int net_dhcp_selftest(void)
{
    if (!nic_ok) return -1;
    int save_state = dhcp_state, save_neg = dhcp_negotiating, save_rx = dhcp_rxmsg;
    uint32_t save_xid = dhcp_xid;
    uint32_t o_ip = dhcp_offer_ip, o_srv = dhcp_offer_server, o_mask = dhcp_offer_mask;
    uint32_t o_gw = dhcp_offer_gw, o_dns = dhcp_offer_dns, o_lease = dhcp_offer_lease;
    uint32_t o_t1 = dhcp_offer_t1, o_t2 = dhcp_offer_t2;

    uint8_t pkt[300];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 2; pkt[1] = 1; pkt[2] = 6;
    dhcp_xid = 0x11223344u; put_be32(pkt + 4, dhcp_xid);
    put_be32(pkt + 16, 0xC0A83217u);              /* 192.168.50.23 */
    put_be32(pkt + 20, 0xC0A83201u);              /* server 192.168.50.1 */
    for (int i = 0; i < 6; i++) pkt[28 + i] = mac[i];
    pkt[236] = 99; pkt[237] = 130; pkt[238] = 83; pkt[239] = 99;
    int p = 240;
    pkt[p++] = 53; pkt[p++] = 1; pkt[p++] = 2;    /* OFFER */
    pkt[p++] = 54; pkt[p++] = 4; put_be32(pkt + p, 0xC0A83201u); p += 4;
    pkt[p++] = 1; pkt[p++] = 4; put_be32(pkt + p, 0xFFFFFF00u); p += 4;
    pkt[p++] = 3; pkt[p++] = 4; put_be32(pkt + p, 0xC0A83201u); p += 4;
    pkt[p++] = 6; pkt[p++] = 4; put_be32(pkt + p, 0xC0A83202u); p += 4;
    pkt[p++] = 51; pkt[p++] = 4; put_be32(pkt + p, 3600u); p += 4;
    pkt[p++] = 58; pkt[p++] = 4; put_be32(pkt + p, 1800u); p += 4;
    pkt[p++] = 59; pkt[p++] = 4; put_be32(pkt + p, 3150u); p += 4;
    pkt[p++] = 255;
    dhcp_negotiating = 1; dhcp_rxmsg = 0;
    dhcp_parse(pkt, p);
    int ok = (dhcp_rxmsg == 2) && (dhcp_offer_ip == 0xC0A83217u) &&
             (dhcp_offer_server == 0xC0A83201u) && (dhcp_offer_mask == 0xFFFFFF00u) &&
             (dhcp_offer_gw == 0xC0A83201u) && (dhcp_offer_dns == 0xC0A83202u) &&
             (dhcp_offer_lease == 3600u) && (dhcp_offer_t1 == 1800u) && (dhcp_offer_t2 == 3150u);

    dhcp_state = save_state; dhcp_negotiating = save_neg; dhcp_rxmsg = save_rx;
    dhcp_xid = save_xid;
    dhcp_offer_ip = o_ip; dhcp_offer_server = o_srv; dhcp_offer_mask = o_mask;
    dhcp_offer_gw = o_gw; dhcp_offer_dns = o_dns; dhcp_offer_lease = o_lease;
    dhcp_offer_t1 = o_t1; dhcp_offer_t2 = o_t2;
    return ok ? 0 : -1;
}

int net_dhcp_lease_selftest(void)
{
    char buf[384];
    ksnprintf(buf, sizeof(buf),
        "OMDHCP1\nip=3232235521\nmask=4294967040\ngw=3232235522\ndns=3232235523\n"
        "server=3232235521\nlease=3600\nt1=1800\nt2=3150\nexpires=1999999999\n"
        "mac0=%u\nmac1=%u\nmac2=%u\nmac3=%u\nmac4=%u\nmac5=%u\n",
        (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
        (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
    dhcp_disk_t d;
    int ok = dhcp_parse_lease_buf(buf, (uint32_t)strlen(buf), &d) == 0 &&
             d.ip == 0xC0A80001u && d.mask == 0xFFFFFF00u && d.gw == 0xC0A80002u &&
             d.dns == 0xC0A80003u && d.server == 0xC0A80001u && d.lease == 3600u &&
             d.t1 == 1800u && d.t2 == 3150u && d.expires == 1999999999u;
    buf[0] = 'X';
    int bad = dhcp_parse_lease_buf(buf, (uint32_t)strlen(buf), &d) != 0;
    return (ok && bad) ? 0 : -1;
}

/* ------------------------------------------- timed renew/rebind/acquire */
static void dhcp_async_send_discover(uint32_t now)
{
    static const uint8_t bm[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    uint8_t pkt[300];
    dhcp_build(pkt, 1, dhcp_xid, 0, 0);
    udp_send_ex(0, 0xFFFFFFFFu, 68, 67, pkt, 300, bm);
    dhcp_async_last_tx_ms = now;
}

static void dhcp_async_send_request(uint32_t now)
{
    static const uint8_t bm[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    uint8_t pkt[300];
    dhcp_build(pkt, 3, dhcp_xid, dhcp_async_req_ip, dhcp_async_req_srv);
    udp_send_ex(0, 0xFFFFFFFFu, 68, 67, pkt, 300, bm);
    dhcp_async_last_tx_ms = now;
}

static void dhcp_start_acquire(int expired)
{
    uint32_t now = timer_uptime_ms();
    if (expired) dhcp_expired++;
    dhcp_clear_fields();
    dhcp_unlink_lease();
    dhcp_new_xid();
    dhcp_auto = 1;
    dhcp_async = 1;
    dhcp_renew_stage = 0;
    dhcp_state = 1;
    dhcp_rxmsg = 0;
    dhcp_negotiating = 1;
    dhcp_offer_ip = dhcp_offer_server = dhcp_offer_mask = 0;
    dhcp_offer_gw = dhcp_offer_dns = dhcp_offer_lease = 0;
    dhcp_offer_t1 = dhcp_offer_t2 = 0;
    dhcp_async_req_ip = dhcp_async_req_srv = 0;
    dhcp_async_send_discover(now);
    klog("net: dhcp %s, discovering", expired ? "lease expired" : "lease revoked");
}

static void dhcp_async_tick(uint32_t now)
{
    if (dhcp_async == 1) {
        if (dhcp_rxmsg == 2 && dhcp_offer_ip) {
            if (!dhcp_offer_server) dhcp_offer_server = dhcp_server;
            if (!dhcp_offer_mask) dhcp_offer_mask = 0xFFFFFF00u;
            dhcp_async_req_ip = dhcp_offer_ip;
            dhcp_async_req_srv = dhcp_offer_server;
            dhcp_async = 2;
            dhcp_rxmsg = 0;
            dhcp_negotiating = 1;
            dhcp_async_send_request(now);
            return;
        }
        if (dhcp_rxmsg == 6) dhcp_rxmsg = 0;
        if (now - dhcp_async_last_tx_ms >= 2000u) dhcp_async_send_discover(now);
        return;
    }
    if (dhcp_async == 2) {
        if (dhcp_rxmsg == 5) {
            uint32_t ip = dhcp_ack_ip ? dhcp_ack_ip : dhcp_offer_ip;
            uint32_t mask = dhcp_ack_mask ? dhcp_ack_mask : dhcp_offer_mask;
            uint32_t gw = dhcp_ack_gw ? dhcp_ack_gw : dhcp_offer_gw;
            uint32_t dns = dhcp_ack_dns ? dhcp_ack_dns : dhcp_offer_dns;
            uint32_t srv = dhcp_ack_server ? dhcp_ack_server : dhcp_offer_server;
            uint32_t lease = dhcp_ack_lease ? dhcp_ack_lease : dhcp_offer_lease;
            uint32_t t1 = dhcp_ack_t1 ? dhcp_ack_t1 : dhcp_offer_t1;
            uint32_t t2 = dhcp_ack_t2 ? dhcp_ack_t2 : dhcp_offer_t2;
            dhcp_apply_lease(ip, mask, gw, dns, srv, lease, t1, t2, 0, "bound");
            return;
        }
        if (dhcp_rxmsg == 6) {
            klog("net: dhcp request NAK, rediscovering");
            dhcp_new_xid();
            dhcp_async = 1;
            dhcp_rxmsg = 0;
            dhcp_negotiating = 1;
            dhcp_offer_ip = dhcp_offer_server = dhcp_offer_mask = 0;
            dhcp_offer_gw = dhcp_offer_dns = dhcp_offer_lease = 0;
            dhcp_offer_t1 = dhcp_offer_t2 = 0;
            dhcp_async_send_discover(now);
            return;
        }
        if (now - dhcp_async_last_tx_ms >= 2000u) dhcp_async_send_request(now);
    }
}

static void dhcp_renew_send(int rebind, uint32_t now)
{
    static const uint8_t bm[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    uint8_t pkt[300];
    dhcp_new_xid();
    dhcp_rxmsg = 0;
    dhcp_negotiating = 1;
    if (!rebind && dhcp_server) {
        dhcp_build_ex(pkt, 3, dhcp_xid, 0, 0, my_ip, DHCP_F_CIADDR);
        udp_send_ex(my_ip, dhcp_server, 68, 67, pkt, 300, 0);
    } else {
        dhcp_build_ex(pkt, 3, dhcp_xid, 0, 0, my_ip, DHCP_F_CIADDR | DHCP_F_BCAST);
        udp_send_ex(my_ip, 0xFFFFFFFFu, 68, 67, pkt, 300, bm);
    }
    dhcp_renew_last_tx_ms = now;
}

static int dhcp_renew_apply(void)
{
    uint32_t ip = dhcp_ack_ip ? dhcp_ack_ip : my_ip;
    uint32_t mask = dhcp_ack_mask ? dhcp_ack_mask : netmask_ip;
    uint32_t gw = dhcp_ack_gw ? dhcp_ack_gw : gw_ip;
    uint32_t dns = dhcp_ack_dns ? dhcp_ack_dns : dns_ip;
    uint32_t srv = dhcp_ack_server ? dhcp_ack_server : dhcp_server;
    uint32_t lease = dhcp_ack_lease ? dhcp_ack_lease : dhcp_lease_s;
    uint32_t t1 = dhcp_ack_t1 ? dhcp_ack_t1 : 0;
    uint32_t t2 = dhcp_ack_t2 ? dhcp_ack_t2 : 0;
    const char *tag = dhcp_renew_stage == 2 ? "rebound" : "renewed";
    dhcp_renew_ok++;
    return dhcp_apply_lease(ip, mask, gw, dns, srv, lease, t1, t2, 1, tag);
}

static void dhcp_renew_tick(uint32_t now)
{
    if (dhcp_rxmsg == 5) { dhcp_renew_apply(); return; }
    if (dhcp_rxmsg == 6) {
        dhcp_renew_fail++;
        klog("net: dhcp renew NAK");
        dhcp_start_acquire(0);
        return;
    }
    uint32_t elapsed = (now - dhcp_acquired_ms) / 1000u;
    if (elapsed >= dhcp_lease_s) {
        dhcp_renew_fail++;
        dhcp_start_acquire(1);
        return;
    }
    if (dhcp_renew_stage == 1 && elapsed >= dhcp_t2_s) {
        dhcp_renew_stage = 2;
        klog("net: dhcp T2 rebinding");
        dhcp_renew_send(1, now);
        return;
    }
    if (now - dhcp_renew_last_tx_ms >= 2000u)
        dhcp_renew_send(dhcp_renew_stage == 2, now);
}

void net_dhcp_tick(void)
{
    if (!nic_ok) return;
    uint32_t now = timer_uptime_ms();
    if ((uint32_t)(now - dhcp_tick_last_ms) < 10u) return;
    dhcp_tick_last_ms = now;
    net_poll();
    if (!dhcp_auto) return;
    if (dhcp_async) { dhcp_async_tick(now); return; }
    if (dhcp_state != 2) return;
    if (dhcp_renew_stage == 0) {
        uint32_t elapsed = (now - dhcp_acquired_ms) / 1000u;
        if (elapsed >= dhcp_lease_s) {
            dhcp_renew_fail++;
            dhcp_start_acquire(1);
            return;
        }
        if (elapsed >= dhcp_t1_s) {
            dhcp_renew_stage = 1;
            klog("net: dhcp T1 renewing");
            dhcp_rxmsg = 0;
            dhcp_negotiating = 1;
            dhcp_renew_send(0, now);
        }
    } else {
        dhcp_renew_tick(now);
    }
}

/* Restore an unexpired saved lease without a round trip; T1/T2 renew
   timers continue from the saved age and confirm it with the server. */
int net_dhcp_boot(int timeout_ms)
{
    if (!nic_ok) return -1;
    dhcp_disk_t d;
    int lr = dhcp_load_lease(&d);
    if (lr == 1) {
        uint32_t now = timer_epoch();
        if (d.expires > now) {
            uint32_t remaining = d.expires - now;
            uint32_t lease = d.lease ? d.lease : 3600u;
            if (lease > 30u * 86400u) lease = 30u * 86400u;
            if (remaining > lease) remaining = lease;
            uint32_t t1 = d.t1, t2 = d.t2;
            dhcp_norm_times(lease, &t1, &t2);
            uint32_t age = lease - remaining;
            my_ip = d.ip;
            netmask_ip = d.mask ? d.mask : 0xFFFFFF00u;
            if (d.gw) gw_ip = d.gw;
            if (d.dns) dns_ip = d.dns;
            else if (d.gw) dns_ip = d.gw;
            dhcp_server = d.server;
            dhcp_lease_s = lease;
            dhcp_t1_s = t1;
            dhcp_t2_s = t2;
            dhcp_acquired_ms = timer_uptime_ms() - age * 1000u;
            dhcp_state = 2;
            dhcp_auto = 1;
            dhcp_async = 0;
            dhcp_renew_stage = 0;
            dhcp_negotiating = 0;
            dhcp_rxmsg = 0;
            gw_valid = 0;
            dhcp_persist = 1;
            klog("net: dhcp restored %u.%u.%u.%u mask %u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u lease %us t1 %us t2 %us remaining %us srv %u.%u.%u.%u",
                 (my_ip >> 24) & 255u, (my_ip >> 16) & 255u, (my_ip >> 8) & 255u, my_ip & 255u,
                 (netmask_ip >> 24) & 255u, (netmask_ip >> 16) & 255u, (netmask_ip >> 8) & 255u, netmask_ip & 255u,
                 (gw_ip >> 24) & 255u, (gw_ip >> 16) & 255u, (gw_ip >> 8) & 255u, gw_ip & 255u,
                 (dns_ip >> 24) & 255u, (dns_ip >> 16) & 255u, (dns_ip >> 8) & 255u, dns_ip & 255u,
                 (unsigned)lease, (unsigned)t1, (unsigned)t2, (unsigned)remaining,
                 (dhcp_server >> 24) & 255u, (dhcp_server >> 16) & 255u,
                 (dhcp_server >> 8) & 255u, dhcp_server & 255u);
            return 0;
        }
        klog("net: dhcp saved lease expired, full discover");
        dhcp_unlink_lease();
    } else if (lr < 0) {
        klog("net: dhcp lease file invalid, ignored");
        dhcp_unlink_lease();
    }
    return net_dhcp(timeout_ms);
}

static void handle_udp(const uint8_t *ip, const uint8_t *p, int len)
{
    if (len < 8) return;
    int sport = ((int)p[0] << 8) | p[1];
    int dport = ((int)p[2] << 8) | p[3];
    if (dport == 68 && dhcp_negotiating) dhcp_parse(p + 8, len - 8);
    /* DNS replies arrive at the ephemeral client port; match source 53. */
    if (sport == 53 || dport == 53) dns_parse(p + 8, len - 8);
    (void)ip;
}

static void handle_tcp(const uint8_t *iph, const uint8_t *p, int len)
{
    if (len < 20) return;
    int sport = ((int)p[0] << 8) | p[1];
    int dport = ((int)p[2] << 8) | p[3];
    uint32_t seq = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7];
    uint32_t ack = ((uint32_t)p[8] << 24) | ((uint32_t)p[9] << 16) | ((uint32_t)p[10] << 8) | p[11];
    uint8_t flags = p[13];
    int hl = (p[12] >> 4) * 4;
    if (hl < 20 || hl > len) return;
    int payload = len - hl;

    int ours = (uint16_t)dport == tcp_local_port &&
               (uint16_t)sport == tcp_peer_port &&
               (tcp_connected || tcp_state == TCP_SYN_SENT);
    if (!ours) {
        if (!(flags & 0x04)) tcp_rst_reply(iph, p, len);
        return;
    }
    if (flags & 0x04) {                      /* RST: the peer aborted */
        tcp_st_rst_rx++;
        tcp_dead = 1; tcp_connected = 0; tcp_state = TCP_RESET;
        txq_reset(&tcp_txq);
        klog("tcp: RST received, connection aborted");
        return;
    }
    tcp_peer_win = (uint16_t)(((uint16_t)p[14] << 8) | p[15]);

    if ((flags & 0x12) == 0x12 && tcp_state == TCP_SYN_SENT) {   /* SYN | ACK */
        if (ack != tcp_isn + 1u) { tcp_rst_reply(iph, p, len); return; }
        for (int i = 20; i + 1 < hl; ) {     /* TCP options: pick up the MSS */
            int kind = p[i];
            if (kind == 0) break;
            if (kind == 1) { i++; continue; }
            int ol = p[i + 1];
            if (ol < 2 || i + ol > hl) break;
            if (kind == 2 && ol == 4) {
                int mss = ((int)p[i + 2] << 8) | p[i + 3];
                if (mss >= 536 && mss < (int)tcp_peer_mss) tcp_peer_mss = (uint16_t)mss;
            }
            i += ol;
        }
        tcp_ack = seq + 1;
        tcp_snd_una = ack;
        tcp_connected = 1;
        tcp_state = TCP_ESTAB;
        tcp_send(0x10, 0, 0);                /* ACK */
        return;
    }
    if (!tcp_connected) return;
    if (flags & 0x10) tcp_apply_ack(ack, payload, flags, hl);

    if (payload > 0) {
        static int tcplog;
        if (!tcplog) {
            tcplog = 1;
            /* r7: the old debug line read p[hl..hl+7] unconditionally and ran
               past the packet buffer for short payloads (1..7 bytes). */
            if (payload >= 8)
                klog("tcp: hl=%d pl=%d off=%x bytes=%x %x %x %x %x %x %x %x", hl, payload, p[12], p[hl], p[hl+1], p[hl+2], p[hl+3], p[hl+4], p[hl+5], p[hl+6], p[hl+7]);
            else
                klog("tcp: hl=%d pl=%d off=%x first=%x", hl, payload, p[12], p[hl]);
        }
        if (seq != tcp_ack) { tcp_send(0x10, 0, 0); return; }  /* drop retransmits */
        int n = payload;
        if (tls_mode) {
            int used = (tls_rx_head - tls_rx_tail + TLS_RX_MAX) % TLS_RX_MAX;
            int free = TLS_RX_MAX - 1 - used;
            if (n > free) n = free;
            for (int i = 0; i < n; i++) {
                tls_rx[tls_rx_head] = p[hl + i];
                tls_rx_head = (tls_rx_head + 1) % TLS_RX_MAX;
            }
        } else {
            if (http_out && http_len + n > http_cap) n = http_cap - http_len;
            if (n < 0) n = 0;
            if (http_out && n > 0)
                for (int i = 0; i < n; i++) http_out[http_len + i] = p[hl + i];
            http_len += n;
        }
        tcp_st_recv += (uint32_t)payload;
        tcp_ack = seq + (uint32_t)payload;
        tcp_send(0x10, 0, 0);                /* ACK */
    }
    if (flags & 0x01) {                      /* FIN */
        tcp_ack = seq + (uint32_t)payload + 1;
        tcp_send(0x10, 0, 0);
        tcp_fin = 1;
    }
}

static void handle_icmp(const uint8_t *iph, const uint8_t *p, int len)
{
    if (len < 8 || p[0] != 0) return;              /* echo reply only */
    uint16_t id = (uint16_t)(((uint16_t)p[4] << 8) | p[5]);
    if (id != icmp_id) return;
    icmp_got = 1;
    icmp_got_ttl = iph[8];
    icmp_got_len = len;
}

static void handle_ip(const uint8_t *p, int len)
{
    if (len < 20 || (p[0] & 0xF0) != 0x40) return;
    int hl = (p[0] & 0x0F) * 4;
    if (len < hl) return;
    int tot = ((int)p[2] << 8) | p[3];
    if (tot < hl) { sec_event(SEC_EV_NET_BAD); return; }   /* r7: malformed IP total length */
    if (tot <= len) len = tot;                /* drop Ethernet padding */
    uint8_t proto = p[9];
    {
        uint16_t fport = 0;
        if ((proto == 6 || proto == 17) && len >= hl + 4)
            fport = (uint16_t)(((uint16_t)p[hl + 2] << 8) | p[hl + 3]);
        if (!fw_allow(FW_DIR_IN, proto, fport)) return;
    }
    if (proto == 6) handle_tcp(p, p + hl, len - hl);
    else if (proto == 17) handle_udp(p, p + hl, len - hl);
    else if (proto == 1) handle_icmp(p, p + hl, len - hl);
}

static void handle_frame(const uint8_t *p, int len)
{
    if (len < 14) return;
    uint16_t type = ((uint16_t)p[12] << 8) | p[13];
    if (type == 0x0806) handle_arp(p + 14, len - 14);
    else if (type == 0x0800) handle_ip(p + 14, len - 14);
}

void net_poll(void)
{
    if (!nic_ok) return;
    tcp_retrans_tick();
    for (int n = 0; n < RING_N; n++) {
        int slot = rx_next;
        rx_desc_t *d = &rx_ring[slot];
        if (!(d->status & 0x01)) break;
        int len = d->len;
        uint8_t pkt[2048];
        int copy = (len > 0 && len <= 2048) ? len : 0;
        for (int i = 0; i < copy; i++) pkt[i] = rx_buf[slot][i];
        /* Consume the descriptor before dispatching.  Some handlers (ICMP
           echo, TCP ACK, ARP) transmit and may resolve a gateway, which
           calls net_poll() recursively; leaving the slot armed would make
           that nested call process this same frame forever. */
        d->status = 0;
        rx_next = (slot + 1) % RING_N;
        wr(E1000_RDT, slot);
        if (copy) { rx_frames++; rx_bytes += (uint32_t)len; handle_frame(pkt, len); }
    }
}

/* ------------------------------------------------------------------ HTTP */
static void url_split(const char *url, char *host, int hmax, char *path, int pmax, int *port)
{
    const char *p = url;
    if (!strncmp(p, "http://", 7)) p += 7;
    if (!strncmp(p, "https://", 8)) p += 8;
    int i = 0;
    while (*p && *p != '/' && *p != ':' && i < hmax - 1) host[i++] = *p++;
    host[i] = 0;
    int pv = 0;
    if (*p == ':') {
        p++;
        while (*p >= '0' && *p <= '9') {
            pv = pv * 10 + (*p - '0');
            if (pv > 65535) pv = 65535;
            p++;
        }
    }
    if (port) *port = pv;
    if (!*p) { path[0] = '/'; path[1] = 0; return; }
    int j = 0;
    while (*p && j < pmax - 1) path[j++] = *p++;
    path[j] = 0;
}

static int parse_ip_literal(const char *s, uint32_t *out)
{
    uint32_t v = 0; int part = 0, digits = 0, dots = 0;
    for (const char *p = s; *p; p++) {
        if (*p >= '0' && *p <= '9') { part = part * 10 + (*p - '0'); digits++; if (part > 255) return -1; }
        else if (*p == '.') { if (!digits) return -1; v = (v << 8) | (uint32_t)part; part = 0; digits = 0; dots++; }
        else return -1;
    }
    if (!digits || dots != 3) return -1;
    v = (v << 8) | (uint32_t)part;
    *out = v;
    return 0;
}


/* --------------------------------------------------------------- TLS */
/* Pin the Baidu edge certificate public key.  BearSSL's "known key"
   engine skips the CA chain but still verifies the TLS CertificateVerify
   signature, which is enough for a fixed first-party endpoint.  The
   certificate is RSA-2048 (CN=baidu.com, GlobalSign RSA OV SSL CA 2018). */
static unsigned char BAIDU_N[] = {
  0x99,0xED,0x2A,0xB1,0x51,0x4E,0x48,0x17,0xA2,0xBD,0x32,0x0C,
  0xFB,0xAF,0xD3,0x9C,0x41,0x82,0x13,0xE0,0x12,0x88,0x85,0x6F,
  0x28,0x4D,0xE8,0xF9,0x8E,0xA4,0xBB,0xEA,0x50,0x31,0xD8,0x3B,
  0xF7,0x78,0x61,0x15,0xDD,0x68,0x32,0x1C,0xA1,0xA2,0x27,0x61,
  0xB1,0xCD,0x5B,0xCC,0xC5,0x49,0x13,0xE9,0xC9,0x92,0x45,0x43,
  0x9A,0x34,0x74,0x06,0xB4,0xE3,0x5E,0x73,0x7C,0xD4,0xD5,0xA2,
  0x7B,0x08,0xEE,0x76,0xB5,0xC3,0x1B,0x7D,0x6B,0xD1,0x66,0x74,
  0x7F,0xB2,0xA8,0x6A,0x48,0x6A,0x25,0x9E,0xFA,0xF4,0x06,0x18,
  0x58,0x9E,0x7D,0x5B,0xD8,0x93,0xB7,0x4A,0x0F,0xF3,0x69,0xBA,
  0x7E,0xB3,0x52,0x22,0x05,0xC7,0x30,0x8B,0x80,0xBC,0x97,0x72,
  0x83,0xC9,0x00,0xF8,0x1D,0x4A,0x83,0x70,0x46,0x7F,0x08,0x40,
  0x44,0x8A,0xCD,0x9C,0x4C,0xD6,0x45,0x64,0xC3,0x42,0xED,0xE0,
  0x70,0xCA,0x1B,0x57,0x4F,0x4A,0xDA,0x26,0x5E,0xD1,0x60,0xE9,
  0xCB,0xA0,0x7B,0x1B,0x34,0xE7,0xE9,0xFC,0x8E,0xD5,0xFC,0x9A,
  0x53,0x51,0xCD,0x5B,0x7E,0x68,0x73,0x90,0x15,0x0B,0xD2,0xD8,
  0x67,0x15,0x63,0xCF,0x1B,0x33,0xA8,0x12,0xE9,0x27,0xCF,0x13,
  0x90,0xA8,0x7D,0x8F,0x9B,0x65,0x28,0x55,0x6F,0x7D,0x8D,0xF0,
  0x90,0x99,0x26,0xA3,0xFE,0x71,0x88,0xA6,0x78,0x2D,0x37,0xD5,
  0x3F,0x9B,0xA0,0xE2,0xDB,0xC9,0x0E,0xBF,0xFB,0x2A,0x66,0x3F,
  0xA7,0x5B,0xEA,0x7C,0xB9,0x2A,0x9D,0x53,0xD1,0x57,0x45,0x7A,
  0xD7,0x96,0xC8,0x7B,0x41,0xCE,0xBD,0x0A,0x31,0x03,0x94,0x93,
  0x7D,0xBC,0x56,0x59
};
static unsigned char BAIDU_E[] = { 0x01, 0x00, 0x01 };

br_prng_seeder br_prng_seeder_system(const char **name)
{
    if (name) *name = "none";
    return 0;
}

static br_ssl_client_context tls_cc;
static br_x509_minimal_context tls_xc;
extern const br_x509_trust_anchor omerta_ca_tas[];
extern const unsigned omerta_ca_num;
static unsigned char tls_iobuf[BR_SSL_BUFSIZE_MONO];
static br_sslio_context tls_io;

static int tls_low_read(void *ctx, unsigned char *data, size_t len)
{
    (void)ctx;
    int n = net_tcp_read(data, (int)len, 15000);
    if (n > 0) {
        static int logged;
        if (!logged) {
            logged = 1;
            klog("tls: rx %d bytes: %x %x %x %x %x", n, data[0], data[1], data[2], data[3], data[4]);
        }
    }
    return n > 0 ? n : -1;
}

static int tls_low_write(void *ctx, const unsigned char *data, size_t len)
{
    (void)ctx;
    return net_tcp_write(data, (int)len);
}

static uint32_t tls_tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return lo ^ (hi << 13);
}

static uint32_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (uint32_t)(era * 146097 + doe - 719468);   /* days since 1970-01-01 */
}


/* ---- HTTP content decoding ----------------------------------------------
 * Servers behind the kernel's "Accept-Encoding: gzip" answer with
 * Transfer-Encoding: chunked and/or Content-Encoding: gzip.  The chunked
 * framing is stripped here; DEFLATE/gzip is inflated by the Rust no_std
 * module in kernel/rust/netcodec.rs through omerta_gunzip().  The response
 * headers are rewritten (status line + Location only) so ring-3 callers
 * receive a plain body and never have to know about either encoding. */
static uint32_t dec_requests, dec_gzip_ok, dec_gzip_fail, dec_chunked_ok;
static uint32_t dec_raw_bytes, dec_plain_bytes;

void net_decode_stats(net_decode_stats_t *st)
{
    if (!st) return;
    st->requests = dec_requests;
    st->gzip_ok = dec_gzip_ok;
    st->gzip_fail = dec_gzip_fail;
    st->chunked_ok = dec_chunked_ok;
    st->raw_bytes = dec_raw_bytes;
    st->plain_bytes = dec_plain_bytes;
}

static int lower_ch(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

static int ci_equal_n(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++)
        if (lower_ch((unsigned char)a[i]) != lower_ch((unsigned char)b[i])) return 0;
    return 1;
}

/* find the start of a header line (case-insensitive) inside head[0..hlen) */
static int hdr_line_at(const char *h, int hlen, const char *name, int nl)
{
    for (int i = 0; i + nl <= hlen; i++) {
        if (i && h[i - 1] != '\n') continue;
        if (ci_equal_n(h + i, name, nl)) return i;
    }
    return -1;
}

static int hdr_value_has(const char *h, int hlen, const char *name, int nl, const char *tok)
{
    int p = hdr_line_at(h, hlen, name, nl);
    if (p < 0) return 0;
    int e = p;
    while (e < hlen && h[e] != '\r' && h[e] != '\n') e++;
    p += nl;
    int tl = (int)strlen(tok);
    for (int i = p; i + tl <= e; i++)
        if (ci_equal_n(h + i, tok, tl)) return 1;
    return 0;
}

/* strip Transfer-Encoding: chunked framing in place; returns body length or -1 */
static int dechunk_inplace(char *b, int len)
{
    int r = 0, w = 0;
    while (r < len) {
        int i = r;
        while (i < len && b[i] != '\n') i++;
        if (i >= len) return -1;
        while (r < i && (b[r] == ' ' || b[r] == '\t')) r++;
        uint32_t sz = 0;
        int digits = 0;
        while (r < i) {
            char c = b[r];
            int v;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else break;
            if (digits >= 7) return -1;
            sz = (sz << 4) | (uint32_t)v;
            digits++;
            r++;
        }
        if (!digits) return -1;
        r = i + 1;
        if (sz == 0) return w;                 /* terminating 0-chunk */
        if ((int)sz > len - r) return -1;
        for (uint32_t k = 0; k < sz; k++) b[w++] = b[r + (int)k];
        r += (int)sz;
        if (r < len && b[r] == '\r') r++;
        if (r < len && b[r] == '\n') r++;
    }
    return -1;
}

static void buf_move(char *d, const char *s, int n)
{
    if (d == s || n <= 0) return;
    if (d < s) { for (int i = 0; i < n; i++) d[i] = s[i]; }
    else { for (int i = n - 1; i >= 0; i--) d[i] = s[i]; }
}

static int http_decode_response(char *out, int len, int max)
{
    dec_requests++;
    if (len < 16 || max < 128) return len;
    int he = -1;
    for (int i = 0; i + 3 < len; i++) {
        if (out[i] == '\r' && out[i + 1] == '\n' && out[i + 2] == '\r' && out[i + 3] == '\n') { he = i + 4; break; }
        if (i + 1 < len && out[i] == '\n' && out[i + 1] == '\n') { he = i + 2; break; }
    }
    if (he < 0 || he > 16384) return len;

    int chunked = hdr_value_has(out, he, "transfer-encoding:", 18, "chunked");
    int gz = hdr_value_has(out, he, "content-encoding:", 17, "gzip");
    if (!chunked && !gz) return len;

    int code = 0;
    if (!strncmp(out, "HTTP/", 5)) {
        char *p = out;
        while (p < out + he && *p && *p != ' ') p++;
        if (p < out + he && *p == ' ') p++;
        while (p < out + he && *p >= '0' && *p <= '9') code = code * 10 + (*p++ - '0');
    }
    int blen = len - he;
    if (blen <= 0 && code != 200) return len;
    if (code == 204 || code == 304 || (code >= 100 && code < 200)) return len;
    int raw = blen;

    int did_chunk = 0, did_gzip = 0, gz_failed = 0;
    char *body = out + he;
    if (chunked) {
        int nb = dechunk_inplace(body, blen);
        if (nb >= 0) { blen = nb; did_chunk = 1; dec_chunked_ok++; }
        else klog("httpdec: chunked parse failed len=%d", blen);
    }
    uint8_t *tmp = 0;
    if (gz) {
        tmp = (uint8_t *)kmalloc((size_t)max);
        int ge = -7;
        if (tmp) {
            uint32_t olen = 0;
            ge = omerta_gunzip((const uint8_t *)body, (uint32_t)blen, tmp, (uint32_t)(max - 1), &olen);
            if (ge == 0 && (int)olen < max) { blen = (int)olen; did_gzip = 1; }
            else if (ge == 0) ge = -4;
            if (!did_gzip) { kfree(tmp); tmp = 0; }
        }
        if (did_gzip) dec_gzip_ok++;
        else { dec_gzip_fail++; gz_failed = 1; klog("httpdec: gunzip failed err=%d in=%d", ge, blen); }
    }
    if (!did_chunk && !did_gzip) { if (tmp) kfree(tmp); return len; }

    /* rebuild the header: status line + Location + our decode annotations */
    char nh[640];
    int hn = 0;
    int eol = 0;
    while (eol < he && out[eol] != '\n') eol++;
    if (eol > 0 && out[eol - 1] == '\r') eol--;
    if (eol < 12) { if (tmp) kfree(tmp); return len; }
    int hl = eol;
    if (hl > (int)sizeof(nh) - 200) { if (tmp) kfree(tmp); return len; }
    memcpy(nh, out, hl); hn = hl;
    nh[hn++] = '\r'; nh[hn++] = '\n';
    {
        /* keep redirect targets and cookies; everything else is regenerated */
        int p = 0;
        while (p < he) {
            int ls = p, le = p;
            while (le < he && out[le] != '\n') le++;
            if (le < he) le++;
            int ll = le - ls;
            if (ll > 12 && (ci_equal_n(out + ls, "location:", 9) ||
                            ci_equal_n(out + ls, "set-cookie:", 11)) &&
                hn + ll < (int)sizeof(nh) - 180) {
                memcpy(nh + hn, out + ls, ll);
                hn += ll;
            }
            p = le;
        }
    }
    char dec[40];
    dec[0] = 0;
    if (did_chunk) strcpy(dec, "chunked");
    if (did_gzip) { if (dec[0]) strcat(dec, "+"); strcat(dec, "gzip"); }
    if (gz_failed) { if (dec[0]) strcat(dec, "+"); strcat(dec, "gzip-failed"); }
    ksnprintf(nh + hn, (uint32_t)((int)sizeof(nh) - hn),
              "X-Omerta-Decode: %s\r\nX-Omerta-Raw: %d\r\nX-Omerta-Plain: %d\r\n\r\n",
              dec, raw, blen);
    hn = (int)strlen(nh);

    static const char fail_body[] = "OmerataOS: gzip decode failed\n";
    const char *src;
    if (tmp) src = (const char *)tmp;
    else if (gz_failed) { src = fail_body; blen = (int)sizeof(fail_body) - 1; }
    else src = body;

    if (hn + blen > max - 1) {
        int room = max - 1 - hn;
        if (room < 0) room = 0;
        blen = room;
    }
    buf_move(out + hn, src, blen);
    memcpy(out, nh, hn);
    out[hn + blen] = 0;
    if (tmp) kfree(tmp);

    dec_raw_bytes += (uint32_t)raw;
    dec_plain_bytes += (uint32_t)blen;
    klog("httpdec: %s raw=%d plain=%d hdr=%d", dec, raw, blen, hn);
    return hn + blen;
}

int net_decode_selftest(void)
{
    uint32_t gzl = 0;
    const uint8_t *gz = omerta_rust_gzip_sample(&gzl);
    if (!gz || gzl < 18 || gzl > 256) return 1;
    int max = 4096;
    char *buf = (char *)kmalloc((size_t)max);
    if (!buf) return 2;
    uint32_t s_req = dec_requests, s_gok = dec_gzip_ok, s_gf = dec_gzip_fail;
    uint32_t s_cok = dec_chunked_ok, s_raw = dec_raw_bytes, s_plain = dec_plain_bytes;

    int n = 0;
    ksnprintf(buf, (uint32_t)max,
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
        "Transfer-Encoding: chunked\r\nContent-Encoding: gzip\r\n\r\n");
    n = (int)strlen(buf);
    int c1 = (int)(gzl / 2);
    int c2 = (int)gzl - c1;
    /* NB: the body is binary, so never use strlen() on the buffer again. */
    char sz[16];
    ksnprintf(sz, sizeof(sz), "%x\r\n", c1);
    int sl = (int)strlen(sz);
    memcpy(buf + n, sz, sl); n += sl;
    memcpy(buf + n, gz, c1); n += c1;
    buf[n++] = '\r'; buf[n++] = '\n';
    ksnprintf(sz, sizeof(sz), "%x\r\n", c2);
    sl = (int)strlen(sz);
    memcpy(buf + n, sz, sl); n += sl;
    memcpy(buf + n, gz + c1, c2); n += c2;
    buf[n++] = '\r'; buf[n++] = '\n';
    memcpy(buf + n, "0\r\n\r\n", 5); n += 5;
    buf[n] = 0;

    int r = http_decode_response(buf, n, max);
    int rc = 0;
    if (r <= 0) rc = 3;
    else {
        char *b = strstr(buf, "\r\n\r\n");
        if (!b) rc = 4;
        else {
            b += 4;
            int bl = r - (int)(b - buf);
            static const char pat[] = "OmerataOS rust gzip module: the quick brown fox jumps over the lazy dog. ";
            int pl = (int)sizeof(pat) - 1;
            if (bl != 876) rc = 5;
            else for (int i = 0; i < bl && !rc; i++) if (b[i] != pat[i % pl]) rc = 6;
        }
        if (!rc && !strstr(buf, "X-Omerta-Decode: chunked+gzip")) rc = 7;
        if (!rc && strstr(buf, "Transfer-Encoding")) rc = 8;
    }
    kfree(buf);
    dec_requests = s_req; dec_gzip_ok = s_gok; dec_gzip_fail = s_gf;
    dec_chunked_ok = s_cok; dec_raw_bytes = s_raw; dec_plain_bytes = s_plain;
    return rc;
}


void net_info(net_info_t *st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->ready = nic_ok;
    for (int i = 0; i < 6; i++) st->mac[i] = mac[i];
    st->ip = my_ip; st->mask = netmask_ip; st->gw = gw_ip; st->dns = dns_ip;
    st->dhcp = (dhcp_state == 2) ? 1 : (dhcp_state == 3 ? 2 : 0);
    st->dhcp_server = dhcp_server;
    st->lease_s = dhcp_lease_s;
    st->t1_s = dhcp_t1_s;
    st->t2_s = dhcp_t2_s;
    if (dhcp_state == 2) {
        st->lease_age_s = (timer_uptime_ms() - dhcp_acquired_ms) / 1000u;
        st->lease_remaining_s = st->lease_age_s < dhcp_lease_s ? dhcp_lease_s - st->lease_age_s : 0;
    }
    st->renew_stage = dhcp_async ? 3 : (dhcp_state == 2 ? dhcp_renew_stage : 0);
    st->renew_ok = dhcp_renew_ok;
    st->renew_fail = dhcp_renew_fail;
    st->expired = dhcp_expired;
    st->persisted = dhcp_persist;
    st->rx_frames = rx_frames; st->tx_frames = tx_frames;
    st->rx_bytes = rx_bytes; st->tx_bytes = tx_bytes;
    {
        uint32_t now = timer_uptime_ms();
        uint32_t n = 0;
        for (int i = 0; i < ARP_CACHE_N; i++)
            if (arp_cache[i].used && now - arp_cache[i].ts <= ARP_TTL_MS) n++;
        st->arp_entries = n;
    }
    st->arp_hits = arp_hits_cnt;
    st->arp_misses = arp_misses_cnt;
    st->arp_learned = arp_learned_cnt;
    st->dns_cache_entries = (uint32_t)dns_cache_entries();
    st->dns_hits = dns_cache_hits_cnt;
    st->dns_queries = dns_query_cnt;
    st->hosts_hits = hosts_hits_cnt;
}

int net_parse_ip(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    if (!s || !out) return -1;
    if (parse_ip_literal(s, &v) != 0) return -1;
    *out = v;
    return 0;
}

int net_set_config(uint32_t ip, uint32_t mask, uint32_t gw, uint32_t dns)
{
    if (!nic_ok) return -1;
    if (!ip || ip == 0xFFFFFFFFu) return -2;
    if (!mask) mask = 0xFFFFFF00u;
    if ((ip & mask) != (gw & mask) && gw) return -3;   /* gateway off-link */
    my_ip = ip; netmask_ip = mask;
    if (gw) gw_ip = gw;
    if (dns) dns_ip = dns;
    else if (gw) dns_ip = gw;
    dhcp_state = 0;
    dhcp_auto = 0;
    dhcp_async = 0;
    dhcp_renew_stage = 0;
    dhcp_negotiating = 0;
    dhcp_rxmsg = 0;
    dhcp_clear_fields();
    dhcp_unlink_lease();
    gw_valid = 0;
    arp_cache_flush_internal();
    dns_cache_flush();
    klog("net: static config %u.%u.%u.%u mask %u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u",
         (my_ip >> 24) & 255u, (my_ip >> 16) & 255u, (my_ip >> 8) & 255u, my_ip & 255u,
         (mask >> 24) & 255u, (mask >> 16) & 255u, (mask >> 8) & 255u, mask & 255u,
         (gw_ip >> 24) & 255u, (gw_ip >> 16) & 255u, (gw_ip >> 8) & 255u, gw_ip & 255u,
         (dns_ip >> 24) & 255u, (dns_ip >> 16) & 255u, (dns_ip >> 8) & 255u, dns_ip & 255u);
    return 0;
}

/* /etc/hosts: "IP name [alias ...]" per line, '#' starts a comment. */
#define HOSTS_PATH "/etc/hosts"
static int hosts_lookup(const char *host, uint32_t *out)
{
    static char buf[3072];
    uint32_t sz = 0;
    if (!host || !host[0]) return -1;
    if (fs_readfile(HOSTS_PATH, buf, sizeof(buf) - 1, &sz) != 0 || !sz) return -1;
    buf[sz] = 0;
    char *line = buf;
    while (*line) {
        char *end = line;
        while (*end && *end != '\n') end++;
        char saved = *end;
        *end = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        if (*p && *p != '#') {
            char *ips = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '#') p++;
            if (*p) *p++ = 0;
            uint32_t ip = 0;
            if (parse_ip_literal(ips, &ip) == 0) {
                while (*p) {
                    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
                    if (!*p || *p == '#') break;
                    char *name = p;
                    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '#') p++;
                    if (*p) *p++ = 0;
                    if (host_ci_eq(name, host)) {
                        *out = ip;
                        hosts_hits_cnt++;
                        klog("hosts: %s -> %u.%u.%u.%u", host,
                             (ip >> 24) & 255u, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
                        return 0;
                    }
                }
            }
        }
        if (!saved) break;
        line = end + 1;
    }
    return -1;
}

int net_resolve_ex(const char *host, uint32_t *ip, int *source)
{
    uint32_t v = 0;
    if (!ip || !host) return -1;
    if (parse_ip_literal(host, &v) == 0) {
        *ip = v; if (source) *source = 1; return 0;
    }
    if (hosts_lookup(host, &v) == 0) {
        *ip = v; if (source) *source = 2; return 0;
    }
    if (dns_cache_get(host, &v) == 0) {
        *ip = v; if (source) *source = 3; return 0;
    }
    if (dns_lookup(host, &v) == 0) {
        *ip = v; if (source) *source = 4; return 0;
    }
    return -1;
}

int net_resolve(const char *host, uint32_t *ip)
{
    return net_resolve_ex(host, ip, 0);
}

/* Send one ICMP echo request and wait for the matching reply.
   Returns 0 on reply, -1 when the NIC is down, -2 on timeout. */
int net_ping(uint32_t dst_ip, int timeout_ms, uint32_t *rtt_ms, int *ttl, int *bytes)
{
    if (!nic_ok) return -1;
    ensure_gateway();
    uint8_t pkt[40];
    int plen = (int)sizeof(pkt);
    pkt[0] = 8; pkt[1] = 0; pkt[2] = 0; pkt[3] = 0;
    pkt[4] = (uint8_t)(icmp_id >> 8); pkt[5] = (uint8_t)icmp_id;
    icmp_seq++;
    pkt[6] = (uint8_t)(icmp_seq >> 8); pkt[7] = (uint8_t)icmp_seq;
    for (int i = 8; i < plen; i++) pkt[i] = (uint8_t)i;
    uint16_t c = csum16(pkt, plen, 0);
    pkt[2] = (uint8_t)(c >> 8); pkt[3] = (uint8_t)c;
    icmp_got = 0;
    uint32_t t0 = timer_uptime_ms();
    ip_send(dst_ip, 1, pkt, plen);
    while (!icmp_got && timer_uptime_ms() - t0 < (uint32_t)(timeout_ms > 0 ? timeout_ms : 1000)) net_poll();
    if (!icmp_got) return -2;
    if (rtt_ms) *rtt_ms = timer_uptime_ms() - t0;
    if (ttl) *ttl = icmp_got_ttl;
    if (bytes) *bytes = icmp_got_len;
    return 0;
}

static int net_http_get_raw(const char *url, char *out, int max, char *err, int errlen);

int net_http_get(const char *url, char *out, int max, char *err, int errlen)
{
    int n = net_http_get_raw(url, out, max, err, errlen);
    if (n > 0) n = http_decode_response(out, n, max);
    return n;
}

static int net_https_get(const char *url, char *out, int max, char *err, int errlen)
{
    char host[80], path[640]; int port = 0;
    url_split(url, host, sizeof(host), path, sizeof(path), &port);
    if (!host[0]) { ksnprintf(err, errlen, "empty https host"); return -1; }
    klog("tls: host=%s port=%d", host, port);
    if (net_tcp_open(host, port ? port : 443) < 0) { klog("tls: tcp fail"); ksnprintf(err, errlen, "TLS TCP connect failed"); return -1; }
    klog("tls: tcp ok");

    br_ssl_client_init_full(&tls_cc, &tls_xc, omerta_ca_tas, omerta_ca_num);
    {
        int dd, mm, yy, hh, mi, ss;
        date_now(&dd, &mm, &yy); time_now(&hh, &mi, &ss);
        br_x509_minimal_set_time(&tls_xc,
            719528u + days_from_civil(yy, mm, dd),
            (uint32_t)(hh * 3600 + mi * 60 + ss));
    }
    br_ssl_engine_set_buffer(&tls_cc.eng, tls_iobuf, sizeof(tls_iobuf), 0);
    { static const char *alpn_names[1] = { "http/1.1" };
      br_ssl_engine_set_protocol_names(&tls_cc.eng, alpn_names, 1); }

    unsigned char entropy[32];
    uint32_t seed = tls_tsc() ^ timer_uptime_ms();
    for (int i = 0; i < (int)sizeof(entropy); i++) {
        seed = seed * 1103515245u + 12345u;
        entropy[i] = (unsigned char)(seed >> 24);
    }
    br_ssl_engine_inject_entropy(&tls_cc.eng, entropy, sizeof(entropy));

    if (!br_ssl_client_reset(&tls_cc, host, 0)) {
        klog("tls: reset fail %d", (int)br_ssl_engine_last_error(&tls_cc.eng));
        ksnprintf(err, errlen, "TLS reset error %d", br_ssl_engine_last_error(&tls_cc.eng));
        net_tcp_close();
        return -1;
    }
    br_sslio_init(&tls_io, &tls_cc.eng, tls_low_read, NULL, tls_low_write, NULL);

    char req[1024];
    klog("tls: path=[%s]", path);
    const char *ua = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";
    if (strstr(path, "/from=0/s?") || strstr(path, "/s?word="))
        ua = "baiduboxapp/13.30.0.10";
    klog("tls: ua=[%s]", ua);
    char hh[96];
    if (port && port != 443) ksnprintf(hh, sizeof(hh), "%s:%d", host, port); else strcpy(hh, host);
    ksnprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nReferer: https://m.baidu.com/\r\n"
        "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,*/*;q=0.8\r\n"
        "Accept-Language: zh-CN,zh;q=0.9\r\nAccept-Encoding: gzip\r\nUpgrade-Insecure-Requests: 1\r\n"
        "Sec-Fetch-Dest: document\r\nSec-Fetch-Mode: navigate\r\nSec-Fetch-Site: none\r\n"
        "Connection: close\r\n\r\n", path[0] ? path : "/", hh, ua);
    req_add_cookie(req, sizeof(req));
    if (br_sslio_write_all(&tls_io, req, strlen(req)) < 0 || br_sslio_flush(&tls_io) < 0) {
        klog("tls: hs/write fail %d", (int)br_ssl_engine_last_error(&tls_cc.eng));
        ksnprintf(err, errlen, "TLS handshake/write error %d", br_ssl_engine_last_error(&tls_cc.eng));
        net_tcp_close();
        return -1;
    }

    int total = 0;
    while (total < max - 1) {
        int n = br_sslio_read(&tls_io, out + total, (size_t)(max - 1 - total));
        if (n <= 0) break;
        total += n;
    }
    out[total] = 0;
    klog("tls: read total=%d err=%d head=%x %x %x %x %x %x %x %x %x %x %x %x", total, total > 0 ? 0 : (int)br_ssl_engine_last_error(&tls_cc.eng), out[0],out[1],out[2],out[3],out[4],out[5],out[6],out[7],out[8],out[9],out[10],out[11]);
    if (total > 8) {
        int he = -1;
        for (int i = 0; i + 3 < total; i++) {
            if (out[i] == '\r' && out[i+1] == '\n' && out[i+2] == '\r' && out[i+3] == '\n') { he = i + 4; break; }
            if (i + 1 < total && out[i] == '\n' && out[i+1] == '\n') { he = i + 2; break; }
        }
        klog("tls: hdr_end=%d body=%x %x %x %x %x %x %x %x", he, he>=0?out[he]:0, he>=0?out[he+1]:0, he>=0?out[he+2]:0, he>=0?out[he+3]:0, he>=0?out[he+4]:0, he>=0?out[he+5]:0, he>=0?out[he+6]:0, he>=0?out[he+7]:0);
        if (he >= 0) { char dbg[161]; int dn = total - he; if (dn > 160) dn = 160; for (int i=0;i<dn;i++) dbg[i]=out[he+i]; dbg[dn]=0; klog("tls: bodytxt=[%s]", dbg); }
    }
    net_tcp_close();
    if (total <= 0) {
        ksnprintf(err, errlen, "TLS read error %d", br_ssl_engine_last_error(&tls_cc.eng));
        return -1;
    }
    return total;
}

static int net_http_get_raw(const char *url, char *out, int max, char *err, int errlen)
{
    if (!nic_ok) { ksnprintf(err, errlen, "no e1000 NIC"); return -1; }
    if (!strncmp(url, "https://", 8)) return net_https_get(url, out, max, err, errlen);
    tls_mode = 0;
    if (!mmio) { ksnprintf(err, errlen, "net not initialised"); return -1; }
    char host[80], path[640]; int port = 0;
    url_split(url, host, sizeof(host), path, sizeof(path), &port);
    if (!host[0]) { ksnprintf(err, errlen, "empty host"); return -1; }

    klog("net: http url=%s", url);
    uint32_t ip = 0;
    int r = parse_ip_literal(host, &ip);
    if (r != 0 && !strcmp(host, "m.baidu.com")) {
        ip = 0xB63DC9F4u;              /* wap.n.shifen.com edge for WAP search */
        r = 0;
    }
    if (r != 0) {
        int src = 0;
        r = net_resolve_ex(host, &ip, &src) == 0 ? 0 : -3;
        klog("net: resolve %s -> rc=%d src=%d ip=%x", host, r, src, (unsigned)ip);
        if (r < 0) { ksnprintf(err, errlen, "DNS failed for %s", host); return r; }
    }
    if (tcp_connect(ip, (uint16_t)(port ? port : 80)) < 0) {
        ksnprintf(err, errlen, "TCP connect failed");
        return -1;
    }

    char req[896];
    char hhost[80];
    if (port && port != 80) ksnprintf(hhost, sizeof(hhost), "%s:%d", host, port); else strcpy(hhost, host);
    /* Baidu's HTTP virtual host answers the normal Chrome UA with the
       real page; the tiny Omerata UA gets a redirect/verification stub. */
    const char *ua = strstr(hhost, "baidu.com")
        ? ((strstr(path, "/from=0/s?") || strstr(path, "/s?word="))
            ? "baiduboxapp/13.30.0.10"
            : "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36")
        : "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";
    klog("net: ua=[%s]", ua);
    if (!strcmp(hhost, "m.baidu.com") &&
        (strstr(path, "/from=0/s?") || strstr(path, "/s?word=") || strstr(path, "/s?wd=")))
        ksnprintf(req, sizeof(req),
             "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: %s\r\nConnection: close\r\n\r\n",
             path, hhost, ua);
    else
        ksnprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\n"
             "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8\r\n"
             "Accept-Language: zh-CN,zh;q=0.9,en;q=0.8\r\nAccept-Encoding: gzip\r\nConnection: close\r\n\r\n",
             path, hhost, ua);
    req_add_cookie(req, sizeof(req));
    int rl = (int)strlen(req);
    http_out = out; http_cap = max; http_len = 0; tcp_fin = 0;
    klog("net: tcp connected, sending %u bytes", (unsigned)rl);
    tcp_send(0x18, (const uint8_t *)req, rl);   /* PSH|ACK */

    uint32_t t0 = timer_uptime_ms();
    while (!tcp_fin && http_len < max && timer_uptime_ms() - t0 < (max > 100000 ? 40000u : 10000u)) net_poll();
    klog("net: done fin=%d len=%d", tcp_fin, http_len);
    if (http_len <= 0) { ksnprintf(err, errlen, "no HTTP response"); return -1; }
    out[http_len < max ? http_len : max - 1] = 0;
    { char dbg[161]; int dn = http_len < 160 ? http_len : 160; for (int i=0;i<dn;i++) dbg[i]=out[i]; dbg[dn]=0; klog("net: resp=[%s]", dbg); }
    {
        klog("net: head %x %x %x %x %x %x %x %x len=%d",
             (unsigned char)out[0], (unsigned char)out[1], (unsigned char)out[2], (unsigned char)out[3],
             (unsigned char)out[4], (unsigned char)out[5], (unsigned char)out[6], (unsigned char)out[7],
             http_len);
    }
    (void)ip4;
    return http_len;
}

const char *net_last_error(void) { return last_err; }
