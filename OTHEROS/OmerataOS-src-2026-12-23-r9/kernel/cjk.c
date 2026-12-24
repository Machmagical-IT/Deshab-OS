#include "kstd.h"
#include "cjk.h"
#include "ext4.h"
#include "embedded.h"

/* Atlas file layout (little endian):
     0   magic "CJK1" (16x16) or "CJK2" (32x32)
     4   u16 count
     6   u16 cell_w
     8   u8  cell_h, u8 bpp (4)
    10   count * (u16 unicode, u16 slot)      sorted by unicode
    10+count*4   count * cell*cell/2 bytes    slot order, 4bpp rows          */

typedef struct { uint8_t *data; int n; int cell; } atlas_t;

static atlas_t a16, a32;

static int load_atlas(const char *path, atlas_t *a, const char *magic, int cell, int maxn)
{
    uint8_t head[16];
    uint32_t sz = 0;
    if (fs_readfile(path, head, sizeof(head), &sz) != 0) {
        klog("cjk: %s missing", path);
        return -1;
    }
    if (sz < 10 || memcmp(head, magic, 4) != 0) {
        klog("cjk: %s bad magic", path);
        return -1;
    }
    int n = head[4] | (head[5] << 8);
    if (n <= 0 || n > maxn) return -1;
    uint32_t gsz = (uint32_t)(cell * cell / 2);
    uint32_t total = 10u + (uint32_t)n * 4u + (uint32_t)n * gsz;
    a->data = (uint8_t *)kmalloc(total);
    if (!a->data) {
        klog("cjk: heap refused %u bytes for %s", (unsigned)total, path);
        return -1;
    }
    sz = 0;
    if (fs_readfile(path, a->data, total, &sz) != 0 || sz < total) {
        kfree(a->data);
        a->data = 0;
        klog("cjk: %s short read", path);
        return -1;
    }
    a->n = n;
    a->cell = cell;
    return 0;
}

static const uint8_t *atlas_lookup(const atlas_t *a, int code)
{
    if (!a->data || code <= 0 || code > 0xFFFF) return 0;
    int lo = 0, hi = a->n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        const uint8_t *e = a->data + 10 + mid * 4;
        int mc = e[0] | (e[1] << 8);
        if (code == mc) {
            int slot = e[2] | (e[3] << 8);
            return a->data + 10 + a->n * 4 + (uint32_t)slot * (uint32_t)(a->cell * a->cell / 2);
        }
        if (code < mc) hi = mid - 1; else lo = mid + 1;
    }
    return 0;
}

/* The full 6807-glyph atlas lives on the ext4 rootfs.  On machines where
   that volume cannot be reached (USB boot, AHCI-only disk) every Chinese
   string used to collapse into blanks or question marks, so the kernel now
   carries a 574-glyph subset of everything the UI actually says. */
static int load_embedded(void)
{
    size_t sz = embed_cjk_size();
    if (sz < 10 || memcmp(embed_cjk_start, "CJK1", 4) != 0) return -1;
    int n = embed_cjk_start[4] | (embed_cjk_start[5] << 8);
    if (n <= 0) return -1;
    a16.data = embed_cjk_start;
    a16.n = n;
    a16.cell = 16;
    return 0;
}

int cjk_init(void)
{
    if (load_atlas("/system/cjk.dat", &a16, "CJK1", 16, 20000) != 0) {
        if (load_embedded() == 0) {
            klog("cjk: rootfs atlas missing, %d built-in glyphs", a16.n);
            return 0;
        }
        klog("cjk: ascii only");
        return -1;
    }
    klog("cjk: %d glyphs, 16x16 4bpp", a16.n);
    return 0;
}

int cjk_ready(void) { return a16.data != 0; }
int cjk_count(void) { return a16.n; }
const uint8_t *cjk_glyph(int code) { return atlas_lookup(&a16, code); }

int cjk32_init(void)
{
    if (load_atlas("/system/cjk32.dat", &a32, "CJK2", 32, 8000) != 0) {
        klog("cjk: no 32px heading atlas");
        return -1;
    }
    klog("cjk: %d heading glyphs, 32x32 4bpp", a32.n);
    return 0;
}

int cjk32_ready(void) { return a32.data != 0; }
int cjk32_count(void) { return a32.n; }
const uint8_t *cjk32_glyph(int code) { return atlas_lookup(&a32, code); }
