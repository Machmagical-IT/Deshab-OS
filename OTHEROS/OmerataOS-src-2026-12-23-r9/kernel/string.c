#include "kstd.h"
#include "klog.h"
#include "cpu.h"
#include "layout.h"
#include "ksec.h"

void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    uint32_t v = (uint8_t)c;
    v = v | (v << 8); v = v | (v << 16);
    while (n && (((uint32_t)(size_t)d) & 3u)) { *d++ = (uint8_t)c; n--; }
    uint32_t *w = (uint32_t *)d;
    while (n >= 16) { w[0] = v; w[1] = v; w[2] = v; w[3] = v; w += 4; n -= 16; }
    while (n >= 4) { *w++ = v; n -= 4; }
    d = (uint8_t *)w;
    while (n--) *d++ = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (((((uint32_t)(size_t)d) | ((uint32_t)(size_t)s)) & 3u) == 0) {
        uint32_t *dw = (uint32_t *)d;
        const uint32_t *sw = (const uint32_t *)s;
        while (n >= 16) { dw[0] = sw[0]; dw[1] = sw[1]; dw[2] = sw[2]; dw[3] = sw[3]; dw += 4; sw += 4; n -= 16; }
        while (n >= 4) { *dw++ = *sw++; n -= 4; }
        d = (uint8_t *)dw; s = (const uint8_t *)sw;
    }
    while (n--) *d++ = *s++;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
    return 0;
}

size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

char *strstr(const char *h, const char *n)
{
    if (!n || !*n) return (char *)h;
    for (; *h; h++) {
        const char *a = h, *b = n;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return (char *)h;
    }
    return 0;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;
    while ((*d++ = *src++)) ;
    return dst;
}

char *strncpy(char *dst, const char *src, size_t n)
{
    size_t i = 0;
    for (; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = 0;
    return dst;
}

int atoi(const char *s)
{
    int v = 0, neg = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

/* ------------------------------------------------------------------ heap */
#define HEAP_BASE  KERNEL_HEAP1_BASE
/* the compositor needs five full-screen surfaces (wallpaper, its blur cache,
   the back buffer and two blur scratch planes); the old 18 MiB ceiling made
   the last allocation fail, so keep the heap just below the ring3 app base */
#define HEAP_LIMIT KERNEL_HEAP1_END
/* Every block carries a 16-byte header so kfree can put it back on a
   first-fit list.  Payloads stay 16-byte aligned: callers that want 4 KiB or
   64-byte tables still round the pointer up themselves. */
#define BLK_MAGIC 0x4F4D524Cu          /* "OMRL" */
#define BLK_HDR   16u
#define BLK_GUARD 16u                  /* r7: tail canary (4 dwords), keeps 16-byte stride */
#define BLK_GUARD_MAGIC 0x5AFEC0DEu
#define BLK_FREED_BYTE  0xDDu          /* poison written over freed payloads */

typedef struct blk {
    uint32_t magic;
    uint32_t size;                 /* payload bytes, 16-aligned */
    struct blk *next;              /* free-list link */
    uint32_t used;                 /* 1 while allocated */
} blk_t;

static uint32_t heap_ptr = HEAP_BASE;
static uint32_t heap2_base, heap2_ptr, heap2_limit;
static blk_t *heap_free = 0;
static spin_t heap_lock = SPIN_INIT;
static uint32_t heap_ovf_log, heap_dfree_log, heap_badfree_log;

/* Physical distance between one block header and the next.  r7 adds the
   8-byte guard between payload and next header. */
static uint32_t blk_stride(const blk_t *b) { return BLK_HDR + b->size + BLK_GUARD; }

static void blk_arm_guard(blk_t *b)
{
    uint32_t *g = (uint32_t *)((uint8_t *)b + BLK_HDR + b->size);
    uint32_t k = ((uint32_t)b) ^ BLK_GUARD_MAGIC;
    g[0] = BLK_GUARD_MAGIC;
    g[1] = k;
    g[2] = k ^ 0xA5A5A5A5u;
    g[3] = ~k;
}

static int blk_guard_ok(const blk_t *b)
{
    const uint32_t *g = (const uint32_t *)((const uint8_t *)b + BLK_HDR + b->size);
    uint32_t k = ((uint32_t)b) ^ BLK_GUARD_MAGIC;
    return g[0] == BLK_GUARD_MAGIC && g[1] == k && g[2] == (k ^ 0xA5A5A5A5u) && g[3] == ~k;
}

/* RAM above the ring3 window goes into a second bump arena.  The first
   31 MiB arena stays where it is so existing APP_BASE images and the
   virtio-GPU scratch windows keep their layout. */
void heap_init(uint32_t ram_bytes)
{
    if (ram_bytes < 0x08000000u) ram_bytes = 0x08000000u; /* 128 MiB floor */
    if (ram_bytes > 0x80000000u) ram_bytes = 0x80000000u;
    uint32_t end = ram_bytes - 0x01000000u;                 /* keep 16 MiB */
    if (end > 0x7F000000u) end = 0x7F000000u;
    if (end > 0x07000000u) {
        heap2_base = 0x06000000u;                           /* 96 MiB */
        heap2_ptr = heap2_base;
        heap2_limit = end;
    }
    klog("heap: arena1=%u MiB arena2=%u..%u MiB ram=%u MiB guard=on",
         (unsigned)((HEAP_LIMIT - HEAP_BASE) >> 20),
         (unsigned)(heap2_base >> 20), (unsigned)(heap2_limit >> 20),
         (unsigned)(ram_bytes >> 20));
}

void *kmalloc(size_t size)
{
    if (!size) size = 1;
    if (size > 0x7FFFFF00u) return NULL;
    size = (size + 15) & ~15u;
    uint32_t flags = cpu_irq_save();
    spin_lock(&heap_lock);
    blk_t *b = heap_free, **pp = &heap_free;
    while (b) {
        if (b->size >= (uint32_t)size) {
            *pp = b->next;
            b->next = 0;
            b->used = 1;
            /* r7: split an oversized free block instead of handing the whole
               thing to a tiny request.  Besides cutting waste this keeps the
               tail canary right after the bytes the caller asked for, so a
               one-byte overflow lands on the guard. */
            if (b->size >= (uint32_t)size + BLK_HDR + BLK_GUARD + 16u) {
                blk_t *rest = (blk_t *)((uint8_t *)b + BLK_HDR + (uint32_t)size + BLK_GUARD);
                rest->magic = BLK_MAGIC;
                rest->size = b->size - (uint32_t)size - BLK_GUARD - BLK_HDR;
                rest->used = 0;
                rest->next = heap_free;
                heap_free = rest;
                b->size = (uint32_t)size;
            }
            break;
        }
        pp = &b->next;
        b = b->next;
    }
    if (!b) {
        uint32_t need = BLK_HDR + (uint32_t)size + BLK_GUARD;
        uint32_t at = 0;
        if (need <= HEAP_LIMIT - heap_ptr) {
            at = heap_ptr;
            heap_ptr += need;
        } else if (heap2_limit && need <= heap2_limit - heap2_ptr) {
            at = heap2_ptr;
            heap2_ptr += need;
        }
        if (!at) {
            spin_unlock(&heap_lock);
            cpu_flags_restore(flags);
            return NULL;
        }
        b = (blk_t *)at;
        b->magic = BLK_MAGIC;
        b->size = (uint32_t)size;
        b->next = 0;
        b->used = 1;
    }
    blk_arm_guard(b);
    spin_unlock(&heap_lock);
    void *p = (void *)((uint32_t)b + BLK_HDR);
    memset(p, 0, size);
    cpu_flags_restore(flags);
    return p;
}

/* Walk the heap in address order and merge a free block with the free block
   that physically follows it.  A pure first-fit list alone would keep every
   hole forever: eight 4 KiB frees never add up to one 32 KiB request. */
static void heap_coalesce(void)
{
    uint32_t q = HEAP_BASE;
    while (q + BLK_HDR <= heap_ptr) {
        blk_t *b = (blk_t *)q;
        if (b->magic != BLK_MAGIC) break;
        if (b->size == 0 || (b->size & 15u)) break;
        uint32_t nq = q + blk_stride(b);
        if (nq < q || nq > heap_ptr) break;
        if (!b->used && nq + BLK_HDR <= heap_ptr) {
            blk_t *nb = (blk_t *)nq;
            if (nb->magic == BLK_MAGIC && !nb->used && nb->size && !(nb->size & 15u)) {
                blk_t **pp = &heap_free;
                while (*pp && *pp != nb) pp = &(*pp)->next;
                if (*pp) *pp = nb->next;
                b->size += BLK_GUARD + BLK_HDR + nb->size;
                blk_arm_guard(b);
                continue;                 /* try to swallow the next one too */
            }
        }
        q = nq;
    }
}

void kfree(void *p)
{
    uint32_t v = (uint32_t)p;
    int in1 = (p && v >= HEAP_BASE && v < HEAP_LIMIT);
    int in2 = (p && heap2_limit && v >= heap2_base && v < heap2_limit);
    if (!in1 && !in2) {
        /* r7: freeing NULL stays a no-op; any other foreign pointer is a bug
           or an attack and is counted instead of silently ignored. */
        if (p) {
            sec_event(SEC_EV_HEAP_BADFREE);
            if (heap_badfree_log++ < 4)
                klog("heap: kfree ignored non-heap pointer %x", (unsigned)v);
        }
        return;
    }
    blk_t *b = (blk_t *)(v - BLK_HDR);
    uint32_t arena_left = in1 ? (HEAP_LIMIT - (uint32_t)b) : (heap2_limit - (uint32_t)b);
    if (b->magic != BLK_MAGIC || b->size == 0 || (b->size & 15u) || blk_stride(b) > arena_left) {
        sec_event(SEC_EV_HEAP_BADFREE);
        if (heap_badfree_log++ < 4)
            klog("heap: kfree rejected corrupt header at %x (magic=%x size=%x)",
                 (unsigned)v, (unsigned)b->magic, (unsigned)b->size);
        return;
    }
    if (!b->used) {
        /* double free: the block is already on the free list */
        sec_event(SEC_EV_HEAP_DFREE);
        if (heap_dfree_log++ < 4)
            klog("heap: double free blocked at %x", (unsigned)v);
        return;
    }
    if (!blk_guard_ok(b)) {
        /* the 8 bytes past the payload no longer match: someone wrote past
           the end of this allocation (or underflowed a neighbouring one) */
        sec_event(SEC_EV_HEAP_OVF);
        if (heap_ovf_log++ < 8)
            klog("heap: tail canary broken for block %x (size %u) - overflow detected",
                 (unsigned)v, (unsigned)b->size);
    }
    uint32_t flags = cpu_irq_save();
    spin_lock(&heap_lock);
    memset(p, (int)BLK_FREED_BYTE, b->size);       /* poison: catch use-after-free */
    b->used = 0;
    b->next = heap_free;
    heap_free = b;
    if (in1) heap_coalesce();
    spin_unlock(&heap_lock);
    cpu_flags_restore(flags);
}

/* r7: payload size of a live heap block (0 for pointers that are not one).
   Used by the heap guard self-test to locate the exact canary offset. */
uint32_t heap_block_size(void *p)
{
    uint32_t v = (uint32_t)p;
    int in1 = (p && v >= HEAP_BASE + BLK_HDR && v < HEAP_LIMIT);
    int in2 = (p && heap2_limit && v >= heap2_base + BLK_HDR && v < heap2_limit);
    if (!in1 && !in2) return 0;
    blk_t *b = (blk_t *)(v - BLK_HDR);
    if (b->magic != BLK_MAGIC || !b->used) return 0;
    return b->size;
}

uint32_t heap_arena2_base_bytes(void) { return heap2_limit ? heap2_base : 0; }
uint32_t heap_arena2_bytes(void) { return heap2_limit ? heap2_limit - heap2_base : 0; }

uint32_t heap_capacity_bytes(void)
{
    uint32_t cap = HEAP_LIMIT - HEAP_BASE;
    if (heap2_limit) cap += heap2_limit - heap2_base;
    return cap;
}

uint32_t heap_used_bytes(void)
{
    uint32_t used = heap_ptr - HEAP_BASE;
    if (heap2_limit) used += heap2_ptr - heap2_base;
    return used;
}

/* r7: full structural walk of arena 1 plus the free list.  Safe to call from
   the shell (heapcheck) or an app via /proc/heap; never modifies the heap. */
void heap_stats(heap_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    out->arena1_bytes = HEAP_LIMIT - HEAP_BASE;
    out->arena1_used  = heap_ptr - HEAP_BASE;
    out->arena2_bytes = heap2_limit ? heap2_limit - heap2_base : 0;
    out->arena2_used  = heap2_limit ? heap2_ptr - heap2_base : 0;

    uint32_t q = HEAP_BASE;
    while (q + BLK_HDR <= heap_ptr) {
        blk_t *b = (blk_t *)q;
        if (b->magic != BLK_MAGIC || b->size == 0 || (b->size & 15u)) { out->corrupt++; break; }
        uint32_t st = blk_stride(b);
        if (st < BLK_HDR + BLK_GUARD || q + st > heap_ptr) { out->corrupt++; break; }
        out->blocks++;
        if (b->used) {
            out->used_blocks++;
            out->used_bytes += b->size;
            if (!blk_guard_ok(b)) out->guard_bad++;
        } else {
            out->free_blocks++;
            out->free_bytes += b->size;
        }
        q += st;
    }
    if (q != heap_ptr) out->corrupt++;
    uint32_t steps = 0;
    for (blk_t *f = heap_free; f; f = f->next) {
        if (++steps > 65536u || (uint32_t)f < HEAP_BASE || (uint32_t)f >= heap_ptr ||
            f->magic != BLK_MAGIC || f->used) { out->list_bad++; break; }
        out->free_list++;
    }
}

int heap_check(void)
{
    heap_stats_t st;
    heap_stats(&st);
    if (st.corrupt || st.guard_bad || st.list_bad || st.free_list != st.free_blocks) {
        klog("heap: check FAILED corrupt=%u guard_bad=%u list_bad=%u free_list=%u free_blocks=%u",
             (unsigned)st.corrupt, (unsigned)st.guard_bad, (unsigned)st.list_bad,
             (unsigned)st.free_list, (unsigned)st.free_blocks);
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- serial */
void serial_init(void)
{
    outb(0x3F8 + 1, 0x00);
    outb(0x3F8 + 3, 0x80);
    outb(0x3F8 + 0, 0x01);
    outb(0x3F8 + 1, 0x00);
    outb(0x3F8 + 3, 0x03);
    outb(0x3F8 + 2, 0xC7);
    outb(0x3F8 + 4, 0x0B);
}

static void serial_putc(char c)
{
    klog_capture(c);
    for (uint32_t n = 0; n < 200000u; n++)
        if (inb(0x3F8 + 5) & 0x20) break;
    outb(0x3F8, (uint8_t)c);
}

static void kvprintf(const char *fmt, uint32_t *args)
{
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { serial_putc(*p); continue; }
        p++;
        while (*p == '0' || *p == '-' || *p == '+' || *p == ' ' || *p == '#' ||
               *p == 'l' || *p == 'z' || (*p >= '1' && *p <= '9')) p++;
        switch (*p) {
        case 'd': {
            int v = (int)*args++;
            if (v < 0) { serial_putc('-'); v = -v; }
            char buf[12]; int n = 0;
            if (v == 0) buf[n++] = '0';
            while (v) { buf[n++] = (char)('0' + v % 10); v /= 10; }
            while (n) serial_putc(buf[--n]);
            break; }
        case 'u': {
            uint32_t v = *args++;
            char buf[12]; int n = 0;
            if (v == 0) buf[n++] = '0';
            while (v) { buf[n++] = (char)('0' + v % 10); v /= 10; }
            while (n) serial_putc(buf[--n]);
            break; }
        case 'x': {
            uint32_t v = *args++;
            char buf[12]; int n = 0;
            if (v == 0) buf[n++] = '0';
            while (v) { int d = v & 15; buf[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v >>= 4; }
            while (n) serial_putc(buf[--n]);
            break; }
        case 's': {
            const char *s = (const char*)*args++;
            if (!s) s = "(null)";
            while (*s) serial_putc(*s++);
            break; }
        case 'c':
            serial_putc((char)*args++);
            break;
        case '%':
            serial_putc('%');
            break;
        default:
            serial_putc('%');
            serial_putc(*p);
        }
    }
    serial_putc('\n');
}

static spin_t log_lock = SPIN_INIT;

void klog(const char *fmt, ...)
{
    uint32_t *args = (uint32_t*)((uint8_t*)&fmt + 4);
    uint32_t f = cpu_irq_save();
    spin_lock(&log_lock);
    kvprintf(fmt, args);
    spin_unlock(&log_lock);
    cpu_flags_restore(f);
}


/* Minimal bounded formatter: %d %u %x %s %c %% with optional .precision for %s */
void ksnprintf(char *out, size_t cap, const char *fmt, ...)
{
    uint32_t *args = (uint32_t*)((uint8_t*)&fmt + 4);
    size_t n = 0;
#define PUT(ch) do { if (n + 1 < cap) out[n++] = (char)(ch); } while (0)
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { PUT(*p); continue; }
        p++;
        while (*p == '0' || *p == '-' || *p == '+' || *p == ' ' || *p == '#' ||
               *p == 'l' || *p == 'z' || (*p >= '1' && *p <= '9')) p++;
        int prec = -1;
        if (*p == '.') { p++; prec = 0; while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0'); }
        switch (*p) {
        case 'd': {
            int v = (int)*args++;
            if (v < 0) { PUT('-'); v = -v; }
            char buf[12]; int k = 0;
            if (!v) buf[k++] = '0';
            while (v) { buf[k++] = (char)('0' + v % 10); v /= 10; }
            while (k) PUT(buf[--k]);
            break; }
        case 'u': {
            uint32_t v = *args++;
            char buf[12]; int k = 0;
            if (!v) buf[k++] = '0';
            while (v) { buf[k++] = (char)('0' + v % 10); v /= 10; }
            while (k) PUT(buf[--k]);
            break; }
        case 'x': {
            uint32_t v = *args++;
            char buf[12]; int k = 0;
            if (!v) buf[k++] = '0';
            while (v) { int d = v & 15; buf[k++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v >>= 4; }
            while (k) PUT(buf[--k]);
            break; }
        case 's': {
            const char *s = (const char*)*args++;
            if (!s) s = "(null)";
            int k = 0;
            while (*s && (prec < 0 || k < prec)) { PUT(*s++); k++; }
            break; }
        case 'c': PUT((char)*args++); break;
        case '%': PUT('%'); break;
        default: PUT('%'); if (*p) PUT(*p);
        }
    }
    out[n < cap ? n : (cap ? cap - 1 : 0)] = 0;
#undef PUT
}

void kpanic(const char *msg)
{
    serial_putc('\n');
    for (const char *p = msg; *p; p++) serial_putc(*p);
    serial_putc('\n');
    cli();
    while (1) hlt();
}

char *strcat(char *dst, const char *src)
{
    char *d = dst;
    while (*d) d++;
    while (*src) *d++ = *src++;
    *d = 0;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) { for (size_t i = 0; i < n; i++) d[i] = s[i]; }
    else { for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1]; }
    return dst;
}
