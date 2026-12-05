/* DKM heap driver — general-purpose heap over the bus.
 *
 * Exposes:
 *   srv.mm.alloc(u64 size) -> void*              (non-panicking; NULL on OOM)
 *   srv.mm.free(void *ptr)  -> void
 *   srv.mm.realloc(void *ptr, u64 size) -> void* (no shrink; NULL on OOM)
 *   srv.mm.calloc(u64 count, u64 size)  -> void* (zeroed; NULL on overflow/OOM)
 *   srv.mm.usable(void *ptr) -> u64              (payload bytes; 0 for NULL)
 *
 * Backing: a static BSS seed segment plus growable segments from
 * api->dma->alloc_pages(). A heap only needs a *grow* source (it recycles
 * freed blocks internally), so no page-free is required yet.
 *
 * Allocator: 16-byte aligned, first-fit over a single free list, block
 * headers, split-on-alloc, no coalescing (v1). Growth is capped so the heap
 * never drains the low-4G DMA pool (UTSM panics when that runs out).
 */
#include "../dkm_shared.h"

#define HEAP_ALIGN        16u
#define HEAP_HDR          16u
#define HEAP_MIN_PAYLOAD  16u
#define HEAP_PAGE         4096u
#define HEAP_SEED_BYTES   (256u * 1024u)
#define HEAP_GROW_MIN_PG  64u      /* 256 KiB minimum growth */
#define HEAP_GROW_MAX     256u     /* cap: at most 256 grows (~64 MiB) */

#define BLK_FREE 1u

struct heap_blk {
    u64 size;    /* payload bytes, excluding header */
    u64 flags;   /* BLK_FREE */
};

struct heap_seg {
    u8 *base;
    u64 used;
    u64 size;
};

static const struct dkm_kernel_api *g_api;
static const struct dkm_log_api    *g_log;

static u8 g_seed[HEAP_SEED_BYTES] __attribute__((aligned(HEAP_ALIGN)));
static struct heap_seg g_cur;      /* current bump segment */
static struct heap_blk *g_free;    /* free list; next stored in block payload */
static u32 g_grow_count;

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

static void free_push(struct heap_blk *b) {
    b->flags |= BLK_FREE;
    *(void **)blk_payload(b) = (void *)g_free;
    g_free = b;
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
    g_cur.base = (u8 *)buf.virt;
    g_cur.used = 0;
    g_cur.size = buf.size;
    return 0;
}

/* Salvage the unused tail of the current segment into the free list. */
static void salvage_tail(void) {
    u64 off;
    struct heap_blk *tail;

    if (g_cur.base == NULL)
        return;
    off = align16(g_cur.used);
    if (g_cur.size < off)
        return;
    if (g_cur.size - off < HEAP_HDR + HEAP_MIN_PAYLOAD)
        return;
    tail = (struct heap_blk *)(g_cur.base + off);
    tail->size = g_cur.size - off - HEAP_HDR;
    tail->flags = 0;
    free_push(tail);
    g_cur.used = g_cur.size;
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

    /* first-fit */
    prev = NULL;
    cur = g_free;
    while (cur != NULL && cur->size < need) {
        prev = cur;
        cur = (struct heap_blk *)*(void **)blk_payload(cur);
    }
    if (cur != NULL) {
        next = (struct heap_blk *)*(void **)blk_payload(cur);
        if (prev == NULL)
            g_free = next;
        else
            *(void **)blk_payload(prev) = (void *)next;

        cur->flags &= ~BLK_FREE;
        if (cur->size >= need + HEAP_HDR + HEAP_MIN_PAYLOAD) {
            struct heap_blk *rest = (struct heap_blk *)((u8 *)blk_payload(cur) + need);
            rest->size = cur->size - need - HEAP_HDR;
            rest->flags = 0;
            cur->size = need;
            free_push(rest);
        }
        heap_irq_restore(flags);
        return blk_payload(cur);
    }

    /* carve from current segment */
    off = align16(g_cur.used);
    if (g_cur.base != NULL && off + HEAP_HDR + need <= g_cur.size) {
        blk = (struct heap_blk *)(g_cur.base + off);
        blk->size = need;
        blk->flags = 0;
        g_cur.used = off + HEAP_HDR + need;
        heap_irq_restore(flags);
        return blk_payload(blk);
    }

    /* grow: salvage the old tail, add a segment big enough for this request */
    salvage_tail();
    {
        u64 pages = (HEAP_HDR + need + HEAP_PAGE - 1u) / HEAP_PAGE;
        if (heap_grow(pages) == 0 && HEAP_HDR + need <= g_cur.size) {
            blk = (struct heap_blk *)g_cur.base;
            blk->size = need;
            blk->flags = 0;
            g_cur.used = HEAP_HDR + need;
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

    if (ptr == NULL)
        return;
    b = blk_of(ptr);
    flags = heap_irq_save();
    if ((b->flags & BLK_FREE) != 0u) {   /* double-free guard */
        heap_irq_restore(flags);
        return;
    }
    free_push(b);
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

    b = blk_of(ptr);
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
    return (ptr != NULL) ? blk_of(ptr)->size : 0u;
}

static const char *const g_provides[] = { "mm.heap" };

__attribute__((visibility("default")))
const struct dkm_driver_desc driver_desc = {
    .magic = DKM_DRIVER_MAGIC,
    .abi_version = DKM_ABI_VERSION,
    .desc_size = sizeof(struct dkm_driver_desc),
    .name = "heap",
    .version = "0.1.0",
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
    g_cur.base = g_seed;
    g_cur.used = 0;
    g_cur.size = sizeof(g_seed);

    if (api == NULL || api->bus == NULL || api->bus->register_service == NULL) {
        if (g_log != NULL)
            g_log->error("[heap] bus unavailable");
        return -1;
    }
    if (api->bus->register_service("srv.mm.alloc", 1, (void *)heap_alloc) != 0) {
        if (g_log != NULL)
            g_log->error("[heap] register srv.mm.alloc failed");
        return -1;
    }
    if (api->bus->register_service("srv.mm.free", 1, (void *)heap_free) != 0) {
        if (g_log != NULL)
            g_log->error("[heap] register srv.mm.free failed");
        return -1;
    }
    if (api->bus->register_service("srv.mm.realloc", 1, (void *)heap_realloc) != 0) {
        if (g_log != NULL)
            g_log->error("[heap] register srv.mm.realloc failed");
        return -1;
    }
    if (api->bus->register_service("srv.mm.calloc", 1, (void *)heap_calloc) != 0) {
        if (g_log != NULL)
            g_log->error("[heap] register srv.mm.calloc failed");
        return -1;
    }
    if (api->bus->register_service("srv.mm.usable", 1, (void *)heap_usable) != 0) {
        if (g_log != NULL)
            g_log->error("[heap] register srv.mm.usable failed");
        return -1;
    }
    if (g_log != NULL)
        g_log->info("[heap] ready: srv.mm.alloc / free / realloc / calloc / usable");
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
    }
    return 0;
}
