/* Kernel packet filter (r6).
 *
 * A tiny first-match rule table for IPv4 traffic.  Inbound packets are
 * checked in handle_ip() right after the header length is known (outbound in
 * ip_send_ex() before the packet is built), using the packet's protocol and
 * destination port as the match key.  ARP and DHCP keep working because the
 * default policy is allow in both directions until the user changes it. */
#include "kstd.h"
#include "fw.h"
#include "klog.h"
#include "ext4.h"

#define FW_CONF "/home/user/.fw.conf"

static fw_rule_t rules[FW_RULES];
static int fw_enabled = 1;
static int fw_def_in  = FW_ALLOW;
static int fw_def_out = FW_ALLOW;
static uint32_t st_in_pass, st_in_drop, st_out_pass, st_out_drop;

const char *fw_proto_name(uint8_t proto)
{
    if (proto == 1)  return "icmp";
    if (proto == 6)  return "tcp";
    if (proto == 17) return "udp";
    if (proto == 0)  return "any";
    return "?";
}

static int proto_from_name(const char *s)
{
    if (!strcmp(s, "any"))  return 0;
    if (!strcmp(s, "icmp")) return 1;
    if (!strcmp(s, "tcp"))  return 6;
    if (!strcmp(s, "udp"))  return 17;
    return -1;
}

static int fw_match_one(const fw_rule_t *r, uint8_t proto, uint16_t port)
{
    if (!r->used) return 0;
    if (r->proto && r->proto != proto) return 0;
    if (r->port && r->port != port) return 0;
    return 1;
}

/* pure evaluation: first matching rule wins, else the direction default.
   *hit receives the matched slot (or -1).  Returns 1 allow / 0 deny. */
static int fw_eval(const fw_rule_t *rs, int n, int def_in, int def_out,
                   int dir, uint8_t proto, uint16_t port, int *hit)
{
    for (int i = 0; i < n; i++) {
        if (fw_match_one(&rs[i], proto, port)) {
            if (hit) *hit = i;
            return rs[i].action ? 1 : 0;
        }
    }
    if (hit) *hit = -1;
    return (dir == FW_DIR_IN ? def_in : def_out) ? 1 : 0;
}

void fw_init(void)
{
    memset(rules, 0, sizeof(rules));
    fw_enabled = 1;
    fw_def_in  = FW_ALLOW;
    fw_def_out = FW_ALLOW;
    st_in_pass = st_in_drop = st_out_pass = st_out_drop = 0;
}

int fw_is_enabled(void) { return fw_enabled; }

int fw_allow(int dir, uint8_t proto, uint16_t port)
{
    int hit = -1;
    int ok;
    if (!fw_enabled) ok = 1;
    else ok = fw_eval(rules, FW_RULES, fw_def_in, fw_def_out, dir, proto, port, &hit);
    if (hit >= 0) rules[hit].hits++;
    if (dir == FW_DIR_IN) {
        if (ok) st_in_pass++;
        else {
            st_in_drop++;
            if (st_in_drop <= 3 || (st_in_drop & 127u) == 0)
                klog("fw: drop in proto=%s port=%u total=%u",
                     fw_proto_name(proto), (unsigned)port, (unsigned)st_in_drop);
        }
    } else {
        if (ok) st_out_pass++;
        else {
            st_out_drop++;
            if (st_out_drop <= 3 || (st_out_drop & 127u) == 0)
                klog("fw: drop out proto=%s port=%u total=%u",
                     fw_proto_name(proto), (unsigned)port, (unsigned)st_out_drop);
        }
    }
    return ok;
}

void fw_stats(fw_stats_t *st)
{
    st->enabled  = fw_enabled;
    st->def_in   = fw_def_in;
    st->def_out  = fw_def_out;
    st->in_pass  = st_in_pass;
    st->in_drop  = st_in_drop;
    st->out_pass = st_out_pass;
    st->out_drop = st_out_drop;
    int n = 0;
    for (int i = 0; i < FW_RULES; i++) if (rules[i].used) n++;
    st->nrules = n;
}

int fw_rule_get(int slot, fw_rule_t *out)
{
    if (slot < 0 || slot >= FW_RULES || !rules[slot].used) return -1;
    *out = rules[slot];
    return 0;
}

int fw_add(int action, uint8_t proto, uint16_t port)
{
    for (int i = 0; i < FW_RULES; i++) {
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

int fw_del(int slot)
{
    if (slot < 0 || slot >= FW_RULES || !rules[slot].used) return -1;
    memset(&rules[slot], 0, sizeof(rules[slot]));
    return 0;
}

void fw_flush(void)
{
    for (int i = 0; i < FW_RULES; i++) {
        rules[i].used = 0;
        rules[i].hits = 0;
    }
}

void fw_set_default(int dir, int allow)
{
    if (dir == FW_DIR_IN) fw_def_in = allow ? FW_ALLOW : FW_DENY;
    else                  fw_def_out = allow ? FW_ALLOW : FW_DENY;
}

void fw_set_enabled(int on) { fw_enabled = on ? 1 : 0; }

/* ------------------------------------------------------------ persistence */
static char fw_buf[1024];

void fw_save(void)
{
    int o = 0;
    fw_stats_t st;
    fw_stats(&st);
    ksnprintf(fw_buf, sizeof(fw_buf),
              "# OmerataOS firewall (rewritten by the fw command)\n"
              "enabled %d\n"
              "default in %s\n"
              "default out %s\n",
              st.enabled, st.def_in == FW_ALLOW ? "allow" : "deny",
              st.def_out == FW_ALLOW ? "allow" : "deny");
    o = (int)strlen(fw_buf);
    for (int i = 0; i < FW_RULES && o < (int)sizeof(fw_buf) - 40; i++) {
        if (!rules[i].used) continue;
        char one[40];
        ksnprintf(one, sizeof(one), "rule %s %s %u\n",
                  rules[i].action ? "allow" : "deny",
                  fw_proto_name(rules[i].proto), (unsigned)rules[i].port);
        int l = (int)strlen(one);
        memcpy(fw_buf + o, one, (size_t)l + 1);
        o += l;
    }
    if (fs_writefile(FW_CONF, fw_buf, (uint32_t)o) != 0)
        klog("fw: could not write %s", FW_CONF);
}

static char *skip_sp(char *p) { while (*p == ' ' || *p == '\t') p++; return p; }
static char *next_tok(char **pp)
{
    char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    if (!*p) { *pp = p; return (char *)0; }
    char *t = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    if (*p) { *p = 0; p++; }
    *pp = p;
    return t;
}

void fw_load(void)
{
    static char buf[1024];
    uint32_t n = 0;
    if (fs_readfile(FW_CONF, buf, sizeof(buf) - 1, &n) != 0) {
        klog("fw: no saved rules, default allow in/out");
        return;
    }
    buf[n] = 0;
    int loaded = 0;
    char *p = buf;
    while (*p) {
        char *nl = p;
        while (*nl && *nl != '\n') nl++;
        if (*nl == '\n') *nl++ = 0;
        char *lp = skip_sp(p);
        if (*lp && *lp != '#') {
            char *q = lp;
            char *t = next_tok(&q);
            if (t && !strcmp(t, "enabled")) {
                char *v = next_tok(&q);
                if (v) fw_enabled = atoi(v) ? 1 : 0;
            } else if (t && !strcmp(t, "default")) {
                char *d = next_tok(&q);
                char *v = next_tok(&q);
                if (d && v) {
                    int allow = !strcmp(v, "allow") ? FW_ALLOW : FW_DENY;
                    if (!strcmp(d, "in")) fw_set_default(FW_DIR_IN, allow);
                    else if (!strcmp(d, "out")) fw_set_default(FW_DIR_OUT, allow);
                }
            } else if (t && !strcmp(t, "rule")) {
                char *act = next_tok(&q);
                char *pr  = next_tok(&q);
                char *po  = next_tok(&q);
                if (act && pr && po) {
                    int action = !strcmp(act, "allow") ? FW_ALLOW : FW_DENY;
                    int proto  = proto_from_name(pr);
                    int port   = atoi(po);
                    if (proto >= 0 && port >= 0 && port <= 65535 &&
                        fw_add(action, (uint8_t)proto, (uint16_t)port) >= 0)
                        loaded++;
                }
            }
        }
        p = nl;
    }
    klog("fw: loaded %d rules (enabled=%d in=%s out=%s)", loaded, fw_enabled,
         fw_def_in ? "allow" : "deny", fw_def_out ? "allow" : "deny");
}

/* --------------------------------------------------------------- selftest */
int fw_selftest(void)
{
    fw_rule_t rs[3];
    memset(rs, 0, sizeof(rs));
    rs[0].used = 1; rs[0].action = FW_DENY;  rs[0].proto = 6;  rs[0].port = 80;
    rs[1].used = 1; rs[1].action = FW_ALLOW; rs[1].proto = 17; rs[1].port = 0;
    rs[2].used = 1; rs[2].action = FW_DENY;  rs[2].proto = 0;  rs[2].port = 0;
    int hit = -1;
    /* tcp/80 matches rule 0 -> deny, whatever the direction */
    if (fw_eval(rs, 3, FW_ALLOW, FW_ALLOW, FW_DIR_OUT, 6, 80, &hit) != 0 || hit != 0) return 0;
    if (fw_eval(rs, 3, FW_ALLOW, FW_ALLOW, FW_DIR_IN, 6, 80, &hit) != 0 || hit != 0) return 0;
    /* udp any port matches rule 1 -> allow */
    if (fw_eval(rs, 3, FW_DENY, FW_DENY, FW_DIR_OUT, 17, 53, &hit) != 1 || hit != 1) return 0;
    /* tcp/443 misses rule 0/1, hits catch-all rule 2 -> deny */
    if (fw_eval(rs, 3, FW_ALLOW, FW_ALLOW, FW_DIR_OUT, 6, 443, &hit) != 0 || hit != 2) return 0;
    /* with rule 2 removed the default policy decides */
    rs[2].used = 0;
    if (fw_eval(rs, 3, FW_ALLOW, FW_DENY, FW_DIR_IN, 1, 0, &hit) != 1 || hit != -1) return 0;
    if (fw_eval(rs, 3, FW_ALLOW, FW_DENY, FW_DIR_OUT, 6, 443, &hit) != 0 || hit != -1) return 0;
    /* port 0 only matches rules with port 0 (rule 1 udp any) */
    if (fw_eval(rs, 3, FW_ALLOW, FW_ALLOW, FW_DIR_IN, 6, 0, &hit) != 1 || hit != -1) return 0;
    return 1;
}