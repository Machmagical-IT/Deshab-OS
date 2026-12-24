#include "kstd.h"
#include "cpu.h"
#include "gfx.h"
#include "app.h"
#include "ext4.h"
#include "net.h"
#include "notify.h"
#include "settings.h"
#include "lock.h"
#include "gui.h"
#include "sched.h"
#include "percpu.h"
#include "mm.h"
#include "usermode.h"
#include "layout.h"
#include "clipboard.h"
#include "trash.h"
#include "snapshot.h"
#include "pkgsec.h"
#include "sha256.h"
#include "blk.h"
#include "appapi.h"
#include "timer.h"
#include "smp.h"
#include "pci.h"
#include "audio.h"
#include "ksec.h"

/* --------------------------------------------------------------- task state */
extern uint32_t user_k_esp;
extern uint32_t user_ret_val;
extern uint32_t g_user_unwind_esp;
extern uint32_t user_enter(uint32_t, int, uint32_t, uint32_t, uint32_t, uint32_t);
extern void syscall_stub(void);
void idt_add_syscall_gate(void);

volatile uint32_t g_syscall_count;
volatile uint32_t g_user_entry_count;
static int um_ready;
static uint32_t sys_stack;

/* --------------------------------------------------------------- gdt + tss */
typedef struct {
    uint16_t limit_lo;
    uint16_t base_lo;
    uint8_t  base_mid;
    uint8_t  access;
    uint8_t  gran;
    uint8_t  base_hi;
} __attribute__((packed)) gdt_ent_t;

typedef struct {
    uint16_t limit;
    uint32_t base;
} __attribute__((packed)) gdt_ptr_t;

typedef struct {
    uint32_t prev_tss;
    uint32_t esp0, ss0;
    uint32_t esp1, ss1;
    uint32_t esp2, ss2;
    uint32_t cr3, eip, eflags;
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t es, cs, ss, ds, fs, gs;
    uint32_t ldt;
    uint16_t trap;
    uint16_t iomap_base;
} __attribute__((packed)) tss_t;

static gdt_ent_t km_gdt[6];
static tss_t km_tss;

static void gdt_set(int i, uint32_t base, uint32_t limit, uint8_t access, uint8_t gran)
{
    km_gdt[i].base_lo = base & 0xFFFF;
    km_gdt[i].base_mid = (base >> 16) & 0xFF;
    km_gdt[i].base_hi = (base >> 24) & 0xFF;
    km_gdt[i].limit_lo = limit & 0xFFFF;
    km_gdt[i].gran = (uint8_t)(((limit >> 16) & 0x0F) | (gran & 0xF0));
    km_gdt[i].access = access;
}

static void gdt_install(void)
{
    gdt_ptr_t p;
    gdt_set(0, 0, 0, 0, 0);
    gdt_set(1, 0, 0xFFFFF, 0x9A, 0xCF);        /* 0x08 32-bit code, DPL0 */
    gdt_set(2, 0, 0xFFFFF, 0x92, 0xCF);        /* 0x10 32-bit data, DPL0 */
    gdt_set(3, 0, 0xFFFFF, 0xFA, 0xCF);        /* 0x18 user code,  DPL3 */
    gdt_set(4, 0, 0xFFFFF, 0xF2, 0xCF);        /* 0x20 user data,  DPL3 */
    gdt_set(5, (uint32_t)&km_tss, sizeof(km_tss) - 1, 0x89, 0x00);

    memset(&km_tss, 0, sizeof(km_tss));
    km_tss.ss0 = 0x10;
    km_tss.iomap_base = (uint16_t)sizeof(km_tss);

    p.limit = sizeof(km_gdt) - 1;
    p.base = (uint32_t)&km_gdt;
    __asm__ volatile ("lgdt %0" : : "m"(p));
    __asm__ volatile ("ljmp $0x08, $1f\n1:");
    __asm__ volatile ("mov %0, %%ds" :: "r"(0x10));
    __asm__ volatile ("mov %0, %%es" :: "r"(0x10));
    __asm__ volatile ("mov %0, %%fs" :: "r"(0x10));
    __asm__ volatile ("mov %0, %%gs" :: "r"(0x10));
    __asm__ volatile ("mov %0, %%ss" :: "r"(0x10));
    { uint16_t sel = 0x28; __asm__ volatile ("ltr %0" :: "rm"(sel)); }
}

/* ------------------------------------------------------ shared user page */
#define SH_THUNK  0x0000u
#define SH_API    0x2000u
#define SH_ARG7   0x2210u
#define SH_EXIT   0x2220u
#define SH_TMP    0x2300u

static uint8_t *sh(void) { return (uint8_t *)SHARED_BASE; }

/* one thunk: push the cdecl frame into registers, raise int 0x80 */
static void build_thunk(int idx, int nargs, uint32_t entry)
{
    uint8_t *b = sh() + SH_THUNK + (uint32_t)idx * 64;
    int i = 0;
    b[i++] = 0x53;                                   /* push ebx          */
    b[i++] = 0x56;                                   /* push esi          */
    b[i++] = 0x57;                                   /* push edi          */
    b[i++] = 0x55;                                   /* push ebp          */
    b[i++] = 0xB8; b[i++] = (uint8_t)idx;            /* mov eax, idx      */
    b[i++] = 0; b[i++] = 0; b[i++] = 0;

    /* cdecl arguments now start at esp+20 */
    static const uint8_t ld[6][4] = {
        {0x8B, 0x5C, 0x24, 20},   /* mov ebx,[esp+20] */
        {0x8B, 0x4C, 0x24, 24},   /* mov ecx,[esp+24] */
        {0x8B, 0x54, 0x24, 28},   /* mov edx,[esp+28] */
        {0x8B, 0x74, 0x24, 32},   /* mov esi,[esp+32] */
        {0x8B, 0x7C, 0x24, 36},   /* mov edi,[esp+36] */
        {0x8B, 0x6C, 0x24, 40}    /* mov ebp,[esp+40] */
    };
    for (int k = 0; k < nargs && k < 6; k++) {
        b[i++] = ld[k][0]; b[i++] = ld[k][1]; b[i++] = ld[k][2]; b[i++] = ld[k][3];
    }
    if (nargs >= 7) {
        /* the seventh argument travels in a shared cell */
        b[i++] = 0x8B; b[i++] = 0x44; b[i++] = 0x24; b[i++] = 44;  /* mov eax,[esp+44] */
        b[i++] = 0xA3; b[i++] = (uint8_t)(SHARED_BASE + SH_ARG7);
        b[i++] = (uint8_t)((SHARED_BASE + SH_ARG7) >> 8);
        b[i++] = (uint8_t)((SHARED_BASE + SH_ARG7) >> 16);
        b[i++] = (uint8_t)((SHARED_BASE + SH_ARG7) >> 24);
        /* reload the call number, eax was used as scratch */
        b[i++] = 0xB8; b[i++] = (uint8_t)idx; b[i++] = 0; b[i++] = 0; b[i++] = 0;
    }
    b[i++] = 0xCD; b[i++] = 0x80;                    /* int 0x80          */
    b[i++] = 0x5D;                                   /* pop ebp           */
    b[i++] = 0x5F;                                   /* pop edi           */
    b[i++] = 0x5E;                                   /* pop esi           */
    b[i++] = 0x5B;                                   /* pop ebx           */
    b[i++] = 0xC3;                                   /* ret               */
    (void)entry;
}

static void api_build(void)
{
    static const uint8_t arity[128] = {
        5, 5, 6, 7, 4, 4, 0, 4, 6, 0,
        0, 1, 2, 2, 3, 4, 5, 0, 5, 3,
        1, 0, 3, 4, 8, 0, 0, 1, 2,
        1, 2, 3, 1, 2, 2, 1, 3, 3,
        1, 1, 1, 1, 1, 0,
        1, 3, 3, 1, 1, 0,
        0, 0, 2, 0, 1, 1, 1,
        0, 0, 0, 0, 0, 2,
        /* API 9 */
        1, 1, 1, 1, 0, 2, 1, 3, 3, 2,
        1, 2, 2, 0, 1, 0,
        /* API 9 addendum */
        1
    };
    uint32_t *api = (uint32_t *)(SHARED_BASE + SH_API);
    memset(sh(), 0, SHARED_SIZE);
    for (int i = 0; i < 128; i++) {
        if (arity[i] == 8) { api[i] = 0; continue; }
        build_thunk(i, arity[i], 0);
        api[i] = SHARED_BASE + SH_THUNK + (uint32_t)i * 64;
    }
    api[10] = 0;          /* ksnprintf: varargs stay inside the app  */
    api[24] = 0;          /* gfx_frost_live is not exposed to ring 3 */

    /* exit stub: preserve eax, ask for the kernel to resume */
    uint8_t *e = sh() + SH_EXIT;
    e[0] = 0x89; e[1] = 0xC3;                          /* mov ebx,eax      */
    e[2] = 0xB8; e[3] = SYS_USER_RET; e[4] = 0; e[5] = 0; e[6] = 0;
    e[7] = 0xCD; e[8] = 0x80;                          /* int 0x80         */
    e[9] = 0xEB; e[10] = 0xFE;                         /* jmp $            */
}

uint32_t user_api_addr(void) { return SHARED_BASE + SH_API; }

void usermode_init(void)
{
    gdt_install();
    sys_stack = (uint32_t)kmalloc(32768);
    if (!sys_stack) { klog("um: no syscall stack"); return; }
    sys_stack += 32768;
    g_cpu[0].sys_stack = sys_stack;
    km_tss.ss0 = 0x10;
    km_tss.esp0 = sys_stack;

    api_build();
    idt_add_syscall_gate();

    um_ready = 1;
    klog("um: user segments 0x18/0x20, tss 0x28, syscall gate 0x80, stack %x",
         (unsigned)sys_stack);
}

int usermode_ready(void) { return um_ready && mm_enabled(); }

int user_ptr_ok(uint32_t p, uint32_t len)
{
    /* r7: every rejection is counted for the `secstat` / /proc/sec audit. */
    if (len > APP_SIZE) { sec_event(SEC_EV_BAD_PTR); return 0; }
    if (p > 0xFFFFFFFFu - len) { sec_event(SEC_EV_BAD_PTR); return 0; }
    uint32_t end = p + len;
    if (p >= APP_BASE && end <= APP_BASE + APP_SIZE) return 1;
    if (p >= USTACK_BOT && end <= USTACK_TOP) return 1;
    if (p >= SHARED_BASE && end <= SHARED_BASE + SHARED_SIZE) return 1;
    sec_event(SEC_EV_BAD_PTR);
    return 0;
}

static uint32_t user_arg7(void)
{
    return *(volatile uint32_t *)(SHARED_BASE + SH_ARG7);
}

/* --------------------------------------------------------- window clipping */
static int rect_ok(int x, int y, int w, int h);

static int uw_x, uw_y = -1, uw_w, uw_h;

void user_win_set(int x, int y, int w, int h)
{
    uw_x = x; uw_y = y; uw_w = w; uw_h = h;
}

static void clip_window(void)
{
    if (uw_y >= 0) gfx_set_clip(uw_x, uw_y, uw_w, uw_h);
    else gfx_reset_clip();
}

static int in_window(int x, int y, int w, int h)
{
    if (!rect_ok(x, y, w, h)) return 0;
    if (uw_y < 0) return 1;
    long long x2 = (long long)x + w, y2 = (long long)y + h;
    if (x < uw_x || y < uw_y) return 0;
    if (x2 > (long long)uw_x + uw_w || y2 > (long long)uw_y + uw_h) return 0;
    return 1;
}

/* ---------------------------------------------------------------- syscalls */
/* Validate byte by byte until the terminator instead of reserving the whole
   maximum up front.  Apps keep short strings in local stack frames close to
   USTACK_TOP; requiring p + max to stay inside the stack rejected perfectly
   valid buffers and made every locally formatted value draw as a blank. */
static int str_ok(uint32_t p, uint32_t max)
{
    if (!p) return 0;
    for (uint32_t i = 0; i < max; i++) {
        if (!user_ptr_ok(p + i, 1)) return 0;
        if (((char *)p)[i] == 0) return 1;
    }
    return 0;
}

static size_t u_strlen(const char *s)
{
    size_t n = 0;
    while (n < 4096 && s[n]) n++;
    return n;
}

volatile uint32_t g_in_syscall;

static int path_has_dotdot(const char *p)
{
    for (int i = 0; p[i]; i++) if (p[i] == '.' && p[i+1] == '.') return 1;
    return 0;
}

static int app_read_allowed(const char *p)
{
    if (!p || path_has_dotdot(p)) return 0;
    if (!strncmp(p, "/www/", 5)) return 1;
    if (!strncmp(p, "/proc/", 6)) return 1;
    if (!strncmp(p, "/home/", 6)) {
        if (!strncmp(p, "/home/user/.", 12)) return 0;
        if (!strcmp(p, "/home/user/autostart")) return 0;
        return 1;
    }
    return 0;
}

static int app_meta_allowed(const char *p)
{
    if (!p) return 0;
    if (!strcmp(p, "/bin")) return 1;
    if (!strncmp(p, "/bin/", 5)) return 1;
    return app_read_allowed(p);
}

static int app_write_allowed(const char *p)
{
    if (!p || !p[0] || path_has_dotdot(p)) return 0;
    if (strncmp(p, "/home/", 6)) return 0;
    if (!strncmp(p, "/home/user/.", 12)) return 0;
    if (!strcmp(p, "/home/user/autostart")) return 0;
    return 1;
}

static int rect_ok(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return 0;
    long long x2 = (long long)x + w, y2 = (long long)y + h;
    if (x < -8192 || y < -8192 || x2 > 8192 || y2 > 8192) return 0;
    return 1;
}

static int syscall_body(int num, uint32_t a1, uint32_t a2, uint32_t a3,
                        uint32_t a4, uint32_t a5, uint32_t a6);

int syscall_dispatch(int num, uint32_t a1, uint32_t a2, uint32_t a3,
                     uint32_t a4, uint32_t a5, uint32_t a6)
{
    /* A blocking syscall (net fetch, fs read) runs in kernel context on the
       BSP: the watchdog must not mistake that for a spinning app. */
    g_in_syscall = 1;
    int r = syscall_body(num, a1, a2, a3, a4, a5, a6);
    g_in_syscall = 0;
    return r;
}

static int syscall_body(int num, uint32_t a1, uint32_t a2, uint32_t a3,
                        uint32_t a4, uint32_t a5, uint32_t a6)
{
    switch (num) {
    case 0:                                       /* gfx_fill              */
        if (in_window((int)a1, (int)a2, (int)a3, (int)a4))
            gfx_fill((int)a1, (int)a2, (int)a3, (int)a4, a5);
        return 0;
    case 1:                                       /* gfx_text              */
        if (str_ok(a3, 2048) && rect_ok((int)a1, (int)a2, 1, 1))
            gfx_text((int)a1, (int)a2, (const char *)a3, a4, (int)a5);
        return 0;
    case 2:                                       /* gfx_rrect             */
        if (in_window((int)a1, (int)a2, (int)a3, (int)a4))
            gfx_rrect((int)a1, (int)a2, (int)a3, (int)a4, (int)a5, a6);
        return 0;
    case 3:                                       /* gfx_border_aa         */
        if (in_window((int)a1, (int)a2, (int)a3, (int)a4))
            gfx_border_aa((int)a1, (int)a2, (int)a3, (int)a4, (int)a5, a6,
                          (uint8_t)user_arg7());
        return 0;
    case 4:                                       /* gfx_hline             */
        if ((int)a3 > 0 && in_window((int)a1, (int)a2, (int)a3, 1))
            gfx_hline((int)a1, (int)a2, (int)a3, a4);
        return 0;
    case 5: {                                      /* gfx_set_clip          */
        int x = (int)a1, y = (int)a2, w = (int)a3, h = (int)a4;
        if (!rect_ok(x, y, w, h)) return 0;
        if (uw_y >= 0) {
            long long xr = (long long)x + w, yr = (long long)y + h;
            if (x < uw_x) { w -= uw_x - x; x = uw_x; }
            if (y < uw_y) { h -= uw_y - y; y = uw_y; }
            if (xr > (long long)uw_x + uw_w) w = uw_x + uw_w - x;
            if (yr > (long long)uw_y + uw_h) h = uw_y + uw_h - y;
            if (w > 0 && h > 0) gfx_set_clip(x, y, w, h);
        } else gfx_set_clip(x, y, w, h);
        return 0; }
    case 6:                                       /* gfx_reset_clip        */
        clip_window();
        return 0;
    case 7:                                       /* gfx_char              */
        if (rect_ok((int)a1, (int)a2, 1, 1))
            gfx_char((int)a1, (int)a2, (char)a3, a4);
        return 0;
    case 8: {                                      /* gfx_mask_blit         */
        uint64_t need = (uint64_t)a3 * (uint64_t)a4;
        if (need <= APP_SIZE && in_window((int)a1, (int)a2, (int)a3, (int)a4) &&
            user_ptr_ok(a5, (uint32_t)need))
            gfx_mask_blit((int)a1, (int)a2, (int)a3, (int)a4,
                          (const uint8_t *)a5, a6);
        return 0; }
    case 9:                                       /* gui_invalidate_after  */
        gui_invalidate_after();
        return 0;
    case 10:
        return -1;                                /* ksnprintf is app-local */
    case 11:                                      /* strlen                */
        if (str_ok(a1, 4096)) return (int)u_strlen((const char *)a1);
        return 0;
    case 12:                                      /* strcpy                */
        if (!str_ok(a2, 4096) || !user_ptr_ok(a1, u_strlen((const char *)a2) + 1)) return 0;
        memcpy((void *)a1, (const void *)a2, u_strlen((const char *)a2) + 1);
        return (int)a1;
    case 13:                                      /* strcmp                */
        if (!str_ok(a1, 4096) || !str_ok(a2, 4096)) return 0;
        return strcmp((const char *)a1, (const char *)a2);
    case 14:                                      /* strncmp               */
        if (a3 > 4096 || !str_ok(a1, 4096) || !str_ok(a2, 4096)) return 0;
        return strncmp((const char *)a1, (const char *)a2, a3);
    case 15: {                                    /* fs_readfile           */
        static char path[160];
        if (!str_ok(a1, 159) || !user_ptr_ok(a2, a3) || !user_ptr_ok(a4, 4)) return -1;
        for (int i = 0; i < 159; i++) { path[i] = ((char *)a1)[i]; if (!path[i]) break; }
        path[159] = 0;
        if (!app_read_allowed(path)) return -3;
        uint32_t sz = 0;
        int rc = fs_readfile(path, (void *)a2, a3, &sz);
        *(uint32_t *)a4 = sz;
        return rc;
    }
    case 16: {                                    /* net_http_get          */
        static char url[520];
        if (!str_ok(a1, 519) || !user_ptr_ok(a2, a3) || !user_ptr_ok(a4, a5)) return -1;
        for (int i = 0; i < 519; i++) { url[i] = ((char *)a1)[i]; if (!url[i]) break; }
        url[519] = 0;
        return net_http_get(url, (char *)a2, (int)a3, (char *)a4, (int)a5);
    }
    case 17: {                                    /* net_last_error         */
        const char *e = net_last_error();
        char *dst = (char *)(SHARED_BASE + SH_TMP);
        int i = 0;
        while (e && e[i] && i < 63) { dst[i] = e[i]; i++; }
        dst[i] = 0;
        return (int)dst;
    }
    case 18: {                                     /* gfx_blit_rgb565       */
        uint64_t need = (uint64_t)a2 * (uint64_t)a3 * 2;
        if (need <= APP_SIZE && user_ptr_ok(a1, (uint32_t)need))
            gfx_blit_rgb565((const uint16_t *)a1, (int)a2, (int)a3, (int)a4, (int)a5);
        return 0; }
    case 19:                                      /* notify_post           */
        if (str_ok(a1, 128) && str_ok(a2, 256))
            return notify_post((const char *)a1, (const char *)a2, (int)a3);
        return 0;
    case 20:                                      /* install_request       */
        if (str_ok(a1, 159)) installer_request((const char *)a1);
        return 0;
    case 21:                                      /* install_allowed       */
        return gset.install_on;
    case 22:                                      /* writefile             */
        if (str_ok(a1, 159) && user_ptr_ok(a2, a3)) {
            const char *p = (const char *)a1;
            if (!app_write_allowed(p)) return -3;
            if (a3 > APP_SIZE) return -1;
            return fs_writefile(p, (const void *)a2, a3);
        }
        return -1;
    case 23:                                      /* gfx_text_aa           */
        if (str_ok(a3, 2048) && rect_ok((int)a1, (int)a2, 1, 1))
            gfx_text_aa((int)a1, (int)a2, (const char *)a3, a4);
        return 0;
    case 24:
        return -1;
    case 25:                                      /* lock_now              */
        lock_show();
        return 0;
    case 26:                                      /* is_locked             */
        return lock_is_locked();
    case 27:                                      /* dock_visible          */
        if (str_ok(a1, 32)) return gui_app_dock_visible((const char *)a1);
        return 0;
    case 28:                                      /* dock_set_visible      */
        if (str_ok(a1, 32)) return gui_app_dock_set((const char *)a1, (int)a2);
        return -1;
    case 29:                                      /* clip_set              */
        if (str_ok(a1, 256)) clip_set((const char *)a1);
        return 0;
    case 30:                                      /* clip_get              */
        if (user_ptr_ok(a1, a2) && a2 > 0 && a2 <= 512)
            return clip_get((char *)a1, (int)a2);
        return 0;
    case 31:                                      /* clip_history          */
        if (user_ptr_ok(a2, a3) && a3 > 0 && a3 <= 512)
            return clip_history((int)a1, (char *)a2, (int)a3);
        return 0;
    case 32:                                      /* trash_put             */
        if (str_ok(a1, 159)) return trash_put((const char *)a1);
        return -1;
    case 33:                                      /* trash_restore         */
        if (str_ok(a1, 63)) return trash_restore((const char *)a1,
                                                 (a2 && str_ok(a2, 159)) ? (const char *)a2 : 0);
        return -1;
    case 34:                                      /* snap_create           */
        if (user_ptr_ok(a1, a2) && a2 > 0) return snap_create((char *)a1, (int)a2);
        return -1;
    case 35:                                      /* snap_restore          */
        if (str_ok(a1, 23)) return snap_restore((const char *)a1);
        return -1;
    case 36: {                                    /* pkg_verify            */
        static char path[160], rep[160];
        if (!str_ok(a1, 159) || !user_ptr_ok(a2, a3) || a3 < 72 || a3 > 512) return -1;
        for (int i = 0; i < 159; i++) { path[i] = ((char *)a1)[i]; if (!path[i]) break; }
        path[159] = 0;
        pkg_sec_t r;
        pkg_verify_file(path, &r);
        pkg_report_text(&r, rep, sizeof(rep));
        int n = (int)strlen(rep); if (n >= (int)a3) n = (int)a3 - 1;
        memcpy((char *)a2, rep, (uint32_t)n); ((char *)a2)[n] = 0;
        return r.level;
    }
    case 37:                                      /* sha256                */
        if (a2 > APP_SIZE || !user_ptr_ok(a1, a2) || !user_ptr_ok(a3, 32)) return -1;
        sha256((const void *)a1, a2, (uint8_t *)a3);
        return 0;
    case 38:                                      /* win_minimize          */
        if (str_ok(a1, 31)) return gui_win_minimize((const char *)a1);
        return -1;
    case 39:                                      /* win_close             */
        if (str_ok(a1, 31)) return gui_win_close((const char *)a1);
        return -1;
    case 40:                                      /* win_zoom              */
        if (str_ok(a1, 31)) return gui_win_zoom((const char *)a1);
        return -1;
    case 41:                                      /* win_state             */
        if (str_ok(a1, 31)) return gui_win_state((const char *)a1);
        return -1;
    case 42:                                      /* show_desktop          */
        return gui_show_desktop((int)a1);
    case 43:                                      /* mission_control       */
        return gui_mission_control();
    case 44:                                      /* win_activate          */
        if (str_ok(a1, 31)) return gui_win_activate((const char *)a1);
        return -1;
    case 45:                                      /* win_move              */
        if (str_ok(a1, 31)) return gui_win_move((const char *)a1, (int)a2, (int)a3);
        return -1;
    case 46:                                      /* win_resize            */
        if (str_ok(a1, 31)) return gui_win_resize((const char *)a1, (int)a2, (int)a3);
        return -1;
    case 47:                                      /* win_center            */
        if (str_ok(a1, 31)) return gui_win_center((const char *)a1);
        return -1;
    case 48:                                      /* stage_manager         */
        return gui_stage_manager((int)a1);
    case 49:                                      /* stage_state           */
        return gui_stage_state();
    case 50:                                      /* disk_sectors          */
        return (int)blk_sectors();
    case 51:                                      /* disk_source           */
        return blk_source();
    case 52: {                                    /* disk_name             */
        int cap = (int)a2;
        if (cap < 1 || cap > 64 || !user_ptr_ok(a1, (uint32_t)cap)) return -1;
        const char *name = blk_name();
        int n = (int)strlen(name);
        if (n >= cap) n = cap - 1;
        memcpy((char *)a1, name, (uint32_t)n);
        ((char *)a1)[n] = 0;
        return n;
    }
    case 53:                                      /* part_count            */
        return blk_part_count();
    case 54:                                      /* part_lba              */
        return blk_part_lba((int)a1);
    case 55:                                      /* part_sectors          */
        return blk_part_sectors((int)a1);
    case 56:                                      /* part_type             */
        return blk_part_type((int)a1);
    case 57:                                      /* api_version           */
        return OMERATA_API_VERSION;
    case 58:                                      /* uptime_ms             */
        return (int)timer_uptime_ms();
    case 59:                                      /* cpu_count             */
        return smp_cpu_count();
    case 60:                                      /* heap_total_kb         */
        return (int)(heap_capacity_bytes() >> 10);
    case 61: {                                    /* boot_flags            */
        extern volatile uint32_t g_iso_installer;
        return g_iso_installer ? 1 : 0;
    }
    case 62: {                                    /* os_name               */
        int cap = (int)a2;
        if (cap < 1 || cap > 32 || !user_ptr_ok(a1, (uint32_t)cap)) return -1;
        const char *name = "OmerataOS";
        int n = (int)strlen(name);
        if (n >= cap) n = cap - 1;
        memcpy((char *)a1, name, (uint32_t)n);
        ((char *)a1)[n] = 0;
        return n;
    }
    /* ---------------------------------------------------------- API 9 */
    case 63: {                                    /* mem_info              */
        os_meminfo_t m;
        extern uint32_t g_ram_bytes;
        extern uint8_t __bss_start[], __bss_end[];
        memset(&m, 0, sizeof(m));
        m.ram_kb = g_ram_bytes >> 10;
        m.heap_used_kb = heap_used_bytes() >> 10;
        m.heap_cap_kb = heap_capacity_bytes() >> 10;
        m.image_base = KERNEL_IMAGE_BASE;
        m.image_end = KERNEL_IMAGE_END;
        m.bss_start = (uint32_t)__bss_start;
        m.bss_end = (uint32_t)__bss_end;
        m.pgdir = mm_page_dir();
        m.bsp_stack = KERNEL_BSP_STACK_TOP;
        m.heap1_base = KERNEL_HEAP1_BASE;
        m.heap1_end = KERNEL_HEAP1_END;
        m.heap2_base = heap_arena2_base_bytes();
        m.heap2_end = m.heap2_base + heap_arena2_bytes();
        m.cpu_count = (uint32_t)smp_cpu_count();
        m.uptime_s = timer_uptime_s();
        if (!user_ptr_ok(a1, sizeof(m))) return -1;
        memcpy((void *)a1, &m, sizeof(m));
        return 0;
    }
    case 64: {                                    /* cpu_info              */
        os_cpuinfo_t c;
        uint32_t a, b, cc, d;
        memset(&c, 0, sizeof(c));
        __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(cc), "=d"(d) : "a"(0));
        memcpy(c.vendor + 0, &b, 4);
        memcpy(c.vendor + 4, &d, 4);
        memcpy(c.vendor + 8, &cc, 4);
        c.vendor[12] = 0;
        __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(cc), "=d"(d) : "a"(0x80000000u));
        if (a >= 0x80000004u) {
            uint32_t *br = (uint32_t *)c.brand;
            for (uint32_t leaf = 0x80000002u; leaf <= 0x80000004u; leaf++) {
                __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(cc), "=d"(d) : "a"(leaf));
                br[(leaf - 0x80000002u) * 4 + 0] = a;
                br[(leaf - 0x80000002u) * 4 + 1] = b;
                br[(leaf - 0x80000002u) * 4 + 2] = cc;
                br[(leaf - 0x80000002u) * 4 + 3] = d;
            }
            c.brand[47] = 0;
            int i = 0; while (c.brand[i] == ' ') i++;
            if (i) { int j = 0; while (c.brand[i + j]) { c.brand[j] = c.brand[i + j]; j++; } c.brand[j] = 0; }
        } else {
            strcpy(c.brand, "Omerata Virtual CPU");
        }
        __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(cc), "=d"(d) : "a"(1));
        c.family = (a >> 8) & 0xFu;
        if (c.family == 0xFu) c.family += (a >> 20) & 0xFFu;
        c.model = (a >> 4) & 0xFu;
        if (c.family >= 0xFu) c.model += ((a >> 16) & 0xFu) << 4;
        c.stepping = a & 0xFu;
        c.feat_edx = d; c.feat_ecx = cc;
        c.cores = (uint32_t)smp_cpu_count();
        if (!user_ptr_ok(a1, sizeof(c))) return -1;
        memcpy((void *)a1, &c, sizeof(c));
        return 0;
    }
    case 65: {                                    /* display_info          */
        os_displayinfo_t d;
        d.width = (uint32_t)gfx_width();
        d.height = (uint32_t)gfx_height();
        d.bpp = (uint32_t)gfx_bpp();
        d.pitch_px = (uint32_t)gfx_pitch_px();
        d.lfb = gfx_lfb_addr();
        d.wc = (uint32_t)gfx_lfb_wc();
        if (!user_ptr_ok(a1, sizeof(d))) return -1;
        memcpy((void *)a1, &d, sizeof(d));
        return 0;
    }
    case 66: {                                    /* disk_info             */
        os_diskinfo_t d;
        d.sectors = blk_sectors();
        d.source = (uint32_t)blk_source();
        d.parts = (uint32_t)blk_part_count();
        d.sector_size = 512;
        strcpy(d.controller, blk_name());
        if (!user_ptr_ok(a1, sizeof(d))) return -1;
        memcpy((void *)a1, &d, sizeof(d));
        return 0;
    }
    case 67:                                      /* pci_count             */
        return pci_device_count();
    case 68: {                                    /* pci_info              */
        os_pciinfo_t p;
        if (pci_device_info((int)a1, &p) != 0) return -1;
        if (!user_ptr_ok(a2, sizeof(p))) return -1;
        memcpy((void *)a2, &p, sizeof(p));
        return 0;
    }
    case 69: {                                    /* rtc_info              */
        os_rtc_t r;
        int d, mo, y, h, mi, s;
        date_now(&d, &mo, &y); time_now(&h, &mi, &s);
        r.year = y; r.month = mo; r.day = d;
        r.hour = h; r.minute = mi; r.second = s;
        r.tz_min = timer_timezone();
        int yy = y, mm = mo;
        if (mm < 3) { mm += 12; yy--; }
        r.weekday = (d + (13 * (mm + 1)) / 5 + yy + yy / 4 - yy / 100 + yy / 400) % 7;
        if (!user_ptr_ok(a1, sizeof(r))) return -1;
        memcpy((void *)a1, &r, sizeof(r));
        return 0;
    }
    case 70: {                                    /* fs_listdir            */
        fs_dirent_t tmp[32];
        int max = (int)a3, n = 0;
        if (!str_ok(a1, 159) || !app_meta_allowed((const char *)a1) || max < 1 || max > 32) return -1;
        if (!user_ptr_ok(a2, (uint32_t)max * (uint32_t)sizeof(os_dirent_t))) return -1;
        if (fs_listdir((const char *)a1, tmp, max, &n) != 0) return -1;
        os_dirent_t *out = (os_dirent_t *)a2;
        for (int i = 0; i < n; i++) {
            memset(&out[i], 0, sizeof(out[i]));
            int j = 0; while (tmp[i].name[j] && j < 47) { out[i].name[j] = tmp[i].name[j]; j++; }
            out[i].name[j] = 0;
            out[i].type = tmp[i].type;
            out[i].size = tmp[i].size;
            out[i].inode = tmp[i].inode;
        }
        return n;
    }
    case 71: {                                    /* fstat                 */
        fs_node_t node;
        if (!str_ok(a1, 159) || !app_meta_allowed((const char *)a1) ||
            !user_ptr_ok(a2, 4) || !user_ptr_ok(a3, 4)) return -1;
        if (fs_stat((const char *)a1, &node) != 0) return -1;
        *(uint32_t *)a2 = node.size;
        *(int *)a3 = node.type;
        return 0;
    }
    case 72:                                      /* text_width            */
        if (!str_ok(a1, 2048) || a2 < 1 || a2 > 4) return 0;
        return gfx_text_width((const char *)a1, (int)a2);
    case 73:                                      /* audio_info            */
        /* r7: audio_info() memsets the struct; without a pointer check a
           ring3 app could zero + overwrite arbitrary kernel memory. */
        if (!user_ptr_ok(a1, (uint32_t)sizeof(os_audio_t))) return -1;
        return audio_info((os_audio_t *)a1);
    case 74:                                      /* audio_open            */
        return audio_open((int)a1, (int)a2);
    case 75:                                      /* audio_write           */
        if (a2 > 65536 || !user_ptr_ok(a1, a2)) return -1;
        return audio_write((const void *)a1, a2);
    case 76:                                      /* audio_close           */
        return audio_close();
    case 77:                                      /* audio_volume          */
        return audio_volume((int)a1);
    case 78:                                      /* audio_position        */
        return audio_position();
    case 79:                                      /* net_set_cookie        */
        /* r7: the cookie buffer is 480 bytes (req_cookie in net.c); the old
           check only validated the first byte, so net_set_cookie_header()
           could read past a page boundary into kernel memory and leak it
           back out in an HTTP Cookie header.  Require a terminated string. */
        if (a1 && !str_ok(a1, 480)) return -1;
        net_set_cookie_header(a1 ? (const char *)a1 : "");
        return 0;
    case SYS_USER_RET:
        g_user_unwind_esp = user_k_esp;
        return (int)a1;
    default:
        return -1;
    }
}

/* ------------------------------------------------------------ ring-3 entry */
/* Only one 12 MiB window exists (apps are linked at a fixed base), so several
   external apps take turns in it: the live image is copied out to a store
   block and the next one is copied in. 12 MiB per swap is cheap enough. */
static int um_cur_slot = -1;

void um_slot_activate(int slot)
{
    if (slot == um_cur_slot) return;
    if (um_cur_slot >= 0)
        memcpy((void *)(SLOT_STORE_BASE + (uint32_t)um_cur_slot * SLOT_STRIDE),
               (void *)APP_BASE, APP_SIZE);
    if (slot >= 0)
        memcpy((void *)APP_BASE,
               (void *)(SLOT_STORE_BASE + (uint32_t)slot * SLOT_STRIDE), APP_SIZE);
    /* The 1 MiB ring-3 stack is not part of the 12 MiB slot image.  Wipe it
       on every switch so the next app cannot read the previous app's locals,
       return addresses or spilled arguments. */
    if (slot >= 0)
        memset((void *)USTACK_BOT, 0, USTACK_TOP - USTACK_BOT);
    um_cur_slot = slot;
}

void um_slot_save(int slot)
{
    if (slot < 0) return;
    memcpy((void *)(SLOT_STORE_BASE + (uint32_t)slot * SLOT_STRIDE),
           (void *)APP_BASE, APP_SIZE);
}

int um_current_slot(void) { return um_cur_slot; }

uint32_t user_call(uint32_t fn, int nargs, uint32_t a1, uint32_t a2,
                   uint32_t a3, uint32_t a4)
{
    if (!usermode_ready()) return 0xFFFFFFFFu;
    if (cpu_self() != 0) return 0xFFFFFFFFu;      /* ring 3 stays on the bsp */
    if (g_cpu[0].in_user) return 0xFFFFFFFFu;     /* no nesting             */
    if (fn < APP_BASE || fn >= APP_BASE + APP_SIZE) {
        klog("um: rejected function pointer %x", (unsigned)fn);
        return UM_FAULT;
    }
    if (nargs > 4) return UM_FAULT;

    km_tss.esp0 = sys_stack;
    g_cpu[0].in_user = 1;
    uint32_t r = user_enter(fn, nargs, a1, a2, a3, a4);
    g_cpu[0].in_user = 0;
    return r;
}

/* called from the exception dispatcher when the faulting frame came from
   ring 3: it unwinds to user_call's resume point instead of panicking */
void user_fault_unwind(void)
{
    user_ret_val = UM_FAULT;
    g_user_unwind_esp = user_k_esp;
}
