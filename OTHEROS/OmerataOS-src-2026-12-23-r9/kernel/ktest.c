/* Kernel self-test.
 *
 * These probes are deliberately cheap and leave no state behind: a 64 KiB
 * heap round-trip, one scratch file that is removed again, one /proc read,
 * and counters that already exist.  `ktest` turns them into a PASS list so a
 * fresh image can be smoke-tested without opening ten apps. */
#include "ktest.h"
#include "kstd.h"
#include "fw.h"
#include "cron.h"
#include "ksec.h"
#include "rustmod.h"
#include "net.h"
#include "mm.h"
#include "timer.h"
#include "irq.h"
#include "ext4.h"
#include "vfs.h"
#include "sched.h"
#include "cjk.h"
#include "pinyin.h"
#include "sha256.h"
#include "pkgsec.h"

static ktest_item_t *it;
static int itn, itmax;

static void add(const char *name, int ok, const char *detail)
{
    if (itn >= itmax) return;
    ktest_item_t *e = &it[itn++];
    int i = 0;
    while (name[i] && i < 31) { e->name[i] = name[i]; i++; }
    e->name[i] = 0;
    e->ok = ok ? 1 : 0;
    i = 0;
    if (detail) while (detail[i] && i < 71) { e->detail[i] = detail[i]; i++; }
    e->detail[i] = 0;
    klog("ktest: %s %s", e->name, ok ? "OK" : "FAIL");
}

int ktest_run(ktest_item_t *items, int max)
{
    char d[72];
    it = items; itn = 0; itmax = max;

    /* 1. paging */
    ksnprintf(d, sizeof(d), "页目录 %08x，32–64 MiB 用户页", mm_page_dir());
    add("分页", mm_enabled(), d);

    /* 2. heap round trip: allocate, paint, free, allocate again */
    {
        uint8_t *a = (uint8_t *)kmalloc(65536);
        int ok = a != 0;
        if (a) {
            for (uint32_t i = 0; i < 65536; i += 4096) a[i] = (uint8_t)(i >> 12);
            for (uint32_t i = 0; i < 65536; i += 4096)
                if (a[i] != (uint8_t)(i >> 12)) { ok = 0; break; }
            kfree(a);
        }
        if (ok) {
            uint8_t *b = (uint8_t *)kmalloc(65536);
            if (!b) ok = 0;
            else kfree(b);
        }
        add("堆分配", ok, ok ? "64 KiB 申请 / 写读 / 释放 / 复用" : "64 KiB 块不可用");
    }

    /* 3. timer */
    {
        uint32_t t1 = timer_uptime_ms();
        timer_sleep_ms(50);
        uint32_t t2 = timer_uptime_ms();
        ksnprintf(d, sizeof(d), "%u → %u ms（+%u ms），PIT 100 Hz", t1, t2, t2 - t1);
        add("定时器", t2 >= t1 && t2 > 0, d);
    }

    /* 4. interrupts */
    ksnprintf(d, sizeof(d), "累计 %u 次，定时器 %u 次", irq_total(), irq_count(0));
    add("中断", irq_total() > 0, d);

    /* 5. scheduler */
    ksnprintf(d, sizeof(d), "%d 个任务，%d 次切换", sched_task_count(), sched_total_switches());
    add("调度器", sched_task_count() >= 4, d);

    /* 6. ext4 write / read / unlink */
    {
        const char *p = "/home/user/.ktest.tmp";
        const char *msg = "omerata ktest scratch\n";
        int ok = fs_writefile(p, msg, (uint32_t)strlen(msg)) == 0;
        if (ok) {
            char rd[64]; uint32_t n = 0;
            ok = fs_readfile(p, rd, sizeof(rd) - 1, &n) == 0 && n == strlen(msg);
            if (ok) { rd[n] = 0; ok = !strcmp(rd, msg); }
        }
        fs_unlink(p);
        add("ext4 读写", ok, "写入 .ktest.tmp 后读回并删除");
    }

    /* 7. virtual fs */
    {
        char buf[512]; uint32_t n = 0;
        int ok = vfs_read("/proc/meminfo", buf, sizeof(buf) - 1, &n) == 1 && n > 0;
        if (ok) { buf[n] = 0; ok = strstr(buf, "MemTotal") != 0; }
        add("/proc", ok, ok ? "meminfo 可读" : "meminfo 内容异常");
    }

    /* 8. CJK atlases */
    ksnprintf(d, sizeof(d), "%d 个 16px，%d 个 32px 字形", cjk_count(), cjk32_count());
    add("中文字库", cjk_glyph(0x4E2D) != 0 && cjk32_glyph(0x4E2D) != 0, d);

    /* 9. pinyin table */
    ksnprintf(d, sizeof(d), "%d 个音节", pinyin_syllables());
    add("拼音表", pinyin_ready() && pinyin_syllables() >= 300, d);

    /* 10. fragmented file: 700 one-block files with every other one removed
       leave 350 free holes.  Writing 350 blocks into those holes must promote
       the inode-body extent list to a depth-1 leaf and then split into a
       second leaf once the first is full. */
    {
        enum { FRAG_FILES = 700, FRAG_BLOCKS = 350 };
        const uint32_t big = FRAG_BLOCKS * 4096u;
        uint8_t *a = (uint8_t *)kmalloc(big);
        uint8_t *b = (uint8_t *)kmalloc(big);
        int ok = a && b;
        int why = ok ? 0 : 1;
        char pth[64];
        if (ok) {
            for (int i = 0; i < FRAG_FILES; i++) {
                ksnprintf(pth, sizeof(pth), "/home/user/.frag%d", i);
                for (int k = 0; k < 4096; k++) a[k] = (uint8_t)(i + k);
                if (fs_writefile(pth, a, 4096)) { ok = 0; why = 2; break; }
            }
            for (int i = 0; i < FRAG_FILES && ok; i += 2) {
                ksnprintf(pth, sizeof(pth), "/home/user/.frag%d", i);
                if (fs_unlink(pth)) { ok = 0; why = 3; break; }
            }
            if (ok) {
                for (uint32_t k = 0; k < big; k++) a[k] = (uint8_t)(k * 7 + 3);
                if (fs_writefile("/home/user/.fragbig", a, big)) { ok = 0; why = 4; }
            }
            if (ok) {
                uint32_t n = 0;
                if (fs_readfile("/home/user/.fragbig", b, big, &n) || n != big) { ok = 0; why = 5; }
                else for (uint32_t k = 0; k < big; k++) if (b[k] != (uint8_t)(k * 7 + 3)) { ok = 0; why = 6; break; }
            }
            if (ok) fs_unlink("/home/user/.fragbig");
            else klog("ktest: frag failed why=%d", why);
            for (int i = 1; i < FRAG_FILES; i += 2) {
                ksnprintf(pth, sizeof(pth), "/home/user/.frag%d", i);
                fs_unlink(pth);
            }
        }
        if (a) kfree(a);
        if (b) kfree(b);
        add("ext4 深度1", ok, ok ? "700 个交错块写入 1.37 MiB 碎片文件并读回（两个 leaf）" : "碎片大文件写入/读回失败");
    }

    /* 11. package security: SHA-256 vector, signed package, unsigned package */
    {
        const uint8_t want[32] = {
            0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
            0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
        };
        uint8_t got[32];
        sha256("abc", 3, got);
        int sha_ok = 1;
        for (int i = 0; i < 32; i++) sha_ok &= (got[i] == want[i]);
        pkg_sec_t r1, r2;
        int signed_ok = pkg_verify_file("/home/user/Apps/hello.copk", &r1) == 0 &&
                        r1.level >= PKG_LEVEL_SIGNED;
        int unsigned_ok = pkg_verify_file("/home/user/Apps/unsigned-demo.copk", &r2) != 0 ||
                          r2.level < PKG_LEVEL_SIGNED;
        add("包安全", sha_ok && signed_ok && unsigned_ok,
            sha_ok && signed_ok && unsigned_ok ? "SHA-256 向量通过；签名包接受，未签名包拒绝" :
            !sha_ok ? "SHA-256 向量错误" : "包签名判定错误");
    }
    /* 12. Rust no_std gzip module + HTTP chunked/gzip transparent decode */
    {
        int r = rustmod_selftest();
        add("Rust 解压", r == 0,
            r == 0 ? "no_std DEFLATE fixed/dynamic/stored 向量通过；chunked+gzip 响应解码正确" :
            "Rust 自检失败（1000+ = 向量，2000+ = HTTP 解码细分码）");
    }
    /* 13. DHCP packet parser: synthetic BOOTREPLY with option 53/1/3/6/51/58/59 */
    {
        int r = net_dhcp_selftest();
        add("DHCP", r == 0,
            r == 0 ? "BOOTREPLY 选项解析：OFFER/掩码/网关/DNS/租期/T1/T2 正确" :
            "DHCP 报文解析自检失败（网卡未就绪或选项字段错误）");
    }
    /* 14. persisted lease file format: parse valid record, reject bad magic */
    {
        int r = net_dhcp_lease_selftest();
        add("租约持久化", r == 0,
            r == 0 ? "OMDHCP1 租约文本解析通过；坏头被拒绝" :
            "DHCP 租约文本解析自检失败");
    }
    /* 15. ARP cache + /etc/hosts resolution */
    {
        const uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
        net_arp_entry_t list[16];
        net_arp_flush();
        int ok = net_arp_set(0xC0A80199u, mac) == 0;
        int n = ok ? net_arp_list(list, 16) : 0;
        ok = ok && n == 1 && list[0].ip == 0xC0A80199u;
        for (int i = 0; i < 6 && ok; i++) ok = list[0].mac[i] == mac[i];
        net_arp_flush();
        uint32_t ip = 0; int src = 0;
        int lit_ok = net_resolve_ex("127.0.0.1", &ip, &src) == 0 && src == 1 && ip == 0x7F000001u;
        ip = 0; src = 0;
        int hosts_ok = net_resolve_ex("localhost", &ip, &src) == 0 && src == 2 && ip == 0x7F000001u;
        add("ARP/hosts", ok && lit_ok && hosts_ok,
            ok && lit_ok && hosts_ok ? "ARP 缓存写入/查询/清空通过；127.0.0.1 字面量与 /etc/hosts localhost 解析正确" :
            "ARP 缓存或 /etc/hosts 解析失败（检查默认 hosts 文件）");
    }
    {
        int ok = net_tcp_selftest();
        add("TCP 重传", ok,
            ok ? "序号回绕、重传队列与快速重传自检通过" :
            "TCP 可靠层自检失败（重传队列或序号比较）");
    }
    {
        int ok = fw_selftest();
        add("防火墙", ok,
            ok ? "首条匹配、通配端口、默认策略与回落默认通过" :
            "防火墙规则求值自检失败");
    }
    {
        int ok = cron_selftest();
        add("cron 解析", ok,
            ok ? "五段字段 */n、范围、列表与星期 7 归一通过" :
            "cron 字段解析自检失败");
    }
    {
        /* r7: heap tail canary, double-free block, bogus-free block and the
           ring3 pointer gate. */
        int ok = 1;
        uint32_t ovf0 = sec_get(SEC_EV_HEAP_OVF);
        uint32_t df0  = sec_get(SEC_EV_HEAP_DFREE);
        uint32_t bad0 = sec_get(SEC_EV_HEAP_BADFREE);
        uint8_t *p1 = (uint8_t *)kmalloc(32);
        uint8_t *p2 = (uint8_t *)kmalloc(64);
        if (!p1 || !p2) ok = 0;
        uint32_t bs1 = ok ? heap_block_size(p1) : 0;
        if (bs1 < 32) ok = 0;
        if (ok) {
            memset(p1, 0xA5, bs1);
            memset(p2, 0x5A, 64);
            /* the canary sits right after bs1 payload bytes: poke it once */
            volatile uint8_t *gp = p1 + bs1;
            *gp = 0x41;
            kfree(p1);                     /* kfree must notice and count it */
            if (sec_get(SEC_EV_HEAP_OVF) != ovf0 + 1) ok = 0;
            kfree(p1);                     /* double free must be rejected */
            if (sec_get(SEC_EV_HEAP_DFREE) != df0 + 1) ok = 0;
            kfree((void *)0x12345678u);    /* non-heap pointer must be counted */
            if (sec_get(SEC_EV_HEAP_BADFREE) != bad0 + 1) ok = 0;
            uint8_t *p3 = (uint8_t *)kmalloc(48);
            if (!p3) ok = 0;
            else { memset(p3, 0x33, 48); kfree(p3); }
            kfree(p2);
        }
        int hc = heap_check() == 0;
        int sp = sec_selftest();
        ok = ok && hc && sp;
        add("堆保护/指针", ok,
            ok ? "金丝雀/双释放/非法释放拦截，指针边界通过" :
            "堆金丝雀、双释放或指针边界自检失败");
    }
    return itn;
}
