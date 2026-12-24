/* DKM heap driver — general-purpose heap over the bus, with tail canaries.
 *
 * Exposes (v1 ABI, unchanged):
 *   srv.mm.alloc(u64 size) -> void*              (non-panicking; NULL on OOM)
 *   srv.mm.free(void *ptr)  -> void
 *   srv.mm.realloc(void *ptr, u64 size) -> void* (no shrink; NULL on OOM)
 *   srv.mm.calloc(u64 count, u64 size)  -> void* (zeroed; NULL on overflow/OOM)
 *   srv.mm.usable(void *ptr) -> u64              (payload bytes; 0 for NULL)
 *
 * Safety extensions (ported from OmerataOS r7 heap hardening, native 64-bit):
 *   srv.mm.heap_check(void *ptr) -> int          (0 ok; <0 tamper/overflow code)
 *   srv.mm.heap_stats(struct heap_stats *out) -> void
 *   srv.mm.heap_audit(struct heap_audit *out) -> void
 *
 * Each block carries a 32-byte header (magic + size + flags + next) and a
 * 16-byte tail canary derived from the block address, so a 1-byte overflow
 * lands on the guard instead of the next header.  Freed payloads are poisoned
 * with 0xDD to catch use-after-free; bad/corrupt/double frees are counted and
 * rejected instead of corrupting the free list.
 *
 * Backing: a static BSS seed segment plus growable segments from
 * api->dma->alloc_pages().  Growth is capped so the heap never drains the
 * low-4G DMA pool (UTSM panics when that runs out).
 */
#include "../dkm_shared.h"

#define HEAP_ALIGN        16u
#define HEAP_HDR          32u      /* 32B header: magic, size, flags, next */
#define HEAP_GUARD        16u      /* 16B tail canary (4 dwords, 16B stride) */
#define HEAP_MIN_PAYLOAD  16u      /* enough for an 8B free-list link */
#define HEAP_PAGE         4096u
#define HEAP_SEED_BYTES   (256u * 1024u)
#define HEAP_GROW_MIN_PG  64u      /* 256 KiB minimum growth */
#define HEAP_GROW_MAX     256u     /* cap: at most 256 grows (~64 MiB) */
#define HEAP_MAX_SEGS     (HEAP_GROW_MAX + 1u)
#define HEAP_MAX_PAYLOAD  (64u * 1024u * 1024u)

#define BLK_MAGIC        0x4F4D524Cull      /* "OMRL" */
#define BLK_GUARD_MAGIC  0x5AFEC0DEu
#define BLK_FREED_BYTE   0xDDu
#define BLK_FREE         1ull

/* heap_check() return codes */
#define HEAP_CHK_OK         0
#define HEAP_CHK_BADPTR    -1
#define HEAP_CHK_BADMAGIC  -2
#define HEAP_CHK_BADSIZE   -3
#define HEAP_CHK_GUARD     -4

struct heap_blk {
    u64 magic;
    u64 size;    /* payload bytes, excluding header and guard */
    u64 flags;   /* BLK_FREE when on the free list */
    u64 next;      /* free-list link (u64 pointer), keeps payload intact */
};

struct heap_seg {
    u8 *base;
    u64 used;
    u64 size;
};

struct heap_stats {
    u64 seed_bytes;
    u64 grown_bytes;
    u64 free_blocks;
    u64 live_blocks;
    u32 grows;
};

struct heap_audit {
    u64 double_free;
    u64 bad_free;
    u64 overflow;
    u64 checks;
    u64 allocs;
    u64 frees;
};

static const struct dkm_kernel_api *g_api;
static const struct dkm_log_api    *g_log;

static u8 g_seed[HEAP_SEED_BYTES] __attribute__((aligned(HEAP_ALIGN)));
static struct heap_seg g_segs[HEAP_MAX_SEGS]; /* all backing segments (seed + grows) */
static u32 g_nsegs;
static struct heap_seg *g_cur;     /* current bump segment (points into g_segs) */
static struct heap_blk *g_free;    /* free list; next stored in block header */
static u32 g_grow_count;
static u64 g_grown_bytes;
static u64 g_free_blocks;
static u64 g_live_blocks;
static struct heap_audit g_audit;

static __inline__ u64 heap_irq_save(void) {
    u64 f;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(f) : : "memory");
    return f;
}

static __inline__ void heap_irq_restore(u64 f) {
    __asm__ volatile("pushq %0; popfq" :: "r"(f) : "memory");
}

static __inline__ void *blk_payload(struct heap_blk *b) {
    return (u8 *)b + HEAP_HDR;
}

static __inline__ struct heap_blk *blk_of(void *p) {
    return (struct heap_blk *)((u8 *)p - HEAP_HDR);
}

static __inline__ u64 align16(u64 x) {
    return (x + (HEAP_ALIGN - 1u)) & ~(u64)(HEAP_ALIGN - 1u);
}

static __inline__ u32 guard_key(const struct heap_blk *b) {
    return (u32)((u64)b) ^ BLK_GUARD_MAGIC;
}

static void blk_arm_guard(struct heap_blk *b) {
    u32 *g = (u32 *)((u8 *)b + HEAP_HDR + b->size);
    u32 k = guard_key(b);
    g[0] = BLK_GUARD_MAGIC;
    g[1] = k;
    g[2] = k ^ 0xA5A5A5A5u;
    g[3] = ~k;
}

static int blk_guard_ok(const struct heap_blk *b) {
    const u32 *g = (const u32 *)((u8 *)b + HEAP_HDR + b->size);
    u32 k = guard_key(b);
    return g[0] == BLK_GUARD_MAGIC && g[1] == k &&
           g[2] == (k ^ 0xA5A5A5A5u) && g[3] == ~k;
}

static void free_push(struct heap_blk *b) {
    b->flags |= BLK_FREE;
    b->next = (u64)(uintptr_t)g_free;
    g_free = b;
    g_free_blocks++;
}

static int heap_grow(u64 pages) {
    struct dkm_dma_buffer buf;

    if (g_grow_count >= HEAP_GROW_MAX)
        return -1;
    if (g_api == NULL || g_api->dma == NULL || g_api->dma->alloc_pages == NULL)
        return -1;
    if (pages < HEAP_GROW_MIN_PG)
        pages = HEAP_GROW_MIN_PG;
    if (g_api->dma->alloc_pages(pages, HEAP_PAGE, 0, &buf) != 0)
        return -1;

    g_grow_count++;
    g_segs[g_nsegs].base = (u8 *)buf.virt;
    g_segs[g_nsegs].used = 0;
    g_segs[g_nsegs].size = buf.size;
    g_cur = &g_segs[g_nsegs];
    g_nsegs++;
    g_grown_bytes += buf.size;
    return 0;
}

/* Salvage the unused tail of the current segment into the free list. */
static void salvage_tail(void) {
    u64 off;
    struct heap_blk *tail;

    if (g_cur->base == NULL)
        return;
    off = align16(g_cur->used);
    if (g_cur->size < off)
        return;
    if (g_cur->size - off < HEAP_HDR + HEAP_GUARD + HEAP_MIN_PAYLOAD)
        return;
    tail = (struct heap_blk *)(g_cur->base + off);
    tail->magic = BLK_MAGIC;
    tail->size = g_cur->size - off - HEAP_HDR - HEAP_GUARD;
    tail->flags = 0;
    tail->next = 0;
    blk_arm_guard(tail);
    free_push(tail);
    g_cur->used = g_cur->size;
}

/* Validate a caller pointer's header without touching memory before the header.
 * Returns HEAP_CHK_OK or a negative code; *out (optional) receives the block. */
static int blk_header_ok(void *ptr, struct heap_blk **out) {
    struct heap_blk *b;

    if (ptr == NULL)
        return HEAP_CHK_BADPTR;
    {
        u64 p = (u64)(uintptr_t)ptr;
        u32 i;
        int owned = 0;
        for (i = 0; i < g_nsegs; i++) {
            u64 base = (u64)(uintptr_t)g_segs[i].base;
            if (p >= base && p - base <= g_segs[i].size - HEAP_HDR) {
                owned = 1;
                break;
            }
        }
        if (!owned)
            return HEAP_CHK_BADPTR;
    }
    b = blk_of(ptr);
    if (b->magic != BLK_MAGIC)
        return HEAP_CHK_BADMAGIC;
    if (b->size == 0u || b->size > HEAP_MAX_PAYLOAD || (b->size & (HEAP_ALIGN - 1u)) != 0u)
        return HEAP_CHK_BADSIZE;
    if (out != NULL)
        *out = b;
    return HEAP_CHK_OK;
}

static int blk_validate(void *ptr, struct heap_blk **out) {
    struct heap_blk *b;
    int rc = blk_header_ok(ptr, &b);
    if (rc != HEAP_CHK_OK)
        return rc;
    if (!blk_guard_ok(b))
        return HEAP_CHK_GUARD;
    if (out != NULL)
        *out = b;
    return HEAP_CHK_OK;
}

static void *heap_alloc(u64 size) {
    u64 need;
    u64 flags;
    u64 off;
    struct heap_blk *prev;
    struct heap_blk *cur;
    struct heap_blk *next;
    struct heap_blk *blk;

    if (size == 0u)
        size = 1u;
    /* guard: align16(size) would wrap for near-UINT64_MAX sizes */
    if (size > ~(u64)0 - (u64)(HEAP_ALIGN - 1u))
        return NULL;
    need = align16(size);
    if (need < HEAP_MIN_PAYLOAD)
        need = HEAP_MIN_PAYLOAD;

    flags = heap_irq_save();

    /* first-fit; a free block's guard is still armed from its last allocation */
    prev = NULL;
    cur = g_free;
    while (cur != NULL && cur->size < need) {
        prev = cur;
        cur = (struct heap_blk *)(uintptr_t)cur->next;
    }
    if (cur != NULL) {
        next = (struct heap_blk *)(uintptr_t)cur->next;
        if (prev == NULL)
            g_free = next;
        else
            prev->next = (u64)(uintptr_t)next;
        g_free_blocks--;

        cur->flags &= ~BLK_FREE;
        if (cur->size >= need + HEAP_HDR + HEAP_GUARD + HEAP_MIN_PAYLOAD) {
            struct heap_blk *rest = (struct heap_blk *)((u8 *)blk_payload(cur) + need + HEAP_GUARD);
            rest->magic = BLK_MAGIC;
            rest->size = cur->size - need - HEAP_GUARD - HEAP_HDR;
            rest->flags = 0;
            rest->next = 0;
            cur->size = need;
            blk_arm_guard(cur);
            blk_arm_guard(rest);
            free_push(rest);
        } else {
            blk_arm_guard(cur);
        }
        g_live_blocks++;
        g_audit.allocs++;
        heap_irq_restore(flags);
        return blk_payload(cur);
    }

    /* carve from current segment */
    off = align16(g_cur->used);
    if (g_cur->base != NULL && off + HEAP_HDR + need + HEAP_GUARD <= g_cur->size) {
        blk = (struct heap_blk *)(g_cur->base + off);
        blk->magic = BLK_MAGIC;
        blk->size = need;
        blk->flags = 0;
        blk->next = 0;
        blk_arm_guard(blk);
        g_cur->used = off + HEAP_HDR + need + HEAP_GUARD;
        g_live_blocks++;
        g_audit.allocs++;
        heap_irq_restore(flags);
        return blk_payload(blk);
    }

    /* grow: salvage the old tail, add a segment big enough for this request */
    salvage_tail();
    {
        u64 pages = (HEAP_HDR + need + HEAP_GUARD + HEAP_PAGE - 1u) / HEAP_PAGE;
        if (heap_grow(pages) == 0 && HEAP_HDR + need + HEAP_GUARD <= g_cur->size) {
            blk = (struct heap_blk *)g_cur->base;
            blk->magic = BLK_MAGIC;
            blk->size = need;
            blk->flags = 0;
            blk->next = 0;
            blk_arm_guard(blk);
            g_cur->used = HEAP_HDR + need + HEAP_GUARD;
            g_live_blocks++;
            g_audit.allocs++;
            heap_irq_restore(flags);
            return blk_payload(blk);
        }
    }

    heap_irq_restore(flags);
    if (g_log != NULL)
        g_log->warn("[heap] out of memory");
    return NULL;
}

static void heap_free(void *ptr) {
    struct heap_blk *b;
    u64 flags;
    u64 i;
    u8 *p;
    int rc;

    if (ptr == NULL)
        return;
    rc = blk_header_ok(ptr, &b);
    if (rc != HEAP_CHK_OK) {
        g_audit.bad_free++;
        if (g_log != NULL && g_audit.bad_free <= 4)
            g_log->warn("[heap] kfree rejected invalid block (bad_free)");
        return;
    }
    flags = heap_irq_save();
    if ((b->flags & BLK_FREE) != 0u) {   /* double-free guard */
        g_audit.double_free++;
        heap_irq_restore(flags);
        if (g_log != NULL && g_audit.double_free <= 4)
            g_log->warn("[heap] double free blocked");
        return;
    }
    if (!blk_guard_ok(b)) {
        /* payload overflowed past the canary; still reclaim the block */
        g_audit.overflow++;
        if (g_log != NULL && g_audit.overflow <= 8)
            g_log->error("[heap] tail canary broken - buffer overflow detected");
    }
    p = (u8 *)blk_payload(b);
    for (i = 0; i < b->size; i++)
        p[i] = BLK_FREED_BYTE;            /* poison: catch use-after-free */
    b->flags |= BLK_FREE;
    b->next = (u64)(uintptr_t)g_free;
    g_free = b;
    g_free_blocks++;
    if (g_live_blocks > 0)
        g_live_blocks--;
    g_audit.frees++;
    heap_irq_restore(flags);
}

/* v1: grows only; a request that fits the old block returns it untouched. */
static void *heap_realloc(void *ptr, u64 size) {
    struct heap_blk *b;
    void *p;
    u64 old;
    u64 n;
    u64 i;

    if (ptr == NULL)
        return heap_alloc(size);
    if (size == 0u) {
        heap_free(ptr);
        return NULL;
    }
    if (blk_validate(ptr, &b) != HEAP_CHK_OK) {
        g_audit.bad_free++;
        return NULL;
    }
    old = b->size;
    if (size <= old)
        return ptr;

    p = heap_alloc(size);
    if (p == NULL)
        return NULL;
    n = (old < size) ? old : size;
    for (i = 0; i < n; i++)
        ((u8 *)p)[i] = ((u8 *)ptr)[i];
    heap_free(ptr);
    return p;
}

static void *heap_calloc(u64 count, u64 size) {
    void *p;
    u64 total;
    u64 i;

    if (count != 0u && size > (~(u64)0) / count)
        return NULL;
    total = count * size;
    p = heap_alloc(total);
    if (p == NULL)
        return NULL;
    for (i = 0; i < total; i++)
        ((u8 *)p)[i] = 0;
    return p;
}

static u64 heap_usable(void *ptr) {
    struct heap_blk *b;
    if (blk_validate(ptr, &b) != HEAP_CHK_OK)
        return 0u;
    return b->size;
}

/* Integrity check for a single allocation.  Unlike heap_free(), this is
 * non-destructive and can audit live blocks. */
static int heap_check(void *ptr) {
    struct heap_blk *b;
    int rc = blk_validate(ptr, &b);
    g_audit.checks++;
    if (rc == HEAP_CHK_OK && (b->flags & BLK_FREE) != 0u)
        return HEAP_CHK_BADPTR;
    return rc;
}

static void heap_stats(struct heap_stats *out) {
    if (out == NULL)
        return;
    out->seed_bytes = sizeof(g_seed);
    out->grown_bytes = g_grown_bytes;
    out->free_blocks = g_free_blocks;
    out->live_blocks = g_live_blocks;
    out->grows = g_grow_count;
}

static void heap_audit(struct heap_audit *out) {
    if (out == NULL)
        return;
    *out = g_audit;
}

static const char *const g_provides[] = { "mm.heap" };

__attribute__((visibility("default")))
const struct dkm_driver_desc driver_desc = {
    .magic = DKM_DRIVER_MAGIC,
    .abi_version = DKM_ABI_VERSION,
    .desc_size = sizeof(struct dkm_driver_desc),
    .name = "heap",
    .version = "0.2.0",
    .vendor = "Deshab",
    .driver_class = DKM_CLASS_MISC,
    .stage = 3,
    .flags = DKM_F_NO_UNLOAD | DKM_F_STRONG_RECOVERY,
    .priority = 50,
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
    (void)handle;
    g_api = api;
    g_log = (api != NULL) ? api->log : NULL;

    g_free = NULL;
    g_grow_count = 0;
    g_grown_bytes = 0;
    g_free_blocks = 0;
    g_live_blocks = 0;
    {
        u8 *p = (u8 *)&g_audit;
        u64 i;
        for (i = 0; i < sizeof(g_audit); i++)
            p[i] = 0;
    }
    g_nsegs = 1;
    g_segs[0].base = g_seed;
    g_segs[0].used = 0;
    g_segs[0].size = sizeof(g_seed);
    g_cur = &g_segs[0];

    if (api == NULL || api->bus == NULL || api->bus->register_service == NULL) {
        if (g_log != NULL)
            g_log->error("[heap] bus unavailable");
        return -1;
    }
    if (api->bus->register_service("srv.mm.alloc", 1, (void *)heap_alloc) != 0 ||
        api->bus->register_service("srv.mm.free", 1, (void *)heap_free) != 0 ||
        api->bus->register_service("srv.mm.realloc", 1, (void *)heap_realloc) != 0 ||
        api->bus->register_service("srv.mm.calloc", 1, (void *)heap_calloc) != 0 ||
        api->bus->register_service("srv.mm.usable", 1, (void *)heap_usable) != 0 ||
        api->bus->register_service("srv.mm.heap_check", 1, (void *)heap_check) != 0 ||
        api->bus->register_service("srv.mm.heap_stats", 1, (void *)heap_stats) != 0 ||
        api->bus->register_service("srv.mm.heap_audit", 1, (void *)heap_audit) != 0) {
        if (g_log != NULL)
            g_log->error("[heap] register service failed");
        return -1;
    }
    if (g_log != NULL)
        g_log->info("[heap] ready: srv.mm.{alloc,free,realloc,calloc,usable,heap_check,heap_stats,heap_audit}");
    return 0;
}

__attribute__((visibility("default")))
int driver_exit(struct dkm_driver_handle *handle) {
    (void)handle;
    if (g_api != NULL && g_api->bus != NULL && g_api->bus->unregister_service != NULL) {
        g_api->bus->unregister_service("srv.mm.alloc");
        g_api->bus->unregister_service("srv.mm.free");
        g_api->bus->unregister_service("srv.mm.realloc");
        g_api->bus->unregister_service("srv.mm.calloc");
        g_api->bus->unregister_service("srv.mm.usable");
        g_api->bus->unregister_service("srv.mm.heap_check");
        g_api->bus->unregister_service("srv.mm.heap_stats");
        g_api->bus->unregister_service("srv.mm.heap_audit");
    }
    return 0;
}
