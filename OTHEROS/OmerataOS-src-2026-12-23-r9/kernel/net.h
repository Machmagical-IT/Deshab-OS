#ifndef NET_H
#define NET_H
#include "kstd.h"

int  net_init(void);
int  net_ready(void);
void net_mac(uint8_t out[6]);
/* blocking HTTP GET; returns body length or <0 on error, err filled */
void net_set_cookie_header(const char *c);
int  net_http_get(const char *url, char *out, int max,
                  char *err, int errlen);
const char *net_last_error(void);

/* content decoding (chunked framing + gzip via the Rust module) */
typedef struct {
    uint32_t requests;      /* responses that passed through the decoder   */
    uint32_t gzip_ok;       /* Content-Encoding: gzip bodies inflated      */
    uint32_t gzip_fail;     /* gzip bodies that failed to inflate          */
    uint32_t chunked_ok;    /* Transfer-Encoding: chunked bodies stripped  */
    uint32_t raw_bytes;     /* body bytes as they arrived on the wire      */
    uint32_t plain_bytes;   /* body bytes handed to callers after decoding */
} net_decode_stats_t;
void net_decode_stats(net_decode_stats_t *st);
int  net_decode_selftest(void);

/* NIC status, ICMP echo and host lookup for shell tools */
typedef struct {
    int ready;
    uint8_t mac[6];
    uint32_t ip, mask, gw, dns;
    int dhcp;                 /* 0 static/unbound, 1 bound, 2 released     */
    uint32_t dhcp_server;
    uint32_t lease_s, t1_s, t2_s, lease_age_s, lease_remaining_s;
    int renew_stage;          /* 0 idle, 1 T1 renew, 2 T2 rebind, 3 acquire */
    uint32_t renew_ok, renew_fail, expired;
    int persisted;            /* lease file active on disk                  */
    uint32_t rx_frames, tx_frames, rx_bytes, tx_bytes;
    uint32_t arp_entries, arp_hits, arp_misses, arp_learned;
    uint32_t dns_cache_entries, dns_hits, dns_queries, hosts_hits;
} net_info_t;
void net_info(net_info_t *st);

/* ARP cache and hosts/DNS resolution helpers */
typedef struct {
    uint32_t ip;
    uint8_t  mac[6];
    uint32_t age_s;
} net_arp_entry_t;
int  net_arp_list(net_arp_entry_t *out, int max);
int  net_arp_set(uint32_t ip, const uint8_t mac[6]);
void net_arp_flush(void);
/* source: 1 literal, 2 /etc/hosts, 3 DNS cache, 4 DNS query */
int  net_resolve_ex(const char *host, uint32_t *ip, int *source);
int  net_resolve(const char *host, uint32_t *ip);
int  net_parse_ip(const char *s, uint32_t *out);
int  net_set_config(uint32_t ip, uint32_t mask, uint32_t gw, uint32_t dns);
int  net_dhcp(int timeout_ms);
int  net_dhcp_boot(int timeout_ms);
void net_dhcp_tick(void);
int  net_dhcp_release(void);
int  net_dhcp_selftest(void);
int  net_dhcp_lease_selftest(void);
int  net_ping(uint32_t dst_ip, int timeout_ms, uint32_t *rtt_ms, int *ttl, int *bytes);

/* streaming TLS transport (port 443); reliable TCP: retransmit / RST / window */
int  net_tcp_open(const char *host, int port);
int  net_tcp_write(const void *data, int len);
int  net_tcp_read(void *data, int max, int timeout_ms);
void net_tcp_close(void);

/* Socket snapshot for `ss` and /proc/tcp. state: 0 closed, 1 syn_sent,
   2 established, 3 fin_wait, 4 reset. Counters are cumulative since boot. */
typedef struct {
    uint32_t state;
    uint32_t local_ip, peer_ip;
    uint16_t local_port, peer_port;
    uint32_t snd_una, snd_nxt, rcv_nxt;
    uint16_t peer_win, peer_mss;
    uint32_t rto_ms;
    uint32_t inflight, queued;          /* unacked bytes / queued segments */
    uint32_t retrans, syn_retries, fast_retrans, timeouts, dup_acks;
    uint32_t rst_rx, rst_tx, dropped;
    uint32_t bytes_sent, bytes_acked, bytes_recv;
    uint32_t open_ok, open_fail;
} net_tcp_info_t;
void net_tcp_info(net_tcp_info_t *t);

/* Debug: drop the next n fresh data segments on the wire (0..8) so the
   retransmit path can be exercised. Queued segments still retransmit. */
void net_tcp_drop_arm(int n);

/* Pure-logic self test of the reliability layer (scratch queue only). */
int  net_tcp_selftest(void);

#endif
