#include "kstd.h"
#include "gfx.h"

/* Virtio-GPU 2D backend.  The device is driven through the modern PCI
   common/notify capability pair: one control queue, one B8G8R8A8 resource,
   TRANSFER_TO_HOST_2D + RESOURCE_FLUSH per frame. */

#define VGPU_FB_ADDR   0x05000000u          /* 80 MiB: outside heap/app windows */
#define VGPU_QUEUE     0x05301000u
#define VGPU_W 1024
#define VGPU_H 768

#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO       0x0100
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D     0x0101
#define VIRTIO_GPU_CMD_SET_SCANOUT            0x0103
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH         0x0104
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D    0x0105
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106

#define RESP_OK_NODATA    0x1100u
#define RESP_OK_DISPLAY   0x1101u

typedef struct { uint32_t type, flags; uint64_t fence; uint32_t ctx, pad; } __attribute__((packed)) ghdr_t;
typedef struct { uint32_t x, y, w, h; } __attribute__((packed)) grect_t;
typedef struct { ghdr_t h; uint32_t rid, format, rw, rh; } __attribute__((packed)) gcreate_t;
typedef struct { ghdr_t h; uint32_t rid, nr; } __attribute__((packed)) gattach_t;
typedef struct { uint64_t addr; uint32_t len, pad; } __attribute__((packed)) gentry_t;
typedef struct { ghdr_t h; grect_t r; uint32_t scanout, rid; } __attribute__((packed)) gscan_t;
typedef struct { ghdr_t h; grect_t r; uint64_t off; uint32_t rid, pad; } __attribute__((packed)) gxfer_t;
typedef struct { ghdr_t h; grect_t r; uint32_t rid, pad; } __attribute__((packed)) gflush_t;

typedef struct { uint64_t addr; uint32_t len; uint16_t flags, next; } __attribute__((packed)) d_t;
typedef struct { uint16_t flags, idx; uint16_t ring[256]; } __attribute__((packed)) a_t;
typedef struct { uint16_t flags, idx; uint32_t id, len; } __attribute__((packed)) ue_t;
typedef struct { uint16_t flags, idx; ue_t ring[256]; } __attribute__((packed)) u_t;

static uint32_t common, notify;
static uint16_t notify_off, qsz;
static int ready, resource_ok;
static uint16_t av_idx, last_used;

static d_t *desc;
static a_t *avail;
static u_t *used;

static uint32_t *const gpu_fb = (uint32_t *)VGPU_FB_ADDR;

static ghdr_t req;
static uint8_t resp[1024] __attribute__((aligned(16)));

static uint32_t pci_addr(uint8_t b, uint8_t s, uint8_t f, uint8_t o)
{
    return 0x80000000u | ((uint32_t)b << 16) | ((uint32_t)s << 11) |
           ((uint32_t)f << 8) | (o & 0xFC);
}
static uint32_t pci_r32(uint8_t b, uint8_t s, uint8_t f, uint8_t o)
{
    outl(0xCF8, pci_addr(b, s, f, o)); return inl(0xCFC);
}
static uint16_t pci_r16(uint8_t b, uint8_t s, uint8_t f, uint8_t o)
{
    uint32_t v = pci_r32(b, s, f, o & 0xFC);
    return (uint16_t)((v >> ((o & 2) * 8)) & 0xFFFF);
}
static uint8_t pci_r8(uint8_t b, uint8_t s, uint8_t f, uint8_t o)
{
    uint32_t v = pci_r32(b, s, f, o & 0xFC);
    return (uint8_t)((v >> ((o & 3) * 8)) & 0xFF);
}
static void pci_w16(uint8_t b, uint8_t s, uint8_t f, uint8_t o, uint16_t v)
{
    outl(0xCF8, pci_addr(b, s, f, o & 0xFC));
    outl(0xCFC, ((uint32_t)v) << ((o & 2) * 8));
}

static void c8(uint16_t o, uint8_t v)  { *(volatile uint8_t *)(common + o) = v; }
static uint8_t cr8(uint16_t o)         { return *(volatile uint8_t *)(common + o); }
static void c16(uint16_t o, uint16_t v){ *(volatile uint16_t *)(common + o) = v; }
static uint16_t cr16(uint16_t o)       { return *(volatile uint16_t *)(common + o); }
static void c32(uint16_t o, uint32_t v){ *(volatile uint32_t *)(common + o) = v; }
static uint32_t cr32(uint16_t o)       { return *(volatile uint32_t *)(common + o); }
static void c64(uint16_t o, uint64_t v){ *(volatile uint64_t *)(common + o) = v; }

static uint64_t bar_addr(uint8_t b, uint8_t s, uint8_t f, int bar)
{
    uint32_t lo = pci_r32(b, s, f, (uint8_t)(0x10 + 4 * bar));
    uint64_t a = lo & 0xFFFFFFF0u;
    if ((lo & 0x6) == 0x4 && bar < 5) {
        uint32_t hi = pci_r32(b, s, f, (uint8_t)(0x10 + 4 * (bar + 1)));
        a |= ((uint64_t)hi << 32);
    }
    return a;
}

static int setup_queue(void)
{
    c16(0x16, 0);
    qsz = cr16(0x18);
    if (qsz > 256) qsz = 256;
    if (qsz < 8) return -1;
    notify_off = cr16(0x1e);

    desc  = (d_t *)VGPU_QUEUE;
    avail = (a_t *)(VGPU_QUEUE + 0x1000);
    used  = (u_t *)(VGPU_QUEUE + 0x2000);
    for (int i = 0; i < 0x3000; i++) ((uint8_t *)VGPU_QUEUE)[i] = 0;

    c64(0x20, (uint64_t)(uint32_t)desc);
    c64(0x28, (uint64_t)(uint32_t)avail);
    c64(0x30, (uint64_t)(uint32_t)used);
    c16(0x1a, 0xFFFF);
    c16(0x1c, 1);
    return 0;
}

static int submit(void *rq, uint32_t rlen, uint32_t want)
{
    for (int i = 0; i < 512; i++) resp[i] = 0;
    desc[0].addr = (uint64_t)(uint32_t)rq;
    desc[0].len = rlen;
    desc[0].flags = 1;
    desc[0].next = 1;
    desc[1].addr = (uint64_t)(uint32_t)resp;
    desc[1].len = 512;
    desc[1].flags = 2;
    desc[1].next = 0;

    uint16_t slot = av_idx % qsz;
    avail->ring[slot] = 0;
    __asm__ volatile("mfence" ::: "memory");
    avail->idx = (uint16_t)(av_idx + 1);
    __asm__ volatile("mfence" ::: "memory");
    *(volatile uint16_t *)(notify + notify_off * 4) = 0;

    av_idx++;
    for (volatile int spin = 0; spin < 20000000; spin++) {
        __asm__ volatile("pause");
        if (used->idx != last_used) break;
    }
    if (used->idx == last_used) {
        klog("vgpu: submit timeout used=%u avail=%u", used->idx, avail->idx);
        return -2;
    }
    last_used = used->idx;
    uint32_t rt = *(uint32_t *)resp;
    if (rt != want && rt != RESP_OK_NODATA) {
        klog("vgpu: resp type=%x want=%x len=%u", rt, want, rlen);
        return -3;
    }
    return 0;
}

static int cmd_create(void)
{
    gcreate_t c;
    c.h.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    c.h.flags = 0; c.h.fence = 0; c.h.ctx = 0; c.h.pad = 0;
    c.rid = 1; c.format = 1;
    c.rw = VGPU_W; c.rh = VGPU_H;
    return submit(&c, sizeof(c), RESP_OK_NODATA);
}
static int cmd_attach(void)
{
    struct { gattach_t a; gentry_t e; } __attribute__((packed)) c;
    c.a.h.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    c.a.h.flags = 0; c.a.h.fence = 0; c.a.h.ctx = 0; c.a.h.pad = 0;
    c.a.rid = 1; c.a.nr = 1;
    c.e.addr = VGPU_FB_ADDR; c.e.len = VGPU_W * VGPU_H * 4; c.e.pad = 0;
    return submit(&c, sizeof(c), RESP_OK_NODATA);
}
static int cmd_scanout(void)
{
    gscan_t c;
    c.h.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    c.h.flags = 0; c.h.fence = 0; c.h.ctx = 0; c.h.pad = 0;
    c.r.x = 0; c.r.y = 0; c.r.w = VGPU_W; c.r.h = VGPU_H;
    c.scanout = 0; c.rid = 1;
    return submit(&c, sizeof(c), RESP_OK_NODATA);
}
static int cmd_xfer_flush(void)
{
    gxfer_t x;
    x.h.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    x.h.flags = 0; x.h.fence = 0; x.h.ctx = 0; x.h.pad = 0;
    x.r.x = 0; x.r.y = 0; x.r.w = VGPU_W; x.r.h = VGPU_H;
    x.off = 0; x.rid = 1; x.pad = 0;
    int rc = submit(&x, sizeof(x), RESP_OK_NODATA);
    if (rc) return rc;
    gflush_t f;
    f.h.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    f.h.flags = 0; f.h.fence = 0; f.h.ctx = 0; f.h.pad = 0;
    f.r.x = 0; f.r.y = 0; f.r.w = VGPU_W; f.r.h = VGPU_H;
    f.rid = 1; f.pad = 0;
    return submit(&f, sizeof(f), RESP_OK_NODATA);
}

int vgpu_init(void)
{
    uint8_t bus = 0, slot = 0, func = 0;
    int found = 0;
    for (int b = 0; b < 256 && !found; b++)
        for (int s = 0; s < 32 && !found; s++)
            for (int f = 0; f < 8; f++) {
                uint32_t id = pci_r32((uint8_t)b, (uint8_t)s, (uint8_t)f, 0);
                if ((id & 0xFFFF) != 0x1AF4) continue;
                uint16_t dev = (uint16_t)(id >> 16);
                if (dev == 0x1050 || dev == 0x1049) {
                    bus = (uint8_t)b; slot = (uint8_t)s; func = (uint8_t)f;
                    found = 1; break;
                }
            }
    if (!found) { klog("vgpu: no virtio-gpu"); return -1; }

    uint16_t cmd = pci_r16(bus, slot, func, 0x04);
    pci_w16(bus, slot, func, 0x04, (uint16_t)(cmd | 0x6));
    uint16_t st = pci_r16(bus, slot, func, 0x06);
    if (!(st & 0x10)) { klog("vgpu: no capability list"); return -1; }

    uint8_t cap = pci_r8(bus, slot, func, 0x34);
    uint32_t cbase = 0, nbase = 0;
    while (cap && cap != 0xFF) {
        uint8_t id = pci_r8(bus, slot, func, cap);
        uint8_t len = pci_r8(bus, slot, func, (uint8_t)(cap + 2));
        if (id == 0x09 && len >= 16) {
            uint8_t type = pci_r8(bus, slot, func, (uint8_t)(cap + 3));
            uint8_t bar = pci_r8(bus, slot, func, (uint8_t)(cap + 4));
            uint32_t off = pci_r32(bus, slot, func, (uint8_t)(cap + 8));
            if (type == 1) cbase = (uint32_t)(bar_addr(bus, slot, func, bar) + off);
            if (type == 2) nbase = (uint32_t)(bar_addr(bus, slot, func, bar) + off);
        }
        cap = pci_r8(bus, slot, func, (uint8_t)(cap + 1));
    }
    if (!cbase || !nbase) { klog("vgpu: missing cfg caps"); return -1; }
    common = cbase; notify = nbase;

    c8(0x14, 0);
    for (volatile int i = 0; i < 100000; i++) __asm__ volatile("pause");
    c8(0x14, 1);
    c8(0x14, 3);

    c32(0x00, 0); uint32_t flo = cr32(0x04);
    c32(0x00, 1); uint32_t fhi = cr32(0x04);
    if (!(fhi & 1)) { klog("vgpu: VIRTIO_F_VERSION_1 missing"); return -1; }
    c32(0x08, 0); c32(0x0c, 0);
    c32(0x08, 1); c32(0x0c, 1);
    c16(0x10, 0xFFFF);
    c8(0x14, 0x0B);
    if (!(cr8(0x14) & 0x08)) { klog("vgpu: features rejected"); return -1; }
    (void)flo;

    if (setup_queue()) { klog("vgpu: queue setup failed"); return -1; }
    c8(0x14, 0x0F);
    ready = 1;

    ghdr_t q; q.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO; q.flags = 0;
    q.fence = 0; q.ctx = 0; q.pad = 0;
    int rc = submit(&q, sizeof(q), RESP_OK_DISPLAY);
    klog("vgpu: display info rc=%d qsz=%u noff=%u", rc, qsz, notify_off);
    if (rc) { ready = 0; return -1; }

    if (cmd_create())  { klog("vgpu: create2d failed"); ready = 0; return -1; }
    if (cmd_attach())  { klog("vgpu: attach failed"); ready = 0; return -1; }
    if (cmd_scanout()) { klog("vgpu: scanout failed"); ready = 0; return -1; }
    resource_ok = 1;
    klog("vgpu: resource 1024x768 B8G8R8A8 ready");
    return 0;
}

int vgpu_active(void) { return ready && resource_ok; }
uint32_t *vgpu_framebuffer(void) { return gpu_fb; }
int vgpu_width(void) { return VGPU_W; }
int vgpu_height(void) { return VGPU_H; }

void vgpu_present(void)
{
    static int last;
    if (!ready || !resource_ok) return;
    int rc = cmd_xfer_flush();
    if (rc && last < 3) { klog("vgpu: present rc=%d", rc); last++; }
}
