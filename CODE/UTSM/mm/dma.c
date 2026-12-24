#include <utsm/dma.h>
#include <utsm/log.h>
#include <utsm/types.h>
#include <utsm/panic.h>
#include <utsm/spinlock.h>
#include "../arch/x86_64/limine.h"

#define PAGE_SIZE 4096ULL
#define DMA_LOW_MAX_PHYS 0x100000000ULL          /* 只在低 4G 物理内存做 DMA 分配 */
#define DMA_BITMAP_PAGES (DMA_LOW_MAX_PHYS / PAGE_SIZE)   /* 1,048,576 页 */
#define DMA_BITMAP_WORDS (DMA_BITMAP_PAGES / 64ULL)       /* 每 word 覆盖 64 页 */

/* 低 4G 池里必须留给定设备 DMA 的页数（64 MiB）。
 *
 * run49 的失败链：Windows guest 的 RAM 按需映射（EPT violation → 
 * dma_alloc_guest_pages）在高池耗尽后继续吃低 4G 池，把 g_free_pages 压到 0；
 * 紧接着 virtio/ahci 需要 1 页 DMA 缓冲时走 dma_alloc_pages 直接 panic
 * （MM-E22），整机在 LogonUI 前停机。低 4G 池是真设备唯一可用的缓冲区
 * 来源，所以 guest RAM 的兜底分配不允许侵入这块保留区。 */
#define DMA_LOW_RESERVE_PAGES 16384ULL           /* 64 MiB */

extern volatile struct limine_memmap_request g_memmap_request;
extern volatile struct limine_hhdm_request g_hhdm_request;

/*
 * 真实物理页分配器：
 * - 以 memmap 中低 4G 内的 USABLE 区域构建 page bitmap（bit=1 表示可用）。
 * - Limine 保证 USABLE 区域不含 kernel/modules/framebuffer/bootloader 结构，
 *   因此无需手动避让，标记为可用的页一定是安全的独立物理页。
 * - alloc 返回的 virt 使用 HHDM 直映射（hhdm_offset + phys），
 *   保证 CPU 访问的虚拟地址与设备 bus-master 使用的物理地址指向同一页。
 */
static u64 g_hhdm_offset;
static u64 g_bitmap[DMA_BITMAP_WORDS];   /* 1 bit/页，1=free */
static u64 g_free_pages;
static u64 g_lowest_free_index;          /* 分配起点提示，减少扫描 */
static int g_dma_ready;

/* 高内存区（≥4G）bump 分配器。低 4G 池只服务真实设备 DMA（<4G 约束），
 * 且在 q35 上仅 ~1.1GB 可用；guest RAM 经 EPT 映射，HPA 可位于 4G 以上，
 * 由这里分配（见 dma_alloc_high_pages / linux_loader.c guest RAM）。 */
static u64 g_high_start;                 /* 高内存区起点（2MB 对齐） */
static u64 g_high_end;                   /* 高内存区终点（页对齐） */
static u64 g_high_next;                  /* bump 指针 */
static utsm_spinlock g_dma_lock;         /* AP guest_loader 与 BSP 桌面共享分配器 */

static u64 align_up(u64 value, u64 alignment) {
    if (alignment < PAGE_SIZE) alignment = PAGE_SIZE;
    return (value + alignment - 1ULL) & ~(alignment - 1ULL);
}

static void bitmap_mark_free(u64 index) {
    g_bitmap[index >> 6] |= (1ULL << (index & 63ULL));
}

static void bitmap_mark_used(u64 index) {
    g_bitmap[index >> 6] &= ~(1ULL << (index & 63ULL));
}

static int bitmap_is_free(u64 index) {
    return (g_bitmap[index >> 6] >> (index & 63ULL)) & 1ULL;
}

void dma_init(void) {
    g_hhdm_offset = 0;
    g_free_pages = 0;
    g_lowest_free_index = DMA_BITMAP_PAGES;
    g_dma_ready = 0;
    for (u64 i = 0; i < DMA_BITMAP_WORDS; i++) g_bitmap[i] = 0;

    if (g_hhdm_request.response) {
        g_hhdm_offset = g_hhdm_request.response->offset;
    }
    if (!g_hhdm_offset || !g_memmap_request.response) {
        log_warn("[DMA] missing HHDM or memmap response");
        panic_full("MM-E20 MISSING HHDM OR MEMMAP",
                   "dma_init: HHDM or memmap response missing", 0);
        return;
    }

    struct limine_memmap_response *rsp = g_memmap_request.response;
    for (u64 i = 0; i < rsp->entry_count; i++) {
        struct limine_memmap_entry *e = rsp->entries[i];
        if (!e || e->type != LIMINE_MEMMAP_USABLE) continue;

        u64 base = align_up(e->base, PAGE_SIZE);
        u64 end = e->base + e->length;
        if (end <= base) continue;

        /* 保留最低 1MiB，避免 legacy/实模式结构；限制在低 4G 内。 */
        if (base < 0x100000ULL) base = 0x100000ULL;
        if (end > DMA_LOW_MAX_PHYS) end = DMA_LOW_MAX_PHYS;
        if (end <= base) continue;

        u64 start_index = base / PAGE_SIZE;
        u64 end_index = end / PAGE_SIZE;
        for (u64 idx = start_index; idx < end_index; idx++) {
            if (!bitmap_is_free(idx)) {
                bitmap_mark_free(idx);
                g_free_pages++;
                if (idx < g_lowest_free_index) g_lowest_free_index = idx;
            }
        }
    }

    if (g_free_pages == 0) {
        log_warn("[DMA] no usable low pages found");
        panic_full("MM-E21 NO USABLE LOW PAGES",
                   "dma_init: no usable low-4G pages in memmap", 0);
        return;
    }

    /* 登记最大的高内存（≥4G）USABLE 区，作为 guest RAM 的 bump 分配区。
     * Limine 保证 USABLE 不含 kernel/modules（模块被标为 KERNEL_AND_MODULES）。 */
    g_high_start = 0; g_high_end = 0; g_high_next = 0;
    {
        struct limine_memmap_response *hrsp = g_memmap_request.response;
        u64 best_base = 0, best_len = 0;
        for (u64 i = 0; i < hrsp->entry_count; i++) {
            struct limine_memmap_entry *e = hrsp->entries[i];
            if (!e || e->type != LIMINE_MEMMAP_USABLE) continue;
            if (e->base < DMA_LOW_MAX_PHYS) continue;   /* 只看 4G 以上 */
            if (e->length > best_len) { best_len = e->length; best_base = e->base; }
        }
        if (best_len > 0) {
            u64 hs = align_up(best_base, 2 * 1024 * 1024);
            u64 he = (best_base + best_len) & ~(PAGE_SIZE - 1);
            if (he > hs) { g_high_start = hs; g_high_end = he; g_high_next = hs; }
        }
    }

    g_dma_ready = 1;
    log_info("[DMA] init ok");
    log_hex64("[DMA] free pages=", g_free_pages);
    log_hex64("[DMA] first free phys=", g_lowest_free_index * PAGE_SIZE);
    log_hex64("[DMA] low reserve pages=", DMA_LOW_RESERVE_PAGES);
    log_hex64("[DMA] high region start=", g_high_start);
    log_hex64("[DMA] high region size=", g_high_end > g_high_start ? g_high_end - g_high_start : 0);
}

/* 低 4G 位图分配核心。floor_free_pages > 0 时，分配后低池剩余页数不得低于
 * 该值——供 dma_alloc_guest_pages 的 guest RAM 兜底分配使用，避免它把
 * 真设备 DMA 的保留区吃光。floor_free_pages == 0 即原来的“能吃光低池”语义。 */
static int dma_alloc_low_pages(u64 page_count, u64 alignment, u64 max_phys,
                               u64 floor_free_pages, dkm_dma_buffer *out) {
    if (!out || page_count == 0 || !g_dma_ready) return -1;
    if (page_count > DMA_BITMAP_PAGES) return -3;
    /* 真机安全: max_phys 参数上限为低 4G (DMA bitmap 只覆盖低 4G)。
     * 调用方若传 0 表示"无限制"，按低 4G 上限处理。
     * 对 NVMe/AHCI 等需要 32-bit DMA 的设备, max_phys 传 0x100000000。
     * 若未来需要 >4G DMA, 需要扩展 bitmap 或使用 IOMMU/SWIOTLB。 */
    if (max_phys == 0 || max_phys > DMA_LOW_MAX_PHYS) max_phys = DMA_LOW_MAX_PHYS;

    if (alignment < PAGE_SIZE) alignment = PAGE_SIZE;
    u64 align_pages = alignment / PAGE_SIZE;
    if (align_pages == 0) align_pages = 1;

    utsm_spin_lock(&g_dma_lock);
    if (g_free_pages < page_count + floor_free_pages) {
        u64 free_pages = g_free_pages;
        utsm_spin_unlock(&g_dma_lock);
        log_warn("[DMA] low pool below reserve");
        log_hex64("[DMA] req pages=", page_count);
        log_hex64("[DMA] free pages=", free_pages);
        log_hex64("[DMA] reserve pages=", floor_free_pages);
        return -2;
    }
    u64 max_index = max_phys / PAGE_SIZE;
    u64 start = g_lowest_free_index;
    start = (start / align_pages) * align_pages;

    for (u64 base = start; base + page_count <= max_index; base += align_pages) {
        int ok = 1;
        for (u64 j = 0; j < page_count; j++) {
            if (!bitmap_is_free(base + j)) { ok = 0; break; }
        }
        if (!ok) continue;

        for (u64 j = 0; j < page_count; j++) bitmap_mark_used(base + j);
        g_free_pages -= page_count;

        /* 推进最低空闲页提示。成功分配后若不更新，下一次 alloc 仍从
         * 1MiB 起逐页扫描整个已用前缀；Windows 按需映射数万 guest 页时，
         * 这会把每次单页分配放大成近似 O(已分配页数)。无论本次 base 是否
         * 因对齐/连续页检查而越过 hint，都从 hint 跳过连续已用页；若 hint
         * 是因大块连续分配失败而保留的空闲碎片，循环立即停止，不会跳过它。 */
        while (g_lowest_free_index < DMA_BITMAP_PAGES &&
               !bitmap_is_free(g_lowest_free_index))
            g_lowest_free_index++;

        u64 phys = base * PAGE_SIZE;
        out->phys = phys;
        out->virt = (void *)(g_hhdm_offset + phys);
        out->size = page_count * PAGE_SIZE;

        utsm_spin_unlock(&g_dma_lock);
        u8 *p = (u8 *)out->virt;
        for (u64 i = 0; i < out->size; i++) p[i] = 0;
        return 0;
    }
    utsm_spin_unlock(&g_dma_lock);

    return -2;
}

int dma_alloc_pages(u64 page_count, u64 alignment, u64 max_phys, dkm_dma_buffer *out) {
    int rc = dma_alloc_low_pages(page_count, alignment, max_phys, 0, out);
    if (rc == 0) return 0;
    if (rc == -1 || rc == -3) return rc;

    log_warn("[DMA] alloc failed");
    log_hex64("[DMA] req pages=", page_count);
    log_hex64("[DMA] free pages=", g_free_pages);
    panic_full("MM-E22 DMA ALLOC FAILED",
               "dma_alloc_pages: no free pages satisfying request", 0);
    return -2;
}

/* 从高内存（≥4G）区分配 guest RAM（HPA 可 >4G，经 EPT 映射，非设备 DMA）。
 * 与 dma_alloc_pages 的区别：① 用高内存 bump 区而非低 4G 位图；② **不 panic**，
 * 分配失败返回 -2，使 linux_loader 的 1.4G→1G→512M 设计内回退链真正生效。 */
int dma_alloc_high_pages(u64 page_count, u64 alignment, dkm_dma_buffer *out) {
    if (!out || page_count == 0) return -1;
    if (g_high_end <= g_high_start) return -2;   /* 无高内存区可用 */
    if (alignment < PAGE_SIZE) alignment = PAGE_SIZE;

    utsm_spin_lock(&g_dma_lock);
    u64 next = (g_high_next + alignment - 1ULL) & ~(alignment - 1ULL);
    u64 end = next + page_count * PAGE_SIZE;
    if (end < next || end > g_high_end) {
        u64 free_bytes = g_high_end - g_high_next;
        utsm_spin_unlock(&g_dma_lock);
        log_warn("[DMA] high alloc failed");
        log_hex64("[DMA] req pages=", page_count);
        log_hex64("[DMA] high free bytes=", free_bytes);
        return -2;
    }

    u64 old_high_next = g_high_next;
    g_high_next = end;
    u64 high_remaining = g_high_end - end;
    utsm_spin_unlock(&g_dma_lock);
    if ((old_high_next >> 26) != (end >> 26))
        log_hex64("[DMA] high remaining bytes=", high_remaining);
    out->phys = next;
    out->virt = (void *)(g_hhdm_offset + next);
    out->size = page_count * PAGE_SIZE;

    u8 *p = (u8 *)out->virt;
    for (u64 i = 0; i < out->size; i++) p[i] = 0;
    return 0;
}

int dma_alloc_guest_pages(u64 page_count, u64 alignment, dkm_dma_buffer *out) {
    /* guest RAM/EPT 页表由宿主 CPU 经 HHDM 访问，或经 EPT 转换后供 guest
     * 使用，不受真实设备 32-bit DMA 限制。高池不足时仍可使用低 4G 碎片；
     * 但低 4G 池里的 DMA_LOW_RESERVE_PAGES 必须留给真设备 DMA，因此这里
     * 带 floor 调用、失败只返回 -2（不 panic），把“guest RAM 无处可放”
     * 暴露给调用方（vmexit/ept），由上层决定如何终止 guest。 */
    if (dma_alloc_high_pages(page_count, alignment, out) == 0) return 0;
    return dma_alloc_low_pages(page_count, alignment, 0,
                               DMA_LOW_RESERVE_PAGES, out);
}

static const dkm_dma_api g_dma_api = {
    .alloc_pages = dma_alloc_pages
};

const dkm_dma_api *dma_get_api(void) {
    return &g_dma_api;
}
