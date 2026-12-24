/* DKM kernel packet filter — native 64-bit port of OmerataOS fw.c rule engine.
 *
 * A first-match rule table for IPv4 traffic keyed by protocol + port.  This
 * driver is deliberately a pure policy evaluator: it owns the rule table and
 * counters, and exposes srv.net.fw.* services that DeshabOS's netman / net
 * stack can call on inbound (handle_ip) and outbound (ip_send_ex) paths.
 * ARP/DHCP keep working because the default policy is allow in both directions
 * until changed, and protocol 0 / port 0 act as wildcards.
 *
 * Exposes:
 *   srv.net.fw.eval(i32 dir, u8 proto, u16 port) -> i32    (1 allow / 0 deny)
 *   srv.net.fw.add(i32 action, u8 proto, u16 port) -> i32  (slot or -1)
 *   srv.net.fw.del(i32 slot) -> i32
 *   srv.net.fw.get(i32 slot, struct fw_rule *out) -> i32
 *   srv.net.fw.flush(void)
 *   srv.net.fw.default(i32 dir, i32 allow) -> void
 *   srv.net.fw.enable(i32 on) -> void
 *   srv.net.fw.stats(struct fw_stats *out) -> void
 *   srv.net.fw.selftest(void) -> i32                       (1 pass / 0 fail)
 */
#include "../dkm_shared.h"

#define FW_RULES  16
#define FW_DIR_IN  0
#define FW_DIR_OUT 1
#define FW_ALLOW   1
#define FW_DENY    0

struct fw_rule {
    u32 used;
    u32 action;      /* FW_ALLOW / FW_DENY */
    u8  proto;       /* 0 = any, 1 = icmp, 6 = tcp, 17 = udp */
    u16 port;        /* 0 = any */
    u64 hits;
};

struct fw_stats {
    u32 enabled;
    u32 def_in;
    u32 def_out;
    u32 nrules;
    u64 in_pass;
    u64 in_drop;
    u64 out_pass;
    u64 out_drop;
};

static const struct dkm_log_api *g_fw_log;
static const struct dkm_kernel_api *g_api;

static struct fw_rule rules[FW_RULES];
static int fw_enabled = 1;
static int fw_def_in  = FW_ALLOW;
static int fw_def_out = FW_ALLOW;
static u64 st_in_pass, st_in_drop, st_out_pass, st_out_drop;

static __attribute__((unused)) const char *fw_proto_name(u8 proto) {
    if (proto == 1)  return "icmp";
    if (proto == 6)  return "tcp";
    if (proto == 17) return "udp";
    if (proto == 0)  return "any";
    return "?";
}

static int fw_match_one(const struct fw_rule *r, u8 proto, u16 port) {
    if (!r->used) return 0;
    if (r->proto && r->proto != proto) return 0;
    if (r->port && r->port != port) return 0;
    return 1;
}

/* Pure evaluation: first matching rule wins, else the direction default.
 * hit receives the matched slot (or -1).  Returns 1 allow / 0 deny. */
static int fw_eval(const struct fw_rule *rs, int n, int def_in, int def_out,
                   int dir, u8 proto, u16 port, int *hit) {
    int i;
    for (i = 0; i < n; i++) {
        if (fw_match_one(&rs[i], proto, port)) {
            if (hit != NULL) *hit = i;
            return rs[i].action ? 1 : 0;
        }
    }
    if (hit != NULL) *hit = -1;
    return (dir == FW_DIR_IN ? def_in : def_out) ? 1 : 0;
}

static i32 srv_eval(i32 dir, u8 proto, u16 port) {
    int hit = -1;
    int ok;
    if (!fw_enabled)
        ok = 1;
    else
        ok = fw_eval(rules, FW_RULES, fw_def_in, fw_def_out, (int)dir, proto, port, &hit);
    if (hit >= 0)
        rules[hit].hits++;
    if (dir == FW_DIR_IN) {
        if (ok) st_in_pass++;
        else {
            st_in_drop++;
            if (st_in_drop <= 3 || (st_in_drop & 127u) == 0)
                if (g_fw_log != NULL) g_fw_log->warn("[fw] drop in");
        }
    } else {
        if (ok) st_out_pass++;
        else {
            st_out_drop++;
            if (st_out_drop <= 3 || (st_out_drop & 127u) == 0)
                if (g_fw_log != NULL) g_fw_log->warn("[fw] drop out");
        }
    }
    return ok ? 1 : 0;
}

static i32 srv_add(i32 action, u8 proto, u16 port) {
    int i;
    for (i = 0; i < FW_RULES; i++) {
        if (!rules[i].used) {
            rules[i].used   = 1;
            rules[i].action = action ? FW_ALLOW : FW_DENY;
            rules[i].proto  = proto;
            rules[i].port   = port;
            rules[i].hits   = 0;
            return i;
        }
    }
    return -1;
}

static i32 srv_del(i32 slot) {
    if (slot < 0 || slot >= FW_RULES || !rules[slot].used)
        return -1;
    rules[slot].used = 0;
    rules[slot].hits = 0;
    rules[slot].proto = 0;
    rules[slot].port = 0;
    rules[slot].action = 0;
    return 0;
}

static i32 srv_get(i32 slot, struct fw_rule *out) {
    if (out == NULL || slot < 0 || slot >= FW_RULES || !rules[slot].used)
        return -1;
    *out = rules[slot];
    return 0;
}

static void srv_flush(void) {
    int i;
    for (i = 0; i < FW_RULES; i++) {
        rules[i].used = 0;
        rules[i].hits = 0;
        rules[i].proto = 0;
        rules[i].port = 0;
        rules[i].action = 0;
    }
}

static void srv_set_default(i32 dir, i32 allow) {
    if (dir == FW_DIR_IN) fw_def_in = allow ? FW_ALLOW : FW_DENY;
    else                  fw_def_out = allow ? FW_ALLOW : FW_DENY;
}

static void srv_set_enabled(i32 on) {
    fw_enabled = on ? 1 : 0;
}

static void srv_stats(struct fw_stats *st) {
    int i, n = 0;
    if (st == NULL)
        return;
    st->enabled  = (u32)fw_enabled;
    st->def_in   = (u32)fw_def_in;
    st->def_out  = (u32)fw_def_out;
    st->in_pass  = st_in_pass;
    st->in_drop  = st_in_drop;
    st->out_pass = st_out_pass;
    st->out_drop = st_out_drop;
    for (i = 0; i < FW_RULES; i++) if (rules[i].used) n++;
    st->nrules = (u32)n;
}

static i32 srv_selftest(void) {
    struct fw_rule rs[3];
    int hit = -1;
    int i;
    for (i = 0; i < 3; i++) {
        rs[i].used = 0; rs[i].action = 0; rs[i].proto = 0;
        rs[i].port = 0; rs[i].hits = 0;
    }
    rs[0].used = 1; rs[0].action = FW_DENY;  rs[0].proto = 6;  rs[0].port = 80;
    rs[1].used = 1; rs[1].action = FW_ALLOW; rs[1].proto = 17; rs[1].port = 0;
    rs[2].used = 1; rs[2].action = FW_DENY;  rs[2].proto = 0;  rs[2].port = 0;

    /* tcp/80 matches rule 0 -> deny, whatever the direction */
    if (fw_eval(rs, 3, FW_ALLOW, FW_ALLOW, FW_DIR_OUT, 6, 80, &hit) != 0 || hit != 0) return 0;
    if (fw_eval(rs, 3, FW_ALLOW, FW_ALLOW, FW_DIR_IN,  6, 80, &hit) != 0 || hit != 0) return 0;
    /* udp any port matches rule 1 -> allow */
    if (fw_eval(rs, 3, FW_DENY, FW_DENY, FW_DIR_OUT, 17, 53, &hit) != 1 || hit != 1) return 0;
    /* tcp/443 misses rule 0/1, hits catch-all rule 2 -> deny */
    if (fw_eval(rs, 3, FW_ALLOW, FW_ALLOW, FW_DIR_OUT, 6, 443, &hit) != 0 || hit != 2) return 0;
    /* with rule 2 removed the default policy decides */
    rs[2].used = 0;
    if (fw_eval(rs, 3, FW_ALLOW, FW_DENY, FW_DIR_IN,  1, 0, &hit) != 1 || hit != -1) return 0;
    if (fw_eval(rs, 3, FW_ALLOW, FW_DENY, FW_DIR_OUT, 6, 443, &hit) != 0 || hit != -1) return 0;
    /* port 0 only matches rules with port 0 (rule 1 udp any) */
    if (fw_eval(rs, 3, FW_ALLOW, FW_ALLOW, FW_DIR_IN, 6, 0, &hit) != 1 || hit != -1) return 0;
    return 1;
}

static const char *const g_provides[] = { "net.fw" };

__attribute__((visibility("default")))
const struct dkm_driver_desc driver_desc = {
    .magic = DKM_DRIVER_MAGIC,
    .abi_version = DKM_ABI_VERSION,
    .desc_size = sizeof(struct dkm_driver_desc),
    .name = "fw",
    .version = "0.1.0",
    .vendor = "Deshab",
    .driver_class = DKM_CLASS_NET,
    .stage = 3,
    .flags = DKM_F_NO_UNLOAD | DKM_F_STRONG_RECOVERY,
    .priority = 40,
    .depends = NULL,
    .depends_count = 0,
    .provides = g_provides,
    .provides_count = 1,
    .min_kernel_abi = 1,
    .feature_bits = 0,
    .reserved0 = 0,
    .reserved1 = 0,
};

__attribute__((visibility("default")))
int driver_init(const struct dkm_kernel_api *api, struct dkm_driver_handle *handle) {
    int i;
    (void)handle;
    g_api = api;
    g_fw_log = (api != NULL) ? api->log : NULL;
    for (i = 0; i < FW_RULES; i++) {
        rules[i].used = 0; rules[i].action = 0; rules[i].proto = 0;
        rules[i].port = 0; rules[i].hits = 0;
    }
    fw_enabled = 1;
    fw_def_in = FW_ALLOW;
    fw_def_out = FW_ALLOW;
    st_in_pass = st_in_drop = st_out_pass = st_out_drop = 0;

    if (api == NULL || api->bus == NULL || api->bus->register_service == NULL) {
        if (g_fw_log != NULL) g_fw_log->error("[fw] bus unavailable");
        return -1;
    }
    if (api->bus->register_service("srv.net.fw.eval", 1, (void *)srv_eval) != 0 ||
        api->bus->register_service("srv.net.fw.add", 1, (void *)srv_add) != 0 ||
        api->bus->register_service("srv.net.fw.del", 1, (void *)srv_del) != 0 ||
        api->bus->register_service("srv.net.fw.get", 1, (void *)srv_get) != 0 ||
        api->bus->register_service("srv.net.fw.flush", 1, (void *)srv_flush) != 0 ||
        api->bus->register_service("srv.net.fw.default", 1, (void *)srv_set_default) != 0 ||
        api->bus->register_service("srv.net.fw.enable", 1, (void *)srv_set_enabled) != 0 ||
        api->bus->register_service("srv.net.fw.stats", 1, (void *)srv_stats) != 0 ||
        api->bus->register_service("srv.net.fw.selftest", 1, (void *)srv_selftest) != 0) {
        if (g_fw_log != NULL) g_fw_log->error("[fw] register service failed");
        return -1;
    }
    if (g_fw_log != NULL) g_fw_log->info("[fw] ready: 16-slot first-match packet filter");
    return 0;
}

__attribute__((visibility("default")))
int driver_exit(struct dkm_driver_handle *handle) {
    (void)handle;
    if (g_api != NULL && g_api->bus != NULL && g_api->bus->unregister_service != NULL) {
        g_api->bus->unregister_service("srv.net.fw.eval");
        g_api->bus->unregister_service("srv.net.fw.add");
        g_api->bus->unregister_service("srv.net.fw.del");
        g_api->bus->unregister_service("srv.net.fw.get");
        g_api->bus->unregister_service("srv.net.fw.flush");
        g_api->bus->unregister_service("srv.net.fw.default");
        g_api->bus->unregister_service("srv.net.fw.enable");
        g_api->bus->unregister_service("srv.net.fw.stats");
        g_api->bus->unregister_service("srv.net.fw.selftest");
    }
    return 0;
}
