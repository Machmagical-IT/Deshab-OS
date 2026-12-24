/* Virtual file systems above ext4.
 *
 * /proc  mirrors kernel state as readable text so any tool (the shell, Files,
 *        or a ring3 app through the fs API) can inspect the machine without a
 *        dedicated ioctl.  /dev provides the usual character sinks and sources.
 * Neither tree touches the disk: everything is synthesised on read. */
#include "vfs.h"
#include "sched.h"
#include "timer.h"
#include "irq.h"
#include "klog.h"
#include "net.h"
#include "rustmod.h"
#include "fw.h"
#include "cron.h"
#include "ksec.h"

#define PROC_ROOT    "/proc"
#define DEV_ROOT     "/dev"

static const char *proc_files[] = {
    "meminfo", "cpuinfo", "uptime", "version", "ps", "mounts",
    "interrupts", "stat", "loadavg", "kmsg", "netstat", "netdev", "arp", "tcp",
    "fw", "cron", "heap", "sec"
};
#define PROC_N 18
static const char *dev_files[]  = { "null", "zero", "random", "tty", "console" };

/* 1 = virtual dir, 2 = virtual file, 3 = virtual dir but missing child,
   0 = not ours */
static int vfs_lookup(const char *path, int *dir_id, int *leaf)
{
    if (!strcmp(path, PROC_ROOT)) { *dir_id = 1; *leaf = -1; return 1; }
    if (!strcmp(path, DEV_ROOT))  { *dir_id = 2; *leaf = -1; return 1; }

    if (!strncmp(path, "/proc/", 6)) {
        *dir_id = 1;
        const char *nm = path + 6;
        for (int i = 0; i < PROC_N; i++) if (!strcmp(nm, proc_files[i])) { *leaf = i; return 2; }
        return 3;
    }
    if (!strncmp(path, "/dev/", 5)) {
        *dir_id = 2;
        const char *nm = path + 5;
        for (int i = 0; i < 5; i++) if (!strcmp(nm, dev_files[i])) { *leaf = i; return 2; }
        return 3;
    }
    return 0;
}

static int title(const char *dir, int leaf, void *buf, uint32_t max)
{
    (void)leaf;
    ksnprintf((char *)buf, max, "%s: a virtual file system\n", dir);
    return (int)strlen((char *)buf);
}

/* ---- /proc generators ---------------------------------------------------- */
static int gen_meminfo(char *o, uint32_t max)
{
    extern uint32_t g_ram_bytes;
    uint32_t heap = heap_used_bytes() / 1024u;
    uint32_t total = g_ram_bytes / 1024u;
    ksnprintf(o, max,
        "MemTotal:  %u kB\n"
        "MemFree:   %u kB\n"
        "HeapUsed:  %u kB\n"
        "HeapCap:   %u kB\n"
        "Tasks:     %d\n"
        "Switches:  %d\n"
        "IRQtotal:  %u\n",
        total, total > heap ? total - heap : 0u, heap, heap_capacity_bytes() / 1024u,
        sched_task_count(), sched_total_switches(), irq_total());
    return (int)strlen(o);
}

static int gen_cpuinfo(char *o, uint32_t max)
{
    ksnprintf(o, max,
        "processor : 0\n"
        "vendor_id : Omerata Virtual CPU\n"
        "mode      : protected mode, 32-bit, paging on\n"
        "features  : fpu tsc msr pae cx8 apic pge cmov pat clflush mmx fxsr sse sse2\n"
        "smp       : 1 cpu online\n"
        "cache     : 32 KiB L1 / 512 KiB L2\n");
    return (int)strlen(o);
}

static int gen_uptime(char *o, uint32_t max)
{
    uint32_t ms = timer_uptime_ms();
    ksnprintf(o, max, "%u.%02u s\n", ms / 1000u, (ms % 1000u) / 10u);
    return (int)strlen(o);
}

static int gen_version(char *o, uint32_t max)
{
    char ver[80];
    rustmod_version(ver, sizeof(ver));
    ksnprintf(o, max,
        "OmerataOS Preview Build\n"
        "kernel  : C / i386 + Rust no_std, multitasking, ext4\n"
        "api     : OMERATA-API-9\n"
        "shell   : omerata-sh 1.4\n"
        "rust    : %s\n", ver);
    return (int)strlen(o);
}

static int gen_ps(char *o, uint32_t max)
{
    int n = 0;
    ksnprintf(o, max, " PID NAME             STATE   TICKS SLICES\n");
    n = (int)strlen(o);
    int pid; const char *name; int st; uint32_t ticks, slices;
    for (int i = 0; sched_task_ps(i, &pid, &name, &st, &ticks, &slices) && n < (int)max - 64; i++) {
        const char *sn = st == 1 ? "ready" : st == 2 ? "running" : st == 3 ? "zombie" : st == 4 ? "idle" : "?";
        ksnprintf(o + n, (uint32_t)((int)max - n), " %3d %-16s %-7s %5u %6u\n", pid, name, sn, ticks, slices);
        n = (int)strlen(o);
    }
    return n;
}

static int gen_mounts(char *o, uint32_t max)
{
    ksnprintf(o, max,
        "/dev/ata0   /      ext4   rw,relatime\n"
        "proc        /proc  procfs rw\n"
        "devfs       /dev   devfs  rw\n");
    return (int)strlen(o);
}

static int gen_interrupts(char *o, uint32_t max)
{
    static const char *nm[16] = {
        "timer", "keyboard", "cascade", "serial0", "serial1", "sound",
        "floppy", "lpt", "rtc", "acpi", "reserved", "reserved",
        "mouse", "fpu", "ata0", "ata1"
    };
    ksnprintf(o, max, "           CPU0\n");
    int n = (int)strlen(o);
    if (irq_count(16)) {
        ksnprintf(o + n, (uint32_t)((int)max - n), "LOC:  %-9s %10u\n", "apic-ipi", irq_count(16));
        n = (int)strlen(o);
    }
    for (int i = 0; i < 16; i++) {
        uint32_t c = irq_count(i);
        if (!c && i != 0 && i != 1 && i != 12 && i != 14) continue;
        ksnprintf(o + n, (uint32_t)((int)max - n), "%3d:  %-9s %10u\n", i, nm[i], c);
        n = (int)strlen(o);
    }
    ksnprintf(o + n, (uint32_t)((int)max - n), "ERR:  %10u\n", 0u);
    return (int)strlen(o);
}

static int gen_stat(char *o, uint32_t max)
{
    uint32_t ms = timer_uptime_ms();
    ksnprintf(o, max,
        "cpu  %u 0 0 0\n"
        "intr %u\n"
        "ctxt %d\n"
        "running %d\n"
        "uptime %u\n",
        ms / 10u, irq_total(), sched_total_switches(),
        sched_task_count(), ms / 1000u);
    return (int)strlen(o);
}

static int gen_loadavg(char *o, uint32_t max)
{
    int tasks = sched_task_count();
    ksnprintf(o, max, "0.00 0.00 0.00 %d/%d\n", tasks, TASK_MAX);
    return (int)strlen(o);
}

static int gen_kmsg(char *o, uint32_t max)
{
    return klog_read(o, (int)max);
}

static int gen_netstat(char *o, uint32_t max)
{
    net_decode_stats_t st;
    net_decode_stats(&st);
    char ver[80];
    rustmod_version(ver, sizeof(ver));
    int saved = (int)st.plain_bytes - (int)st.raw_bytes;  /* wire bytes saved by gzip */
    ksnprintf(o, max,
        "requests:    %u\n"
        "gzip_ok:     %u\n"
        "gzip_fail:   %u\n"
        "chunked_ok:  %u\n"
        "raw_bytes:   %u\n"
        "plain_bytes: %u\n"
        "saved_bytes: %d\n"
        "module:      %s\n",
        (unsigned)st.requests, (unsigned)st.gzip_ok, (unsigned)st.gzip_fail,
        (unsigned)st.chunked_ok, (unsigned)st.raw_bytes, (unsigned)st.plain_bytes,
        saved, ver);
    return (int)strlen(o);
}

static int gen_netdev(char *o, uint32_t max)
{
    net_info_t ni;
    net_info(&ni);
    ksnprintf(o, max,
        "arp_entries: %u\n"
        "arp_hits:    %u\n"
        "arp_misses:  %u\n"
        "arp_learned: %u\n"
        "dns_cache:   %u\n"
        "dns_hits:    %u\n"
        "dns_queries: %u\n"
        "hosts_hits:  %u\n"
        "iface:       eth0 (e1000)\n"
        "ready:       %d\n"
        "mac:         %02x:%02x:%02x:%02x:%02x:%02x\n"
        "ip:          %u.%u.%u.%u\n"
        "netmask:     %u.%u.%u.%u\n"
        "gateway:     %u.%u.%u.%u\n"
        "dns:         %u.%u.%u.%u\n"
        "dhcp:        %d\n"
        "dhcp_server: %u.%u.%u.%u\n"
        "lease_s:     %u\n"
        "t1_s:        %u\n"
        "t2_s:        %u\n"
        "lease_age_s: %u\n"
        "lease_remaining_s: %u\n"
        "renew_stage: %d\n"
        "renew_ok:    %u\n"
        "renew_fail:  %u\n"
        "expired:     %u\n"
        "persisted:   %d\n"
        "rx_frames:   %u\n"
        "tx_frames:   %u\n"
        "rx_bytes:    %u\n"
        "tx_bytes:    %u\n",
        (unsigned)ni.arp_entries, (unsigned)ni.arp_hits,
        (unsigned)ni.arp_misses, (unsigned)ni.arp_learned,
        (unsigned)ni.dns_cache_entries, (unsigned)ni.dns_hits,
        (unsigned)ni.dns_queries, (unsigned)ni.hosts_hits,
        ni.ready, ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5],
        (ni.ip >> 24) & 255u, (ni.ip >> 16) & 255u, (ni.ip >> 8) & 255u, ni.ip & 255u,
        (ni.mask >> 24) & 255u, (ni.mask >> 16) & 255u, (ni.mask >> 8) & 255u, ni.mask & 255u,
        (ni.gw >> 24) & 255u, (ni.gw >> 16) & 255u, (ni.gw >> 8) & 255u, ni.gw & 255u,
        (ni.dns >> 24) & 255u, (ni.dns >> 16) & 255u, (ni.dns >> 8) & 255u, ni.dns & 255u,
        ni.dhcp,
        (ni.dhcp_server >> 24) & 255u, (ni.dhcp_server >> 16) & 255u, (ni.dhcp_server >> 8) & 255u, ni.dhcp_server & 255u,
        (unsigned)ni.lease_s, (unsigned)ni.t1_s, (unsigned)ni.t2_s,
        (unsigned)ni.lease_age_s, (unsigned)ni.lease_remaining_s,
        ni.renew_stage, (unsigned)ni.renew_ok, (unsigned)ni.renew_fail,
        (unsigned)ni.expired, ni.persisted,
        (unsigned)ni.rx_frames, (unsigned)ni.tx_frames,
        (unsigned)ni.rx_bytes, (unsigned)ni.tx_bytes);
    return (int)strlen(o);
}

static int gen_arp(char *o, uint32_t max)
{
    net_arp_entry_t e[16];
    int n = net_arp_list(e, 16);
    int p = 0;
    ksnprintf(o, max, "ip              mac                age_s\n");
    p = (int)strlen(o);
    for (int i = 0; i < n; i++) {
        if ((uint32_t)p + 64 >= max) break;
        ksnprintf(o + p, max - (uint32_t)p,
            "%u.%u.%u.%u    %02x:%02x:%02x:%02x:%02x:%02x    %u\n",
            (e[i].ip >> 24) & 255u, (e[i].ip >> 16) & 255u,
            (e[i].ip >> 8) & 255u, e[i].ip & 255u,
            e[i].mac[0], e[i].mac[1], e[i].mac[2], e[i].mac[3], e[i].mac[4], e[i].mac[5],
            (unsigned)e[i].age_s);
        p = (int)strlen(o);
    }
    return p;
}

static int gen_tcp(char *o, uint32_t max)
{
    net_tcp_info_t t;
    net_tcp_info(&t);
    static const char *st[] = { "closed", "syn_sent", "established", "fin_wait", "reset" };
    ksnprintf(o, max,
        "state: %s\n"
        "local: %u.%u.%u.%u:%u\n"
        "peer: %u.%u.%u.%u:%u\n"
        "snd_una: %x\nsnd_nxt: %x\nrcv_nxt: %x\n"
        "peer_win: %u\npeer_mss: %u\nrto_ms: %u\n"
        "inflight: %u\nqueued: %u\n"
        "retrans: %u\nsyn_retries: %u\nfast_retrans: %u\ntimeouts: %u\ndup_acks: %u\n"
        "rst_rx: %u\nrst_tx: %u\ndropped: %u\n"
        "bytes_sent: %u\nbytes_acked: %u\nbytes_recv: %u\n"
        "open_ok: %u\nopen_fail: %u\n",
        st[t.state < 5 ? t.state : 0],
        (t.local_ip >> 24) & 255u, (t.local_ip >> 16) & 255u, (t.local_ip >> 8) & 255u, t.local_ip & 255u, (unsigned)t.local_port,
        (t.peer_ip >> 24) & 255u, (t.peer_ip >> 16) & 255u, (t.peer_ip >> 8) & 255u, t.peer_ip & 255u, (unsigned)t.peer_port,
        (unsigned)t.snd_una, (unsigned)t.snd_nxt, (unsigned)t.rcv_nxt,
        (unsigned)t.peer_win, (unsigned)t.peer_mss, (unsigned)t.rto_ms,
        (unsigned)t.inflight, (unsigned)t.queued,
        (unsigned)t.retrans, (unsigned)t.syn_retries, (unsigned)t.fast_retrans, (unsigned)t.timeouts, (unsigned)t.dup_acks,
        (unsigned)t.rst_rx, (unsigned)t.rst_tx, (unsigned)t.dropped,
        (unsigned)t.bytes_sent, (unsigned)t.bytes_acked, (unsigned)t.bytes_recv,
        (unsigned)t.open_ok, (unsigned)t.open_fail);
    return (int)strlen(o);
}

static int gen_fw(char *o, uint32_t max)
{
    fw_stats_t st;
    fw_stats(&st);
    ksnprintf(o, max,
        "enabled: %d\n"
        "default_in: %s\n"
        "default_out: %s\n"
        "in_pass: %u\nin_drop: %u\nout_pass: %u\nout_drop: %u\n"
        "rules: %d\n",
        st.enabled, st.def_in ? "allow" : "deny", st.def_out ? "allow" : "deny",
        (unsigned)st.in_pass, (unsigned)st.in_drop,
        (unsigned)st.out_pass, (unsigned)st.out_drop, st.nrules);
    int n = (int)strlen(o);
    for (int i = 0; i < FW_RULES; i++) {
        fw_rule_t r;
        if (fw_rule_get(i, &r) != 0) continue;
        if ((uint32_t)n > max - 48) break;
        ksnprintf(o + n, max - (uint32_t)n, "r%d: %s %s %u hits=%u\n", i + 1,
                  r.action ? "allow" : "deny", fw_proto_name(r.proto),
                  (unsigned)r.port, (unsigned)r.hits);
        n = (int)strlen(o);
    }
    return n;
}

static int gen_cron(char *o, uint32_t max)
{
    cron_stats_t st;
    cron_stats(&st);
    ksnprintf(o, max,
        "enabled: %d\n"
        "jobs: %d\n"
        "bad_lines: %d\n"
        "runs: %u\n"
        "last_job: %d\n"
        "last_time: %s\n"
        "last_cmd: %s\n",
        st.enabled, st.loaded, st.bad_lines, (unsigned)st.runs, st.last_job,
        st.last_time, st.last_cmd);
    int n = (int)strlen(o);
    for (int i = 0; i < CRON_JOBS; i++) {
        char jb[160];
        if (cron_format_job(i, jb, (int)sizeof(jb)) != 0) continue;
        if ((uint32_t)n > max - 170) break;
        ksnprintf(o + n, max - (uint32_t)n, "job%d: %s\n", i + 1, jb);
        n = (int)strlen(o);
    }
    return n;
}

/* ---- /dev behaviour ------------------------------------------------------ */
static int gen_dev(int leaf, void *buf, uint32_t max)
{
    uint8_t *b = (uint8_t *)buf;
    switch (leaf) {
    case 0:                       /* null: always EOF */
        return 0;
    case 1: {                     /* zero */
        uint32_t n = max > 256 ? 256 : max;
        memset(b, 0, n);
        return (int)n;
    }
    case 2: {                     /* random: printable, LCG driven */
        static uint32_t s = 0x9E3779B9u;
        uint32_t n = max > 256 ? 256 : max;
        for (uint32_t i = 0; i < n; i++) {
            s = s * 1103515245u + 12345u;
            b[i] = (uint8_t)('!' + ((s >> 16) % 94));
        }
        b[n ? n - 1 : 0] = '\n';
        return (int)n;
    }
    default:                      /* tty / console: nothing to read yet */
        return 0;
    }
}

/* ---- public ------------------------------------------------------------- */
int vfs_stat(const char *path, fs_node_t *node)
{
    int dir_id = 0, leaf = -1;
    int k = vfs_lookup(path, &dir_id, &leaf);
    if (!k) return 0;
    if (k == 3) return -1;

    memset(node, 0, sizeof(*node));
    node->uid = 1000; node->gid = 1000;
    if (leaf < 0) { node->type = FS_TYPE_DIR; node->mode = 0x41ED; return 1; }
    node->type = FS_TYPE_FILE;
    node->mode = 0x81A4;
    node->size = (leaf == 9) ? klog_bytes() :
                 (leaf == 11 || leaf == 12 || leaf >= 14) ? 1024 :
                 (leaf == 13) ? 512 : 64;
    if (node->size > 16u * 1024u) node->size = 16u * 1024u;
    node->links = 1;
    node->mtime = timer_uptime_s();
    return 1;
}

/* r7: heap guard state and the kernel security audit counters. */
static int gen_heap(char *o, uint32_t max)
{
    heap_stats_t st;
    heap_stats(&st);
    int ok = (st.corrupt == 0 && st.guard_bad == 0 && st.list_bad == 0 &&
              st.free_list == st.free_blocks);
    ksnprintf(o, max,
        "arena1_bytes: %u\narena1_used: %u\narena2_bytes: %u\narena2_used: %u\n"
        "blocks: %u\nused_blocks: %u\nfree_blocks: %u\nfree_list: %u\n"
        "used_bytes: %u\nfree_bytes: %u\n"
        "header_corrupt: %u\nguard_corrupt: %u\nlist_bad: %u\n"
        "guard_hits: %u\ndouble_free: %u\nbad_free: %u\n"
        "status: %s\n",
        (unsigned)st.arena1_bytes, (unsigned)st.arena1_used,
        (unsigned)st.arena2_bytes, (unsigned)st.arena2_used,
        (unsigned)st.blocks, (unsigned)st.used_blocks, (unsigned)st.free_blocks,
        (unsigned)st.free_list, (unsigned)st.used_bytes, (unsigned)st.free_bytes,
        (unsigned)st.corrupt, (unsigned)st.guard_bad, (unsigned)st.list_bad,
        (unsigned)sec_get(SEC_EV_HEAP_OVF), (unsigned)sec_get(SEC_EV_HEAP_DFREE),
        (unsigned)sec_get(SEC_EV_HEAP_BADFREE),
        ok ? "ok" : "corrupt");
    return (int)strlen(o);
}

static int gen_sec(char *o, uint32_t max)
{
    return sec_format(o, (int)max);
}

int vfs_read(const char *path, void *buf, uint32_t max, uint32_t *out_size)
{
    int dir_id = 0, leaf = -1;
    int k = vfs_lookup(path, &dir_id, &leaf);
    if (!k) return 0;
    if (k == 3) return -1;

    int n = 0;
    if (leaf < 0) {
        n = title(dir_id == 1 ? PROC_ROOT : DEV_ROOT, leaf, buf, max);
    } else if (dir_id == 1) {
        switch (leaf) {
        case 0: n = gen_meminfo(buf, max); break;
        case 1: n = gen_cpuinfo(buf, max); break;
        case 2: n = gen_uptime(buf, max); break;
        case 3: n = gen_version(buf, max); break;
        case 4: n = gen_ps(buf, max); break;
        case 5: n = gen_mounts(buf, max); break;
        case 6: n = gen_interrupts(buf, max); break;
        case 7: n = gen_stat(buf, max); break;
        case 8: n = gen_loadavg(buf, max); break;
        case 9: n = gen_kmsg(buf, max); break;
        case 10: n = gen_netstat(buf, max); break;
        case 11: n = gen_netdev(buf, max); break;
        case 12: n = gen_arp(buf, max); break;
        case 13: n = gen_tcp(buf, max); break;
        case 14: n = gen_fw(buf, max); break;
        case 15: n = gen_cron(buf, max); break;
        case 16: n = gen_heap(buf, max); break;
        default: n = gen_sec(buf, max); break;
        }
    } else {
        n = gen_dev(leaf, buf, max);
    }
    if (out_size) *out_size = (uint32_t)n;
    return 1;
}

int vfs_list(const char *path, fs_dirent_t *ents, int max, int *count)
{
    int dir_id = 0, leaf = -1;
    int k = vfs_lookup(path, &dir_id, &leaf);
    if (!k) return 0;
    if (k == 3) return -1;
    if (leaf >= 0) return -1;                 /* not a directory */

    const char **names = dir_id == 1 ? proc_files : dev_files;
    int n = dir_id == 1 ? PROC_N : 5;
    int out = 0;
    for (int i = 0; i < n && out < max; i++) {
        memset(&ents[out], 0, sizeof(ents[out]));
        int j = 0;
        while (names[i][j] && j < 31) { ents[out].name[j] = names[i][j]; j++; }
        ents[out].name[j] = 0;
        ents[out].type = FS_TYPE_FILE;
        ents[out].size = 64;
        if (dir_id == 1) {
            static const uint32_t ps[PROC_N] = { 320, 300, 16, 180, 640, 150, 300, 120, 32, 0, 512, 1024, 1024, 512, 1024, 1024, 1024, 1024 };
            ents[out].size = ps[i];
            if (i == 9) ents[out].size = klog_bytes();
        }
        out++;
    }
    if (count) *count = out;
    return 1;
}
