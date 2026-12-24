#include "ksec.h"
#include "usermode.h"
#include "layout.h"

static uint32_t sec_cnt[SEC_EV_N];

void sec_event(int ev)
{
    if (ev >= 0 && ev < SEC_EV_N) sec_cnt[ev]++;
}

uint32_t sec_get(int ev)
{
    return (ev >= 0 && ev < SEC_EV_N) ? sec_cnt[ev] : 0;
}

void sec_reset(void)
{
    for (int i = 0; i < SEC_EV_N; i++) sec_cnt[i] = 0;
}

const char *sec_ev_name(int ev)
{
    switch (ev) {
    case SEC_EV_BAD_PTR:     return "bad_ptr";
    case SEC_EV_HEAP_OVF:    return "heap_overflow";
    case SEC_EV_HEAP_DFREE:  return "heap_double_free";
    case SEC_EV_HEAP_BADFREE:return "heap_bad_free";
    case SEC_EV_EXT4_BAD:    return "ext4_bad";
    case SEC_EV_NET_BAD:     return "net_bad";
    default:                 return "?";
    }
}

int sec_format(char *out, int cap)
{
    if (cap <= 0) return 0;
    ksnprintf(out, (size_t)cap,
        "OmerataOS 内核安全审计 (r7)\n"
        "bad_ptr         : %u   系统调用拒绝的非法用户指针\n"
        "heap_overflow   : %u   堆块尾部金丝雀被破坏（越界写）\n"
        "heap_double_free: %u   重复 kfree 被拦截\n"
        "heap_bad_free   : %u   非堆/损坏指针 kfree 被拦截\n"
        "ext4_bad        : %u   畸形 ext4 超级块/索引/文件名被拒绝\n"
        "net_bad         : %u   畸形 IP/TCP 报文被丢弃\n",
        (unsigned)sec_cnt[SEC_EV_BAD_PTR],
        (unsigned)sec_cnt[SEC_EV_HEAP_OVF],
        (unsigned)sec_cnt[SEC_EV_HEAP_DFREE],
        (unsigned)sec_cnt[SEC_EV_HEAP_BADFREE],
        (unsigned)sec_cnt[SEC_EV_EXT4_BAD],
        (unsigned)sec_cnt[SEC_EV_NET_BAD]);
    return (int)strlen(out);
}

/* Boundary checks for the ring3 pointer gate.  Every syscall that touches a
   user buffer goes through user_ptr_ok(), so an off-by-one here would turn
   any of the r7 pointer fixes back into a hole. */
int sec_selftest(void)
{
    int ok = 1;
    /* accepted ranges: app image, user stack, shared thunk */
    if (!user_ptr_ok(APP_BASE, 16)) ok = 0;
    if (!user_ptr_ok(APP_BASE + APP_SIZE - 16, 16)) ok = 0;
    if (!user_ptr_ok(USTACK_TOP - 16, 16)) ok = 0;
    if (!user_ptr_ok(SHARED_BASE, 4)) ok = 0;
    /* kernel memory must never pass */
    if (user_ptr_ok(0x00100000u, 16)) ok = 0;      /* kernel image  */
    if (user_ptr_ok(0x00700000u, 16)) ok = 0;      /* heap          */
    if (user_ptr_ok(0x00000000u, 4)) ok = 0;       /* NULL page     */
    if (user_ptr_ok(0x00600000u, 4)) ok = 0;       /* page tables   */
    /* range edges and wrap-around */
    if (user_ptr_ok(APP_BASE - 1, 2)) ok = 0;
    if (user_ptr_ok(APP_BASE + APP_SIZE - 4, 8)) ok = 0;
    if (user_ptr_ok(USTACK_TOP - 4, 8)) ok = 0;
    if (user_ptr_ok(SHARED_BASE + SHARED_SIZE - 4, 8)) ok = 0;
    if (user_ptr_ok(0xFFFFFFF0u, 0x20)) ok = 0;
    if (user_ptr_ok(APP_BASE, APP_SIZE + 1)) ok = 0;
    return ok;
}
