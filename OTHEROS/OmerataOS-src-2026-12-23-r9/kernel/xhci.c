#include "kstd.h"
#include "drivers.h"
#include "smp.h"
#include "timer.h"

typedef unsigned int uintptr_t;   /* kstd.h keeps its own minimal types */

/* xHCI host controller, polled (no MSI, BSP only).
   HypnosisVM switches i8042 off when the user picks USB input, so the guest
   would boot with no keyboard at all: this gives it one over qemu-xhci.
   Scope: root ports, one slot per device, HID boot keyboard and the absolute
   tablet report QEMU sends.  Hubs are not walked. */

typedef struct {
    volatile uint32_t d0, d1, d2, d3;
} __attribute__((aligned(16))) trb_t;

#define TRB_TYPE(t)   ((uint32_t)(t) << 10)
#define TRB_CYCLE     1u
#define TRB_TC        (1u << 1)
#define TRB_ISP       (1u << 2)
#define TRB_IOC       (1u << 5)
#define TRB_IDT       (1u << 6)
#define TRB_DIR_IN    (1u << 16)
#define TRB_SLOT(s)   ((uint32_t)(s) << 24)

#define T_NORMAL      1
#define T_SETUP       2
#define T_DATA        3
#define T_STATUS      4
#define T_LINK        6
#define T_ENABLE_SLOT 9
#define T_ADDRESS     11
#define T_CONFIGURE   12
#define T_DISABLE_SLOT 10
#define T_EV_TRANSFER 32
#define T_EV_CMD      33

#define CMD_TRBS 32
#define EV_TRBS  256
#define EP_TRBS  16
#define MAX_DEV  8

typedef struct {
    int used, slot, port, speed;
    int route, tt_slot, tt_port;   /* route string + transaction translator */
    uint32_t ep0;                  /* control ring                        */
    int e0i, e0c;
    uint32_t ring;                 /* interrupt IN ring                   */
    int ri, rc;
    uint8_t buf[16];
    int dci, mps, kind, iv;        /* kind: 1 keyboard, 2 pointer         */
    uint8_t prev_mods, prev_keys[6];
} udev_t;

static uint32_t mmio, opl, rtl, dbl;
static uint8_t nports, maxslots;
static trb_t *cmd;
static int cmd_i, cmd_c;
static trb_t *ev;
static int ev_i, ev_c;
static uint32_t dcbaa[256] __attribute__((aligned(64)));
static uint32_t devctx[MAX_DEV];
static uint32_t inctx;
static udev_t devs[MAX_DEV];
static uint8_t ep0_pool[MAX_DEV][EP_TRBS * 16] __attribute__((aligned(64)));
static uint8_t epi_pool[MAX_DEV][EP_TRBS * 16] __attribute__((aligned(64)));
static int present;
static volatile int ready;
static int kbd_ready, ptr_ready;
static int ctrl_quiet;                  /* hub probe: expect unsupported requests */

static inline uint32_t r32(uint32_t a) { return *(volatile uint32_t *)a; }
static inline void w32(uint32_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static void wait_ms(int ms) { timer_delay_ms((uint32_t)ms); }

static uint32_t pci_rd(uint8_t slot, uint8_t fn, uint8_t off)
{
    outl(0xCF8, 0x80000000u | ((uint32_t)slot << 11) | ((uint32_t)fn << 8) | (off & 0xFC));
    return inl(0xCFC);
}
static void pci_wr(uint8_t slot, uint8_t fn, uint8_t off, uint32_t v)
{
    outl(0xCF8, 0x80000000u | ((uint32_t)slot << 11) | ((uint32_t)fn << 8) | (off & 0xFC));
    outl(0xCFC, v);
}

/* kmalloc aligns to 16; rings and contexts want 64 */
static void *aligned(int bytes, int align)
{
    uint32_t p = (uint32_t)kmalloc((uint32_t)(bytes + align));
    if (!p) return 0;
    return (void *)((p + (uint32_t)align - 1) & ~(uint32_t)(align - 1));
}

static void ring_link(trb_t *ring, int n, int cyc)
{
    trb_t *l = &ring[n - 1];
    l->d0 = (uint32_t)ring;
    l->d1 = 0;
    l->d2 = 0;
    l->d3 = TRB_TYPE(T_LINK) | TRB_TC | (uint32_t)cyc;
}

/* keep `need` consecutive TRBs together: a control transfer split across the
   link TRB never completes, so wrap early instead of straddling */
static void ring_need(trb_t *ring, int n, int *i, int *cyc, int need)
{
    if (*i + need > n - 1) {
        ring_link(ring, n, *cyc);
        *i = 0;
        *cyc ^= 1;
    }
}

static void ring_put(trb_t *ring, int *i, int *cyc, uint32_t d0,
                     uint32_t d1, uint32_t d2, uint32_t d3)
{
    trb_t *t = &ring[*i];
    t->d0 = d0; t->d1 = d1; t->d2 = d2;
    t->d3 = (d3 & ~1u) | (uint32_t)*cyc;
    (*i)++;
}

static int ev_pop(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    trb_t *t = &ev[ev_i];
    uint32_t ctl = t->d3;
    if ((ctl & 1u) != (uint32_t)ev_c) return 0;
    *a = t->d0; *b = t->d1; *c = t->d2; *d = ctl;
    ev_i++;
    if (ev_i >= EV_TRBS) { ev_i = 0; ev_c ^= 1; }
    w32(rtl + 0x20 + 0x18, (uint32_t)&ev[ev_i]);
    return 1;
}

/* completion code, -1 timeout; allocated slot id in *slot_out */
static int cmd_run(uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3, int *slot_out)
{
    ring_need(cmd, CMD_TRBS, &cmd_i, &cmd_c, 1);
    ring_put(cmd, &cmd_i, &cmd_c, d0, d1, d2, d3);
    w32(dbl, 0);

    /* 用固定次数的 1ms 轮询，不看 uptime：驱动在 init 阶段被调用，
       那时 tick 还没跑起来，uptime 一直是 0，用它会死等成无限循环。 */
    for (int guard = 0; guard < 600; guard++) {
        uint32_t a, b, c, d;
        while (ev_pop(&a, &b, &c, &d)) {
            if (((d >> 10) & 0x3F) != T_EV_CMD) continue;
            if (slot_out) *slot_out = (int)((d >> 24) & 0xFF);
            return (int)((c >> 24) & 0xFF);
        }
        timer_delay_ms(1);
    }
    klog("xhci: cmd timeout sts=%x crcr=%x trb=%x/%x ev0=%x/%x",
         r32(opl + 0x04), r32(opl + 0x18), cmd[0].d2, cmd[0].d3,
         ev[0].d2, ev[0].d3);
    return -1;
}

/* control transfer on the default pipe; 0 = success */
static int ctrl(udev_t *u, uint8_t bm, uint8_t req, uint16_t val, uint16_t idx,
                uint16_t len, void *buf)
{
    int in = (bm & 0x80) != 0;
    uint32_t trt = len ? (uint32_t)(in ? 3 : 2) : 0u;
    trb_t *r = (trb_t *)(uint32_t)u->ep0;

    ring_need(r, EP_TRBS, &u->e0i, &u->e0c, len ? 3 : 2);
    ring_put(r, &u->e0i, &u->e0c,
             (uint32_t)bm | ((uint32_t)req << 8) | ((uint32_t)val << 16),
             (uint32_t)idx | ((uint32_t)len << 16), 8,
             TRB_TYPE(T_SETUP) | TRB_IDT | (trt << 16));
    if (len)
        ring_put(r, &u->e0i, &u->e0c, (uint32_t)buf, 0,
                 (uint32_t)len, TRB_TYPE(T_DATA) | TRB_IOC | (in ? TRB_DIR_IN : 0));
    ring_put(r, &u->e0i, &u->e0c, 0, 0, 0,
             TRB_TYPE(T_STATUS) | TRB_IOC | (in ? 0 : TRB_DIR_IN));
    w32(dbl + 4 * u->slot, 1);

    for (int guard = 0; guard < 500; guard++) {
        uint32_t a, b, c, d;
        while (ev_pop(&a, &b, &c, &d)) {
            if (((d >> 10) & 0x3F) != T_EV_TRANSFER) continue;
            if ((int)((d >> 24) & 0xFF) != u->slot) continue;
            if ((int)((d >> 16) & 0x1F) != 1) continue;
            int code = (int)((c >> 24) & 0xFF);
            if (code == 1) return 0;
            if (!ctrl_quiet) klog("xhci: ctrl %x/%d code %d", bm, req, code);
            return -1;
        }
        timer_sleep_ms(1);        /* hlt: let QEMU's main loop run (hub power, timers) */
    }
    if (!ctrl_quiet) klog("xhci: ctrl %x/%d timeout sts=%x", bm, req, r32(opl + 0x04));
    return -2;
}

static void ep_ctx_set(uint32_t *epctx, int type, int mps, int interval, uint32_t ring)
{
    epctx[0] = ((uint32_t)interval & 0xFFu) << 16;
    epctx[1] = (3u << 1) | (((uint32_t)type & 7u) << 3) | (((uint32_t)mps & 0xFFFFu) << 16);
    epctx[2] = ring | 1u;                   /* DCS */
    epctx[3] = 0;
    epctx[4] = 0;
}

static int ep_interval(int speed, uint8_t binterval)
{
    if (speed == 3 || speed == 4) return binterval ? (int)binterval - 1 : 0;
    int iv = 0;
    uint8_t v = binterval;
    while (v > 1) { v >>= 1; iv++; }
    return iv + 3;
}

static uint32_t *indev(void) { return (uint32_t *)(uint32_t)inctx; }

static int address_device(udev_t *u)
{
    uint32_t *in = indev();
    memset(in, 0, 1056);
    in[1] = 1u | (1u << 1);                              /* slot + EP0      */
    in[8 + 0] = ((uint32_t)u->speed << 20) | (1u << 27) |
                ((uint32_t)u->route & 0xFFFFFu);         /* ctx entries = 1, route */
    in[8 + 1] = (uint32_t)(u->port + 1) << 16;           /* root port       */
    if (u->tt_port)                                      /* FS/LS behind HS hub */
        in[8 + 2] = (uint32_t)u->tt_slot | ((uint32_t)u->tt_port << 8);
    in[8 + 3] = (uint32_t)u->slot;
    int mps = u->speed == 4 ? 512 : (u->speed == 3 ? 64 : 8);
    ep_ctx_set(&in[8 + 8], 4, mps, 0, u->ep0);
    return cmd_run(inctx, 0, 0, TRB_TYPE(T_ADDRESS) | TRB_SLOT(u->slot), 0);
}

static int configure_ep(udev_t *u)
{
    uint32_t *in = indev();
    memset(in, 0, 1056);
    in[1] = 1u | (1u << u->dci);
    for (int k = 0; k < 8; k++) in[8 + k] = r32(devctx[u->slot] + (uint32_t)k * 4);
    in[8 + 0] = (in[8 + 0] & ~(0x1Fu << 27)) | ((uint32_t)u->dci << 27);
    ep_ctx_set(&in[8 + 8 * u->dci], 7, u->mps, u->iv, u->ring);
    return cmd_run(inctx, 0, 0, TRB_TYPE(T_CONFIGURE) | TRB_SLOT(u->slot), 0);
}

/* descriptor walk: HID interface + its interrupt IN endpoint */
typedef struct {
    int ifnum, proto;
    uint8_t ep, mps, interval;
} hid_t;

static int parse_config(const uint8_t *cfg, int len, hid_t *out)
{
    int off = 0, cur_hid = -1;
    out->ep = 0;
    while (off + 2 <= len) {
        int bl = cfg[off], ty = cfg[off + 1];
        if (bl < 2) break;
        if (ty == 4 && off + 9 <= len) {
            cur_hid = (cfg[off + 5] == 3) ? 1 : 0;
            if (cur_hid) {
                out->ifnum = cfg[off + 2];
                out->proto = cfg[off + 7];
            }
        } else if (ty == 5 && cur_hid == 1 && off + 7 <= len) {
            uint8_t addr = cfg[off + 2], attr = cfg[off + 3];
            if ((addr & 0x80) && (attr & 3) == 3 && !out->ep) {
                out->ep = addr;
                out->mps = cfg[off + 4];
                out->interval = cfg[off + 6];
            }
        }
        off += bl;
    }
    return out->ep ? 1 : 0;
}

/* HID usage -> set-1 scancode; returns 1 normal, 2 E0-prefixed, 0 unknown */
static int hid_sc(uint8_t usage, uint8_t *sc)
{
    static const uint8_t letters[26] = {
        0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C
    };
    if (usage >= 0x04 && usage <= 0x1D) { *sc = letters[usage - 0x04]; return 1; }
    if (usage >= 0x1E && usage <= 0x27) { *sc = (uint8_t)(0x02 + (usage - 0x1E)); return 1; }
    if (usage >= 0x3A && usage <= 0x45) { *sc = (uint8_t)(0x3B + (usage - 0x3A)); return 1; }

    switch (usage) {
    case 0x28: *sc = 0x1C; return 1;        /* Enter      */
    case 0x29: *sc = 0x01; return 1;        /* Esc        */
    case 0x2A: *sc = 0x0E; return 1;        /* Backspace  */
    case 0x2B: *sc = 0x0F; return 1;        /* Tab        */
    case 0x2C: *sc = 0x39; return 1;        /* Space      */
    case 0x2D: *sc = 0x0C; return 1;        /* -          */
    case 0x2E: *sc = 0x0D; return 1;        /* =          */
    case 0x2F: *sc = 0x1A; return 1;        /* [          */
    case 0x30: *sc = 0x1B; return 1;        /* ]          */
    case 0x31: *sc = 0x2B; return 1;        /* \          */
    case 0x33: *sc = 0x27; return 1;        /* ;          */
    case 0x34: *sc = 0x28; return 1;        /* '          */
    case 0x35: *sc = 0x29; return 1;        /* `          */
    case 0x36: *sc = 0x33; return 1;        /* ,          */
    case 0x37: *sc = 0x34; return 1;        /* .          */
    case 0x38: *sc = 0x35; return 1;        /* /          */
    case 0x39: *sc = 0x3A; return 1;        /* CapsLock   */
    case 0x3A: *sc = 0x3B; return 1;        /* F1         */
    case 0x3B: *sc = 0x3C; return 1;        /* F2         */
    case 0x3C: *sc = 0x3D; return 1;        /* F3         */
    case 0x3D: *sc = 0x3E; return 1;        /* F4         */
    case 0x3E: *sc = 0x3F; return 1;        /* F5         */
    case 0x3F: *sc = 0x40; return 1;        /* F6         */
    case 0x40: *sc = 0x41; return 1;        /* F7         */
    case 0x41: *sc = 0x42; return 1;        /* F8         */
    case 0x42: *sc = 0x43; return 1;        /* F9         */
    case 0x43: *sc = 0x44; return 1;        /* F10        */
    case 0x44: *sc = 0x57; return 1;        /* F11        */
    case 0x45: *sc = 0x58; return 1;        /* F12        */
    case 0x49: *sc = 0x52; return 2;        /* Insert     */
    case 0x4A: *sc = 0x47; return 2;        /* Home       */
    case 0x4B: *sc = 0x49; return 2;        /* PgUp       */
    case 0x4C: *sc = 0x53; return 2;        /* Delete     */
    case 0x4D: *sc = 0x4F; return 2;        /* End        */
    case 0x4E: *sc = 0x51; return 2;        /* PgDn       */
    case 0x4F: *sc = 0x4D; return 2;        /* Right      */
    case 0x50: *sc = 0x4B; return 2;        /* Left       */
    case 0x51: *sc = 0x50; return 2;        /* Down       */
    case 0x52: *sc = 0x48; return 2;        /* Up         */
    case 0x53: *sc = 0x42; return 2;        /* KP *       */
    default: return 0;
    }
}

static void kbd_mod(int bit, int down)
{
    switch (bit) {
    case 0: kbd_scancode(down ? 0x1D : 0x9D); break;                 /* LCtrl  */
    case 1: kbd_scancode(down ? 0x2A : 0xAA); break;                 /* LShift */
    case 2: kbd_scancode(down ? 0x38 : 0xB8); break;                 /* LAlt   */
    case 3: kbd_scancode(down ? 0x5B : 0xDB); break;                 /* LGUI   */
    case 4: kbd_scancode(0xE0); kbd_scancode(down ? 0x1D : 0x9D); break;
    case 5: kbd_scancode(down ? 0x36 : 0xB6); break;                 /* RShift */
    case 6: kbd_scancode(0xE0); kbd_scancode(down ? 0x38 : 0xB8); break;
    case 7: kbd_scancode(0xE0); kbd_scancode(down ? 0x5B : 0xDB); break;
    }
}

static void kbd_usage(uint8_t usage, int down)
{
    uint8_t sc = 0;
    int kind = hid_sc(usage, &sc);
    if (!kind) return;
    if (kind == 2) kbd_scancode(0xE0);
    kbd_scancode(down ? sc : (uint8_t)(sc | 0x80));
}

static void report_kbd(udev_t *u)
{
     uint8_t mods = u->buf[0];
    uint8_t prev[6];
    for (int i = 0; i < 6; i++) prev[i] = u->prev_keys[i];

    uint8_t diff = (uint8_t)(mods ^ u->prev_mods);
    for (int b = 0; b < 8; b++)
        if (diff & (1u << b)) kbd_mod(b, (mods >> b) & 1);

    /* releases first, so shift+A never turns into A then shift */
    for (int i = 0; i < 6; i++) {
        uint8_t k = prev[i];
        if (!k) continue;
        int still = 0;
        for (int j = 0; j < 6; j++) if (u->buf[2 + j] == k) still = 1;
        if (!still) kbd_usage(k, 0);
    }
    for (int i = 0; i < 6; i++) {
        uint8_t k = u->buf[2 + i];
        if (!k) continue;
        int had = 0;
        for (int j = 0; j < 6; j++) if (prev[j] == k) had = 1;
        if (!had) kbd_usage(k, 1);
    }
    for (int i = 0; i < 6; i++) u->prev_keys[i] = u->buf[2 + i];
    u->prev_mods = mods;
}

static void report_ptr(udev_t *u)
{
    int buttons = u->buf[0] & 7;
    if (u->mps >= 6) {
        int x = u->buf[1] | ((int)u->buf[2] << 8);
        int y = u->buf[3] | ((int)u->buf[4] << 8);
        if (x > 32767) x = 32767;
        if (y > 32767) y = 32767;
        mouse_set_absolute(x, y, buttons);
    } else {
        int dx = (int8_t)u->buf[1];
        int dy = (int8_t)u->buf[2];      /* HID: positive Y is down */
        mouse_add_relative(dx, dy, buttons);
    }
}

static void arm_ep(udev_t *u)
{
    trb_t *r = (trb_t *)(uint32_t)u->ring;
    int len = u->kind == 1 ? 8 : (u->mps > 8 ? 8 : u->mps);
    if (len < 3) len = 3;
    ring_need(r, EP_TRBS, &u->ri, &u->rc, 1);
    ring_put(r, &u->ri, &u->rc, (uint32_t)u->buf, 0, (uint32_t)len,
             TRB_TYPE(T_NORMAL) | TRB_IOC | TRB_ISP);
    w32(dbl + 4 * u->slot, (uint32_t)u->dci);
}

/* ---------- device bring-up (root port or hub child) ---------- */

#define PORT_POWER       8
#define PORT_RESET       4
#define C_PORT_CONNECTION 16
#define C_PORT_RESET      20

static int attach_device(int root_port, int route, int depth,
                         int tt_slot, int tt_port, int speed);

static void release_slot(udev_t *u)
{
    cmd_run(0, 0, 0, TRB_TYPE(T_DISABLE_SLOT) | TRB_SLOT(u->slot), NULL);
    dcbaa[u->slot] = 0;
    memset(u, 0, sizeof(*u));
}

static int hub_port_probe(udev_t *hub, int q, int depth)
{
    uint8_t st[4] = {0};
    ctrl_quiet = 1;
    int rc = ctrl(hub, 0xA3, 0, 0, (uint16_t)q, 4, st);
    ctrl_quiet = 0;
    if (rc != 0) return -1;
    if (!(st[0] & 1u)) return 0;                        /* nothing attached */
    ctrl(hub, 0x23, 3, PORT_RESET, (uint16_t)q, 0, 0);
    for (int i = 0; i < 60; i++) {
        if (ctrl(hub, 0xA3, 0, 0, (uint16_t)q, 4, st) != 0) return 0;
        if (st[0] & 2u) break;                          /* port enabled */
        timer_delay_ms(2);
    }
    int sp = (st[1] & 0x04) ? 3 : ((st[1] & 0x02) ? 1 : 2);
    int tt_slot = 0, tt_port = 0;
    if (hub->speed == 3 && sp != 3) { tt_slot = hub->slot; tt_port = q; }
    int route = (hub->port + 1) | (q << 4);
    int ok = attach_device(hub->port, route, depth + 1, tt_slot, tt_port, sp);
    ctrl(hub, 0x23, 1, C_PORT_CONNECTION, (uint16_t)q, 0, 0);
    ctrl(hub, 0x23, 1, C_PORT_RESET, (uint16_t)q, 0, 0);
    return ok;
}

static int hub_bringup(udev_t *u, int depth)
{
    uint8_t hd[16] = {0};
    ctrl_quiet = 1;
    if (ctrl(u, 0xA0, 6, 0x2900, 0, 9, hd) != 0) { ctrl_quiet = 0; return 0; }
    int np = hd[2];
    if (np < 1) { ctrl_quiet = 0; return 0; }
    if (np > 8) np = 8;
    if (ctrl(u, 0x00, 9, 1, 0, 0, 0) != 0) { ctrl_quiet = 0; return 0; }
    u->used = 1;
    u->kind = 3;                                            /* hub marker */
    klog("xhci: root port %d is a hub, %d port(s)", u->port + 1, np);
    ctrl_quiet = 0;
    if (depth >= 1) return 1;                               /* one tier only */
    for (int q = 1; q <= np; q++) {
        ctrl_quiet = 1;
        int rc = ctrl(u, 0x23, 3, PORT_POWER, (uint16_t)q, 0, 0);
        ctrl_quiet = 0;
        if (rc != 0) {
            klog("xhci: hub port power request not answered, downstream skipped");
            return 1;
        }
    }
    timer_delay_ms(120);                                    /* power-good settle */
    for (int q = 1; q <= np; q++) {
        int rc = hub_port_probe(u, q, depth);
        if (rc < 0) { klog("xhci: hub port status not answered, downstream skipped"); break; }
    }
    return 1;
}

static int attach_device(int root_port, int route, int depth,
                         int tt_slot, int tt_port, int speed)
{
    int slot = 0;
    int code = cmd_run(0, 0, 0, TRB_TYPE(T_ENABLE_SLOT), &slot);
    if (code != 1 || slot <= 0) {
        klog("xhci: enable slot failed code %d", code);
        return 0;
    }
    int d = -1;
    for (int i = 0; i < MAX_DEV; i++) if (!devs[i].used && d < 0) d = i;
    if (d < 0) {
        cmd_run(0, 0, 0, TRB_TYPE(T_DISABLE_SLOT) | TRB_SLOT(slot), NULL);
        return 0;
    }

    udev_t *u = &devs[d];
    memset(u, 0, sizeof(*u));
    u->slot = slot;
    u->port = root_port;
    u->route = route;
    u->speed = speed;
    u->tt_slot = tt_slot;
    u->tt_port = tt_port;
    u->ep0 = (uint32_t)(uintptr_t)ep0_pool[d];
    u->ring = (uint32_t)(uintptr_t)epi_pool[d];
    memset((void *)(uintptr_t)u->ep0, 0, EP_TRBS * 16);
    memset((void *)(uintptr_t)u->ring, 0, EP_TRBS * 16);
    u->e0i = 0; u->e0c = 1;             /* ring cycle must start at 1 (DCS) */
    u->ri = 0;  u->rc = 1;

    dcbaa[slot] = devctx[d];
    if (address_device(u) != 1) {
        klog("xhci: port %d address device failed", root_port + 1);
        release_slot(u);
        return 0;
    }

    uint8_t dd[18];
    if (ctrl(u, 0x80, 6, 0x0100, 0, 18, dd) != 0) { release_slot(u); return 0; }

    if (dd[4] == 9) {                                    /* hub */
        if (hub_bringup(u, depth)) return 1;
        release_slot(u);
        return 0;
    }

    uint8_t c9[9];
    if (ctrl(u, 0x80, 6, 0x0200, 0, 9, c9) != 0) { release_slot(u); return 0; }
    int total = c9[2] | (c9[3] << 8);
    if (total < 9 || total > 255) total = 64;
    uint8_t cfg[256];
    if (ctrl(u, 0x80, 6, 0x0200, 0, (uint16_t)total, cfg) != 0) { release_slot(u); return 0; }

    hid_t h;
    memset(&h, 0, sizeof(h));
    if (!parse_config(cfg, total, &h)) {
        klog("xhci: port %d no HID interrupt endpoint", root_port + 1);
        release_slot(u);
        return 0;
    }
    if (ctrl(u, 0x00, 9, 1, 0, 0, 0) != 0) { release_slot(u); return 0; }  /* SET_CONFIGURATION */

    u->kind = h.proto == 1 ? 1 : 2;
    u->mps = h.mps ? h.mps : 8;
    u->iv = ep_interval(u->speed, h.interval);
    u->dci = 2 * (h.ep & 0x0F) + 1;

    if (u->kind == 1) {
        ctrl(u, 0x21, 0x0B, 0, (uint16_t)h.ifnum, 0, 0);   /* boot protocol */
        ctrl(u, 0x21, 0x0A, 0, (uint16_t)h.ifnum, 0, 0);   /* idle 0        */
    }
    if (configure_ep(u) != 1) {
        klog("xhci: port %d configure endpoint failed", root_port + 1);
        release_slot(u);
        return 0;
    }
    u->used = 1;
    if (u->kind == 1) kbd_ready++; else ptr_ready++;
    arm_ep(u);
    klog("xhci: port %d route %x slot %d speed %d %s ep 0x%x mps %d iv %d",
         root_port + 1, route, slot, u->speed,
         u->kind == 1 ? "kbd" : "pointer", h.ep, u->mps, u->iv);
    return 1;
}

static void port_reset(int port)
{
    uint32_t reg = opl + 0x400 + 16 * port;
    uint32_t v = r32(reg);
    if (!(v & 1u)) return;
    w32(reg, (v & 0x0E00C3E0u) | (1u << 4));       /* PR */
    for (int i = 0; i < 100 && !(r32(reg) & (1u << 21)); i++) wait_ms(1);
    /* PRC/CSC/PLC/WRC 都是 RW1C：写 1 清，写 0 保持 */
    w32(reg, (r32(reg) & 0x0E00C3E0u) | (1u << 21) | (1u << 17) | (1u << 22) | (1u << 23));
    for (int i = 0; i < 100 && !(r32(reg) & 2u); i++) wait_ms(1);
}

/* PCI config access needs the bus in bits 23:16; the original code only
   ever looked at bus 0, while several laptops put xHCI behind a bridge. */
static uint32_t pci_rd_bdf(uint8_t bus, uint8_t slot, uint8_t fn, uint8_t off)
{
    outl(0xCF8, 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
               ((uint32_t)fn << 8) | (off & 0xFC));
    return inl(0xCFC);
}
static void pci_wr_bdf(uint8_t bus, uint8_t slot, uint8_t fn, uint8_t off, uint32_t v)
{
    outl(0xCF8, 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
               ((uint32_t)fn << 8) | (off & 0xFC));
    outl(0xCFC, v);
}

/* xHCI extended capability walk: USB Legacy Support (id 2).  Firmware keeps
   BIOSOWNED set and SMM owns the ports; without the handshake the OS sees
   ports that never connect. */
static void xhci_legacy_handoff(uint32_t mmio_base)
{
    uint32_t hcc = r32(mmio_base + 0x10);
    uint32_t xecp = (hcc >> 16) & 0xFFFF;
    uint32_t p = mmio_base + (xecp << 2);
    for (int guard = 0; xecp && guard < 32; guard++) {
        uint32_t cap = r32(p);
        if ((cap & 0xFF) == 2) {
            uint32_t v = cap;
            if (v & (1u << 16)) {                       /* BIOS owns it */
                w32(p, (v | (1u << 24)) & ~(1u << 16)); /* take OSOWNED */
                for (int i = 0; i < 200 && (r32(p) & (1u << 16)); i++) wait_ms(1);
                klog("xhci: firmware handoff %s", (r32(p) & (1u << 16)) ? "timeout" : "done");
            }
            /* keep SMI off; the capability dword has reserved bits above
               23 and poking them made some firmware reboot the machine */
            w32(p, (r32(p) | (1u << 28)) & 0x01FFFFFF);
            return;
        }
        uint32_t next = (cap >> 8) & 0xFF;
        if (!next) break;
        p += (next << 2);
        xecp = next;
    }
}

void xhci_init(void)
{
    uint32_t bar = 0;
    uint8_t bus = 0, dev = 0, fn = 0;
    for (uint8_t b = 0; b < 16 && !bar; b++) {
        for (uint8_t slot = 0; slot < 32 && !bar; slot++) {
            for (uint8_t f = 0; f < 8 && !bar; f++) {
                uint32_t id = pci_rd_bdf(b, slot, f, 0);
                if ((id & 0xFFFF) == 0xFFFF) continue;
                uint32_t cls = pci_rd_bdf(b, slot, f, 8);
                if ((cls >> 24) != 0x0C || ((cls >> 16) & 0xFF) != 0x03 ||
                    ((cls >> 8) & 0xFF) != 0x30) continue;
                uint32_t b0 = pci_rd_bdf(b, slot, f, 0x10);
                if (b0 & 1u) continue;                     /* want MMIO */
                if ((b0 & 0x6u) == 0x4u) {                 /* 64-bit BAR */
                    uint32_t hi = pci_rd_bdf(b, slot, f, 0x14);
                    if (hi) { klog("xhci: BAR above 4 GiB (%x:%x), skipped", hi, b0); continue; }
                }
                bar = b0 & ~0xFu;
                bus = b; dev = slot; fn = f;
            }
        }
    }
    if (!bar) {
        klog("xhci: no controller");
        return;
    }
    uint32_t pci_cmd = pci_rd_bdf(bus, dev, fn, 4);
    pci_wr_bdf(bus, dev, fn, 4, pci_cmd | 0x6); /* MEM + bus master */

    mmio = bar;
    xhci_legacy_handoff(mmio);
    uint8_t caplen = *(volatile uint8_t *)mmio;
    opl = mmio + caplen;
    rtl = mmio + (r32(mmio + 0x18) & ~0x1Fu);
    dbl = mmio + (r32(mmio + 0x14) & ~0x3u);
    uint32_t hcs1 = r32(mmio + 0x04);
    nports = (uint8_t)((hcs1 >> 24) & 0xFF);
    maxslots = (uint8_t)(hcs1 & 0xFF);

        if (!nports || !maxslots) return;

    uint32_t cmdv = r32(opl + 0x00);
    cmdv &= ~1u;                                    /* stop first */
    w32(opl + 0x00, cmdv);
    for (int i = 0; i < 100 && !(r32(opl + 0x04) & 1u); i++) wait_ms(1);
    w32(opl + 0x00, cmdv | 2u);                     /* HCRST */
    for (int i = 0; i < 100 && (r32(opl + 0x00) & 2u); i++) wait_ms(1);
    for (int i = 0; i < 100 && (r32(opl + 0x04) & (1u << 11)); i++) wait_ms(1);
    /* USBSTS 里 HSE/EINT/PCD/SSS 是 RW1C，HCE（bit12）也是；只清 0x1E 会把
       复位阶段留下的 HCE 一直挂着，看起来像"一启动就报错" */
    w32(opl + 0x04, 0x1Eu | (1u << 12));
        w32(opl + 0x08, 1u);                            /* 4 KiB pages */

    cmd = (trb_t *)aligned(CMD_TRBS * 16, 64);
    ev = (trb_t *)aligned(EV_TRBS * 16, 64);
    uint32_t *erst = (uint32_t *)aligned(16, 64);
    inctx = (uint32_t)(uintptr_t)aligned(1088, 64);
    for (int i = 0; i < MAX_DEV; i++) devctx[i] = (uint32_t)(uintptr_t)aligned(1088, 64);
    if (!cmd || !ev || !erst || !inctx) { klog("xhci: out of memory"); return; }
    memset(cmd, 0, CMD_TRBS * 16);
    memset(ev, 0, EV_TRBS * 16);
    memset((void *)(uintptr_t)inctx, 0, 1088);
    for (int i = 0; i < MAX_DEV; i++) memset((void *)(uintptr_t)devctx[i], 0, 1088);

    /* 注意：operational 寄存器偏移是 USBCMD 0x00 / USBSTS 0x04 / PAGESIZE 0x08 /
       DNCTRL 0x0C / CRCR 0x10-0x14 / DCBAAP 0x18-0x1C / CONFIG 0x20。
       之前按 0x18/0x30/0x38 写，CRCR 实际落在 DCBAAP 槽位，命令环基址一直是 0，
       控制器一启动就报 HCE，Enable Slot 必然超时。 */
    int slots = maxslots > 8 ? 8 : maxslots;
    w32(opl + 0x38, (uint32_t)slots);               /* CONFIG */
    cmd_i = 0; cmd_c = 1;
    ring_link(cmd, CMD_TRBS, cmd_c);
    w32(opl + 0x18, (uint32_t)(uintptr_t)cmd | 1u); /* CRCR lo */
    w32(opl + 0x1C, 0);                             /* CRCR hi */
        memset(dcbaa, 0, sizeof(dcbaa));
    w32(opl + 0x30, (uint32_t)(uintptr_t)dcbaa);    /* DCBAAP lo */
    w32(opl + 0x34, 0);                             /* DCBAAP hi */

    ev_i = 0; ev_c = 1;
    erst[0] = (uint32_t)(uintptr_t)ev;   /* segment base low  */
    erst[1] = 0;                         /* segment base high */
    erst[2] = EV_TRBS;                   /* segment size      */
    erst[3] = 0;
    /* 顺序按 spec 5.5.2.3.4：先 ERSTBA 给表地址，再 ERSTSZ 给条数，
       最后 ERDP 指到事件环起点。QEMU 在 ERSTBA 写入时就会校验，
       表地址和条数必须都已经就位。 */
    /* QEMU 6.2 的 interrupter 0 在 runtime+0x20 起（0x00..0x1F 只实现 MFINDEX），
       且 xhci_er_reset 只在写 ERSTBA high 时触发、要求 ERSTSZ 已经有值。
       所以顺序必须是 ERSTSZ -> ERSTBA lo -> ERSTBA hi -> ERDP。 */
    w32(rtl + 0x20 + 0x08, 1u);              /* ERSTSZ = 1 */
        w32(rtl + 0x20 + 0x10, (uint32_t)(uintptr_t)erst);   /* ERSTBA lo */
    w32(rtl + 0x20 + 0x14, 0);                           /* ERSTBA hi -> er_reset */
        w32(rtl + 0x20 + 0x18, (uint32_t)(uintptr_t)ev);     /* ERDP lo */
    w32(rtl + 0x20 + 0x1C, 0);                           /* ERDP hi */
        w32(rtl + 0x20 + 0x00, 0);               /* IMAN: polled        */

            w32(opl + 0x00, r32(opl + 0x00) | 1u);          /* run */
    for (int i = 0; i < 100 && (r32(opl + 0x04) & 1u); i++) wait_ms(1);
        present = 1;
    int found = 0;
    for (int p = 0; p < nports; p++) {
        uint32_t reg = opl + 0x400 + 16 * p;
        uint32_t st = r32(reg);
        if (!(st & (1u << 9))) {                 /* no port power yet */
            w32(reg, st | (1u << 9));
            for (int i = 0; i < 50; i++) { wait_ms(2); st = r32(reg); if (st & 1u) break; }
        }
        for (int i = 0; i < 100 && !(r32(reg) & 1u); i++) wait_ms(2);
        if (!(r32(reg) & 1u)) continue;
        port_reset(p);
        if (!(r32(opl + 0x400 + 16 * p) & 2u)) {
            klog("xhci: port %d not enabled after reset", p + 1);
            continue;
        }
        if (attach_device(p, 0, 0, 0, 0, (int)((r32(opl + 0x400 + 16 * p) >> 10) & 0xF)))
            found++;
    }
    if (!found) klog("xhci: %d port(s), nothing enumerated", nports);
    else klog("xhci: %d device(s) ready, kbd=%d ptr=%d", found, kbd_ready, ptr_ready);
    ready = 1;
}


static int dev_on_port(int port)
{
    for (int i = 0; i < MAX_DEV; i++)
        if (devs[i].used && devs[i].port == port) return i;
    return -1;
}

/* unplug: drop hub children first, then the root-port device itself */
static void remove_port(int port)
{
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < MAX_DEV; i++) {
            udev_t *u = &devs[i];
            if (!u->used || u->port != port) continue;
            if (pass == 0 && u->route == 0) continue;
            if (pass == 1 && u->route != 0) continue;
            if (u->kind == 1 && kbd_ready > 0) kbd_ready--;
            else if (u->kind == 2 && ptr_ready > 0) ptr_ready--;
            klog("xhci: port %d detached %s (slot %d)", port + 1,
                 u->kind == 3 ? "hub" : (u->kind == 1 ? "kbd" : "pointer"), u->slot);
            release_slot(u);
        }
    }
}

/* Root-hub hot plug. Runs from the desktop loop, never from the tick: the
   command ring blocks for a few ms and IRQ0 has to keep flowing. */
static void port_scan(void)
{
    for (int p = 0; p < nports; p++) {
        uint32_t reg = opl + 0x400 + 16 * p;
        uint32_t v = r32(reg);
        uint32_t chg = v & 0x00FE0000u;          /* CSC..CEC, write-1-to-clear */
        if (chg) w32(reg, (v & 0x0E00C3E0u) | chg);
        int has = dev_on_port(p);
        if ((chg & (1u << 17)) && (v & 1u) && !(v & 2u) && has < 0) {
            /* a connection change we have not serviced yet: try exactly once */
            port_reset(p);
            if (r32(reg) & 2u) {
                if (attach_device(p, 0, 0, 0, 0,
                                  (int)((r32(reg) >> 10) & 0xF)))
                    klog("xhci: port %d hot-plug attached", p + 1);
            }
        } else if (!(v & 1u) && has >= 0) {
            remove_port(p);
        }
    }
}

static uint32_t scan_ms;
void xhci_service(void)
{
    if (!ready || !smp_is_bsp()) return;   /* init scans must own the ring */
    uint32_t now = timer_uptime_ms();
    if ((uint32_t)(now - scan_ms) < 200u) return;
    scan_ms = now;
    port_scan();
}

void xhci_poll(void)
{
    if (!ready || !smp_is_bsp()) return;   /* init scans must own the ring */
    uint32_t a, b, c, d;
    int guard = 0;
    while (guard++ < 16 && ev_pop(&a, &b, &c, &d)) {
        if (((d >> 10) & 0x3F) != T_EV_TRANSFER) continue;
        int slot = (int)((d >> 24) & 0xFF);
        int epid = (int)((d >> 16) & 0x1F);
        int code = (int)((c >> 24) & 0xFF);
        for (int i = 0; i < MAX_DEV; i++) {
            udev_t *u = &devs[i];
            if (!u->used || u->slot != slot || u->dci != epid) continue;
            if (code == 1 || code == 13) {
                if (u->kind == 1) report_kbd(u);
                else report_ptr(u);
                arm_ep(u);
            } else if (code == 6) {
                klog("xhci: slot %d ep %d stalled", slot, epid);   /* stop re-arming */
            } else {
                arm_ep(u);
            }
        }
    }
}

int xhci_present(void) { return present; }
