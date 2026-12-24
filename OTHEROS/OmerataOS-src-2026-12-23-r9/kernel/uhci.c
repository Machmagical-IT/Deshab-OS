#include "kstd.h"
#include "irq.h"
#include "drivers.h"
#include "smp.h"

/* Minimal UHCI host controller + HID boot-protocol tablet.
   Enough for QEMU's usb-tablet: one control queue for enumeration, then one
   interrupt queue for 6-byte absolute pointer reports.  PS/2 stays alive. */

#define UHCI_CMD    0x00
#define UHCI_STS    0x02
#define UHCI_INTR   0x04
#define UHCI_FRNUM  0x06
#define UHCI_FLBASE 0x08
#define UHCI_SOF    0x0A
#define UHCI_PORT   0x10

#define TD_ACTIVE   (1u << 23)
#define TD_STALL    (1u << 22)
#define TD_BUFERR   (1u << 21)
#define TD_NAK      (1u << 19)
#define TD_LS       (1u << 26)

typedef struct td {
    volatile uint32_t next;
    volatile uint32_t alt;
    volatile uint32_t token;
    volatile uint32_t buf[4];
    volatile uint32_t sw[4];
} __attribute__((aligned(16))) td_t;

typedef struct qh {
    volatile uint32_t head;
    volatile uint32_t element;
    volatile uint32_t reserved[2];
} __attribute__((aligned(16))) qh_t;

static uint16_t io;
static uint32_t *fl;
static qh_t *cqh, *iqh;
static td_t *setup_td, *data_td, *status_td, *int_td;
static uint8_t setup_buf[8] __attribute__((aligned(16)));
static uint8_t data_buf[64] __attribute__((aligned(16)));
static uint8_t report[8] __attribute__((aligned(16)));
static uint8_t ep_in = 1, iface = 0;
static volatile int ready;
static int low_speed;
static int present;
static int last_buttons;

static inline uint16_t rw(uint16_t off) { return inw(io + off); }
static inline void ww(uint16_t off, uint16_t v) { outw(io + off, v); }

static uint32_t pci_read32(uint8_t slot, uint8_t func, uint8_t off)
{
    outl(0xCF8, 0x80000000u | ((uint32_t)slot << 11) |
                ((uint32_t)func << 8) | (off & 0xFC));
    return inl(0xCFC);
}
static void pci_write32(uint8_t slot, uint8_t func, uint8_t off, uint32_t v)
{
    outl(0xCF8, 0x80000000u | ((uint32_t)slot << 11) |
                ((uint32_t)func << 8) | (off & 0xFC));
    outl(0xCFC, v);
}

static void wait_ms(int ms) { timer_delay_ms((uint32_t)ms); }

static void td_arm(td_t *t, uint32_t pid, uint32_t dev, uint32_t ep,
                   uint32_t toggle, uint32_t len, void *buf, td_t *next)
{
    t->next = next ? ((uint32_t)next) : 1u;
    /* LS and the retry counter live in the status dword, not in the token.
       With C_ERR left at 0 the controller retires the TD on the first NAK,
       which showed up as a stall on the very first GET_DESCRIPTOR. */
    t->alt = TD_ACTIVE | (3u << 27) | (low_speed ? TD_LS : 0);
    /* MaxLen is "bytes - 1"; a zero-length stage must encode 0x7FF */
    uint32_t ml = len ? (len - 1u) : 0x7FFu;
    t->token = pid | (dev << 8) | (ep << 15) | (toggle << 19) | (ml << 21);
    t->buf[0] = buf ? (uint32_t)buf : 0;
    t->buf[1] = t->buf[2] = t->buf[3] = 0;
    t->sw[0] = t->sw[1] = t->sw[2] = t->sw[3] = 0;
}

static int td_done(td_t *t)
{
    for (int i = 0; i < 3000; i++) {
        if (!(t->alt & TD_ACTIVE))
            return (t->alt & (TD_STALL | TD_BUFERR | (1u << 20) | (1u << 18) | (1u << 17))) ? -1 : 0;
        wait_ms(1);
    }
    return -2;
}

static int control(uint32_t dev, uint8_t bm, uint8_t req, uint16_t val,
                   uint16_t idx, uint16_t len, void *buf, int in)
{
    setup_buf[0] = bm; setup_buf[1] = req;
    setup_buf[2] = (uint8_t)val; setup_buf[3] = (uint8_t)(val >> 8);
    setup_buf[4] = (uint8_t)idx; setup_buf[5] = (uint8_t)(idx >> 8);
    setup_buf[6] = (uint8_t)len; setup_buf[7] = (uint8_t)(len >> 8);

    if (len) {
        td_arm(data_td, in ? 0x69 : 0xE1, dev, 0, 1, len, buf, status_td);
        td_arm(setup_td, 0x2D, dev, 0, 0, 8, setup_buf, data_td);
        td_arm(status_td, in ? 0xE1 : 0x69, dev, 0, 1, 0, 0, 0);
    } else {
        td_arm(setup_td, 0x2D, dev, 0, 0, 8, setup_buf, status_td);
        /* no data stage: the status handshake is always device->host (IN).
           Sending OUT here left SET_ADDRESS unacknowledged, so every later
           transfer to the new address timed out. */
        td_arm(status_td, in ? 0xE1 : 0x69, dev, 0, 1, 0, 0, 0);
    }
    cqh->element = (uint32_t)setup_td;
    int rr = td_done(status_td);
    if (rr != 0) klog("uhci: ctrl %x/%d ret=%d alt=%x tok=%x", bm, req, rr, setup_td->alt, setup_td->token);
    return rr;
}

static int get_desc(uint32_t dev, uint8_t type, uint8_t idx, void *buf, uint16_t len)
{
    return control(dev, 0x80, 6, (uint16_t)((type << 8) | idx), 0, len, buf, 1);
}

static void port_reset(uint16_t p)
{
    uint16_t v = rw(p);
    if (!(v & 1)) return;
    ww(p, (uint16_t)(v | 0x0200));
    wait_ms(50);
    ww(p, (uint16_t)(v & ~0x0200));
    wait_ms(10);
    /* clear suspend + change bits, then enable the port */
    ww(p, 0x0000);
    wait_ms(4);
    ww(p, 0x0004);
    wait_ms(24);
}

static int find_ep(const uint8_t *cfg, int len, uint8_t *ep, uint8_t *ifc)
{
    int off = 0;
    while (off + 2 <= len) {
        int blen = cfg[off], type = cfg[off + 1];
        if (blen < 2) break;
        if (type == 4 && off + 9 <= len) *ifc = cfg[off + 2];
        if (type == 5 && off + 7 <= len) {
            uint8_t addr = cfg[off + 2], attr = cfg[off + 3];
            if ((addr & 0x80) && (attr & 3) == 3) { *ep = addr & 0x0F; return 1; }
        }
        off += blen;
    }
    return 0;
}

void uhci_init(void)
{
    uint16_t base = 0;
    for (int slot = 0; slot < 32 && !base; slot++) {
        for (int func = 0; func < 8 && !base; func++) {
            uint32_t id = pci_read32((uint8_t)slot, (uint8_t)func, 0);
            if ((id & 0xFFFF) == 0xFFFF) continue;
            uint32_t cls = pci_read32((uint8_t)slot, (uint8_t)func, 8);
            if ((cls >> 24) != 0x0C || ((cls >> 16) & 0xFF) != 0x03 || ((cls >> 8) & 0xFF) != 0x00) continue;
            uint32_t bar = pci_read32((uint8_t)slot, (uint8_t)func, 0x20) & ~0x1F;
            if (!bar) continue;
            uint32_t cmd = pci_read32((uint8_t)slot, (uint8_t)func, 4);
            pci_write32((uint8_t)slot, (uint8_t)func, 4, cmd | 7);
            base = (uint16_t)(bar & 0xFFE0);
        }
    }
    if (!base) { klog("uhci: no controller"); return; }
    io = base;
    present = 1;

    ww(UHCI_CMD, 0);
    wait_ms(20);
    ww(UHCI_CMD, 0x0002);              /* HC reset */
    for (int i = 0; i < 50 && (rw(UHCI_CMD) & 0x0002); i++) wait_ms(1);
    ww(UHCI_CMD, 0x0040);              /* configure */
    ww(UHCI_INTR, 0);
    ww(UHCI_STS, 0xFFFF);

    fl = (uint32_t *)(((uint32_t)kmalloc(4096 + 4096) + 4095) & ~4095u);
    cqh = (qh_t *)(((uint32_t)kmalloc(sizeof(qh_t) + 16) + 15) & ~15u);
    iqh = (qh_t *)(((uint32_t)kmalloc(sizeof(qh_t) + 16) + 15) & ~15u);
    setup_td = (td_t *)(((uint32_t)kmalloc(sizeof(td_t) + 16) + 15) & ~15u);
    data_td = (td_t *)(((uint32_t)kmalloc(sizeof(td_t) + 16) + 15) & ~15u);
    status_td = (td_t *)(((uint32_t)kmalloc(sizeof(td_t) + 16) + 15) & ~15u);
    int_td = (td_t *)(((uint32_t)kmalloc(sizeof(td_t) + 16) + 15) & ~15u);
    if (!fl || !cqh || !iqh || !setup_td || !data_td || !status_td || !int_td) {
        klog("uhci: out of memory"); present = 0; return;
    }

    for (int i = 0; i < 1024; i++) fl[i] = 1u;
    klog("uhci: fl=%x cqh=%x setup=%x data=%x status=%x int=%x", (unsigned)fl,
         (unsigned)cqh, (unsigned)setup_td, (unsigned)data_td, (unsigned)status_td, (unsigned)int_td);
    cqh->head = 1u; cqh->element = 1u;
    iqh->head = 1u; iqh->element = 1u;
    fl[0] = (uint32_t)cqh | 2u;
    outl(io + UHCI_FLBASE, (uint32_t)fl);
    klog("uhci: wrote flbase %x -> read %x", (unsigned)fl, (unsigned)inl(io + UHCI_FLBASE));
    ww(UHCI_FRNUM, 0);
    ww(UHCI_SOF, 0x40);
    ww(UHCI_CMD, 0x0001 | 0x0040 | 0x0080);   /* run, configure, 64-byte packets */
    outl(io + UHCI_FLBASE, (uint32_t)fl);
    wait_ms(10);
    klog("uhci: cmd=%x sts=%x fl=%x fr=%x cqh=%x", rw(UHCI_CMD), rw(UHCI_STS),
         (unsigned)inl(io + UHCI_FLBASE), rw(UHCI_FRNUM), (unsigned)cqh);

    for (int p = 0; p < 2; p++) {
        uint16_t po = UHCI_PORT + p * 2;
        klog("uhci: port %d sc=%x", p + 1, rw(po));
        if (!(rw(po) & 1)) continue;
        port_reset(po);
        wait_ms(30);
        uint16_t v = rw(po);
        klog("uhci: port %d after reset sc=%x", p + 1, v);
        if (!(v & 1)) continue;
        low_speed = (v & 0x0002) ? 1 : 0;
        klog("uhci: port %d speed=%s", p + 1, low_speed ? "low" : "full");

        uint8_t devdesc[18];
        if (get_desc(0, 1, 0, devdesc, 8) != 0) continue;
        uint8_t mps = devdesc[7] ? devdesc[7] : 8;
        if (get_desc(0, 1, 0, devdesc, 18) != 0) continue;
        if (control(0, 0x00, 5, 1, 0, 0, 0, 0) != 0) continue;
        wait_ms(15);

        uint8_t cfg9[9];
        if (get_desc(1, 2, 0, cfg9, 9) != 0) continue;
        uint16_t total = cfg9[2] | ((uint16_t)cfg9[3] << 8);
        if (total < 9 || total > 255) total = 64;
        uint8_t cfg[256];
        if (get_desc(1, 2, 0, cfg, total) != 0) continue;
        uint8_t ep = 0;
        if (!find_ep(cfg, total, &ep, &iface)) continue;
        if (control(1, 0x00, 9, 1, 0, 0, 0, 0) != 0) continue;
        control(1, 0x21, 0x0B, 0, iface, 0, 0, 0);      /* boot protocol */
        control(1, 0x21, 0x0A, 0, iface, 0, 0, 0);      /* idle, 0 */
        ep_in = ep;

        iqh->head = 1u;
        td_arm(int_td, 0x69, 1, ep_in, 1, 6, report, 0);
        iqh->element = (uint32_t)int_td;
        for (int i = 0; i < 1024; i++) fl[i] = (uint32_t)iqh | 2u;
        ready = 1;
        /* the first absolute report is what switches the pointer over; until
           then PS/2 stays live so a silent tablet cannot freeze the cursor */
        klog("uhci: usb-tablet iface %d ep 0x8%x, %dx%d descriptor mps %d",
             iface, ep_in, devdesc[12] | (devdesc[13] << 8),
             devdesc[14] | (devdesc[15] << 8), mps);
        (void)mps;
        return;
    }
    klog("uhci: controller at 0x%x, no tablet on ports", base);
    present = 0;
}

void uhci_poll(void)
{
    if (!smp_is_bsp()) return;   /* one UHCI owner: never let an AP touch it */
    if (!ready || !int_td) return;
    if (int_td->alt & TD_ACTIVE) return;
    if (!(int_td->alt & (TD_STALL | TD_BUFERR))) {
        int buttons = report[0] & 7;
        int x = report[1] | ((int)report[2] << 8);
        int y = report[3] | ((int)report[4] << 8);
        if (x > 32767) x = 32767;
        if (y > 32767) y = 32767;
        if (buttons != last_buttons || 1) {
            mouse_set_absolute(x, y, buttons);
            last_buttons = buttons;
        }
    }
    report[0] = report[1] = report[2] = report[3] = report[4] = report[5] = 0;
    td_arm(int_td, 0x69, 1, ep_in, 1, 6, report, 0);
    iqh->element = (uint32_t)int_td;
}

int uhci_present(void) { return present; }
