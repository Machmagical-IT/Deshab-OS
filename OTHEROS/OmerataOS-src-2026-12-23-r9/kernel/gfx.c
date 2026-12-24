#include "kstd.h"
#include "gfx.h"
#include "font.h"
#include "cjk.h"

static int isqrt_i(int v);
static inline void blend_pixel(int x, int y, uint32_t color, uint32_t a);
static inline uint32_t mix_rgb(uint32_t dst, uint32_t src, uint32_t a);

static uint32_t *fb = 0;
static uint32_t  pitch_px = 0;
static int       W = 0, H = 0;
static int       lfb_wc = -1;

static int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;

/* render targets nest: paint() targets the back buffer while icon_bake()
   targets its supersample scratch inside the same frame. A single save slot
   made the outer restore land on the back buffer, so gfx_present() copied the
   back buffer onto itself and VRAM never saw a frame. Keep a real stack. */
#define TGT_MAX 8
static uint32_t *tgt_fb_s[TGT_MAX];
static int tgt_pitch_s[TGT_MAX], tgt_w_s[TGT_MAX], tgt_h_s[TGT_MAX];
static int tgt_cx0_s[TGT_MAX], tgt_cy0_s[TGT_MAX], tgt_cx1_s[TGT_MAX], tgt_cy1_s[TGT_MAX];
static int tgt_depth;
/* the scanout surface, independent of whatever target is currently bound */
static uint32_t *front_fb; static int front_pitch, front_w, front_h;
/* Cached RAM copy of the last frame presented to VRAM.  Comparing against
   this rather than reading the (often UC) framebuffer is the difference
   between a smooth desktop and a slideshow on real hardware. */
static uint32_t *scan_shadow;
static size_t scan_shadow_px;
static int scan_shadow_ready;

void gfx_target_begin(uint32_t *buf, int w, int h)
{
    if (tgt_depth < TGT_MAX) {
        int d = tgt_depth++;
        tgt_fb_s[d] = fb; tgt_pitch_s[d] = pitch_px; tgt_w_s[d] = W; tgt_h_s[d] = H;
        tgt_cx0_s[d] = cx0; tgt_cy0_s[d] = cy0; tgt_cx1_s[d] = cx1; tgt_cy1_s[d] = cy1;
    }
    fb = buf; pitch_px = w; W = w; H = h;
    gfx_reset_clip();
}

uint32_t *gfx_back_alloc(int w, int h)
{
    size_t need = (size_t)w * (size_t)h * 4u;
    if (need > 4u * 1024u * 1024u) return 0;
    uint32_t *buf = (uint32_t *)kmalloc(need);
    klog("gfx: back buffer %x for %dx%d", (unsigned)(uintptr_t)buf, w, h);
    return buf;
}

void gfx_present(const uint32_t *buf)
{
    /* Only changed 64 px tiles reach VRAM.  The comparison uses a cached
       RAM shadow, never a read-back from the framebuffer: on real panels the
       LFB may still be uncached, and scanning 3 MiB of it every paint was the
       main reason the desktop felt heavy outside QEMU. */
    uint32_t *dst = front_fb;
    int dp = front_pitch, dw = front_w, dh = front_h;
    if (!dst || !buf || dst == buf) return;
    int cw = W < dw ? W : dw, ch = H < dh ? H : dh;
    if (cw <= 0 || ch <= 0) return;

    size_t need = (size_t)cw * (size_t)ch;
    if (!scan_shadow || scan_shadow_px < need) {
        scan_shadow = (uint32_t *)kmalloc(need * 4u);
        scan_shadow_px = scan_shadow ? need : 0;
        scan_shadow_ready = 0;
    }
    if (!scan_shadow) {
        /* allocation failure: correct, just slower */
        for (int y = 0; y < ch; y++)
            memcpy(dst + (size_t)y * dp, buf + (size_t)y * W, (size_t)cw * 4u);
        return;
    }

    if (!scan_shadow_ready) {
        for (int y = 0; y < ch; y++) {
            const uint32_t *srow = buf + (size_t)y * W;
            memcpy(dst + (size_t)y * dp, srow, (size_t)cw * 4u);
            memcpy(scan_shadow + (size_t)y * cw, srow, (size_t)cw * 4u);
        }
        scan_shadow_ready = 1;
        return;
    }

    for (int y = 0; y < ch; y++) {
        uint32_t *drow = dst + (size_t)y * dp;
        const uint32_t *srow = buf + (size_t)y * W;
        uint32_t *hrow = scan_shadow + (size_t)y * cw;
        int x = 0;
        while (x < cw) {
            int n = cw - x;
            if (n > 64) n = 64;
            if (memcmp(hrow + x, srow + x, (size_t)n * 4u) != 0) {
                memcpy(drow + x, srow + x, (size_t)n * 4u);
                memcpy(hrow + x, srow + x, (size_t)n * 4u);
            }
            x += n;
        }
    }
}

void gfx_front_dirty(void)
{
    scan_shadow_ready = 0;
}

void gfx_target_end(void)
{
    if (!tgt_depth) return;
    int d = --tgt_depth;
    fb = tgt_fb_s[d]; pitch_px = tgt_pitch_s[d]; W = tgt_w_s[d]; H = tgt_h_s[d];
    cx0 = tgt_cx0_s[d]; cy0 = tgt_cy0_s[d]; cx1 = tgt_cx1_s[d]; cy1 = tgt_cy1_s[d];
}

/* --- anti-aliased primitives ------------------------------------------------ *
 * Coverage is computed with 4x4 sub-samples inside the rounded-rect corner
 * squares only; straight edges are filled in bulk, so panels stay cheap.
 */
/* 8x8 integer supersampling: same shape, twice the precision of the old
   4x4 double version and no soft-float in the corner loop. */
static int cover_inside(int j, int i, int r)
{
    int inside = 0;
    int R = r * 16;
    for (int a = 0; a < 8; a++) {
        int dx = R - (j * 16 + (2 * a + 1) * 2);
        for (int b = 0; b < 8; b++) {
            int dy = R - (i * 16 + (2 * b + 1) * 2);
            if (dx * dx + dy * dy <= R * R) inside++;
        }
    }
    return inside * 255 / 64;
}

static int cover_ring(int j, int i, int r, int t)
{
    int inside = 0;
    int R = r * 16, RI = (r - t) * 16;
    for (int a = 0; a < 8; a++)
        for (int b = 0; b < 8; b++) {
            int dx = R - (j * 16 + (2 * a + 1) * 2);
            int dy = R - (i * 16 + (2 * b + 1) * 2);
            int d2 = dx * dx + dy * dy;
            if (d2 > R * R) continue;
            if (d2 <= RI * RI) continue;
            inside++;
        }
    return inside * 255 / 64;
}

static void rrect_spans(int x, int y, int w, int h, int radius,
                        uint32_t color, int blend, uint8_t alpha);

void gfx_rrect_aa(int x, int y, int w, int h, int radius, uint32_t color, uint8_t alpha)
{
    if (radius < 1) { gfx_blend(x, y, w, h, color, alpha); return; }
    rrect_spans(x, y, w, h, radius, color, 1, alpha);
}

void gfx_circle_aa(int cx, int cy, int r, uint32_t color, uint8_t alpha)
{
    if (r < 1) { blend_pixel(cx, cy, color, alpha); return; }
    for (int yy = -r; yy <= r; yy++) {
        for (int xx = -r; xx <= r; xx++) {
            int inside = 0;
            for (int a = 0; a < 8; a++)
                for (int b = 0; b < 8; b++) {
                    int px = xx * 8 + a + 0;
                    int py = yy * 8 + b + 0;
                    int rr = r * 8;
                    if (px * px + py * py <= rr * rr) inside++;
                }
            if (!inside) continue;
            blend_pixel(cx + xx, cy + yy, color, (uint32_t)(inside * 255 / 64) * alpha / 255);
        }
    }
}

void gfx_border_aa(int x, int y, int w, int h, int radius, uint32_t color, uint8_t alpha)
{
    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;
    if (radius < 1) { gfx_outline(x, y, w, h, color); return; }
    gfx_blend(x + radius, y, w - 2 * radius, 1, color, alpha);
    gfx_blend(x + radius, y + h - 1, w - 2 * radius, 1, color, alpha);
    gfx_blend(x, y + radius, 1, h - 2 * radius, color, alpha);
    gfx_blend(x + w - 1, y + radius, 1, h - 2 * radius, color, alpha);
    for (int i = 0; i < radius; i++) {
        for (int j = 0; j < radius; j++) {
            int a = cover_ring(j, i, radius, 1);
            if (a) {
                uint32_t f = (uint32_t)a * alpha / 255;
                blend_pixel(x + j, y + i, color, f);
                blend_pixel(x + w - 1 - j, y + i, color, f);
                blend_pixel(x + j, y + h - 1 - i, color, f);
                blend_pixel(x + w - 1 - j, y + h - 1 - i, color, f);
            }
        }
    }
}

static int rrect_inset(int row, int h, int radius)
{
    if (radius > h / 2) radius = h / 2;
    if (row < radius) {
        int dy = radius - row - 1;
        return radius - isqrt_i(radius * radius - dy * dy);
    }
    if (row >= h - radius) {
        int dy = row - (h - radius);
        return radius - isqrt_i(radius * radius - dy * dy);
    }
    return 0;
}

static inline uint32_t frost_px(uint32_t base, uint32_t cr, uint32_t cg, uint32_t cb, uint32_t a)
{
    uint32_t dr = (base >> 16) & 0xFF, dg = (base >> 8) & 0xFF, db = base & 0xFF;
    return ((((cr * a) + dr * (255 - a)) >> 8) << 16) |
           ((((cg * a) + dg * (255 - a)) >> 8) << 8) |
           (((cb * a) + db * (255 - a)) >> 8);
}

static uint32_t *blur_tmp = NULL;
static size_t blur_tmp_px = 0;

void gfx_blit_rrect_aa(const uint32_t *src, int src_w, int x, int y, int w, int h, int radius)
{
    if (!fb || !src) return;
    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;
    if (radius < 1) radius = 1;
    for (int row = 0; row < h; row++) {
        int py = y + row;
        if (py < cy0 || py >= cy1) continue;
        int top = row < radius, bot = row >= h - radius;
        int cap = top || bot;
        int x0 = x + (cap ? radius : 0);
        int x1 = x + w - (cap ? radius : 0);
        if (x0 < cx0) x0 = cx0;
        if (x1 > cx1) x1 = cx1;
        if (x1 > x0) {
            uint32_t *drow = fb + (uint32_t)py * pitch_px;
            const uint32_t *srow = src + (uint32_t)row * src_w + (uint32_t)(x0 - x);
            memcpy(drow + x0, srow, (size_t)(x1 - x0) * 4);
        }
        if (!cap) continue;
        int ii = top ? row : (h - 1 - row);
        for (int j = 0; j < radius; j++) {
            int cov = cover_inside(j, ii, radius);
            if (!cov) continue;
            for (int side = 0; side < 2; side++) {
                int px = side ? (x + w - 1 - j) : (x + j);
                if (px < cx0 || px >= cx1 || py < cy0 || py >= cy1) continue;
                uint32_t *p = fb + (uint32_t)py * pitch_px + (uint32_t)px;
                uint32_t c = src[(uint32_t)row * src_w + (uint32_t)(side ? w - 1 - j : j)];
                *p = mix_rgb(*p, c, (uint32_t)cov);
            }
        }
    }
}

static uint32_t *live_lo = NULL, *live_hi = NULL;
static size_t live_px = 0;

/* Frosted surface taken from an already blurred copy of the wallpaper:
   used by the menu bar and the dock, where the glass never overlaps a window. */
void gfx_frost_cache(const uint32_t *src, int sw, int sh,
                     int x, int y, int w, int h, int radius,
                     uint32_t tint, uint8_t alpha)
{
    if (!fb || !src || w <= 0 || h <= 0) return;
    int cr = (int)((tint >> 16) & 0xFF);
    int cg = (int)((tint >> 8) & 0xFF);
    int cb = (int)(tint & 0xFF);
    for (int row = 0; row < h; row++) {
        int py = y + row;
        if (py < 0 || py >= sh || py >= gfx_height()) continue;
        for (int col = 0; col < w; col++) {
            int px = x + col;
            if (px < 0 || px >= sw || px >= gfx_width()) continue;
            if (radius > 0) {
                int dx = 0, dy = 0;
                if (col < radius) dx = radius - col;
                else if (col >= w - radius) dx = col - (w - radius - 1);
                if (row < radius) dy = radius - row;
                else if (row >= h - radius) dy = row - (h - radius - 1);
                if (dx * dx + dy * dy > radius * radius) continue;
            }
            uint32_t c = src[(uint32_t)py * (uint32_t)sw + (uint32_t)px];
            int r = (int)((c >> 16) & 0xFF);
            int gg = (int)((c >> 8) & 0xFF);
            int b = (int)(c & 0xFF);
            int a = alpha;
            r = (r * (255 - a) + cr * a) / 255;
            gg = (gg * (255 - a) + cg * a) / 255;
            b = (b * (255 - a) + cb * a) / 255;
            fb[(uint32_t)py * pitch_px + (uint32_t)px] = RGB((uint8_t)r, (uint8_t)gg, (uint8_t)b);
        }
    }
}

void gfx_frost_live(int x, int y, int w, int h, int corner, int blur,
                    uint32_t color, uint8_t alpha)
{
    if (!fb || w <= 0 || h <= 0) return;
    int lw = (w + 1) / 2, lh = (h + 1) / 2;
    size_t need = (size_t)lw * lh;
    if (need > live_px) {
        live_lo = (uint32_t *)kmalloc(need * 4);
        live_hi = (uint32_t *)kmalloc((size_t)w * h * 4);
        live_px = (live_lo && live_hi) ? need : 0;
        if (!live_px) return;
    }

    /* 2x2 box downsample straight out of the visible framebuffer */
    for (int ly = 0; ly < lh; ly++) {
        for (int lx = 0; lx < lw; lx++) {
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int dy = 0; dy < 2; dy++) {
                int py = y + ly * 2 + dy;
                if (py < 0 || py >= H) continue;
                for (int dx = 0; dx < 2; dx++) {
                    int px = x + lx * 2 + dx;
                    if (px < 0 || px >= W) continue;
                    uint32_t c = fb[(uint32_t)py * pitch_px + (uint32_t)px];
                    r += (c >> 16) & 0xFF; g += (c >> 8) & 0xFF; b += c & 0xFF; n++;
                }
            }
            if (!n) n = 1;
            live_lo[ly * lw + lx] = ((r / n) << 16) | ((g / n) << 8) | (b / n);
        }
    }

    gfx_blur_buffer(live_lo, lw, lh, blur / 2);

    /* bilinear upsample + tint, rounded and anti-aliased at the edges */
    uint32_t a = alpha;
    uint32_t cr = (color >> 16) & 0xFF, cg = (color >> 8) & 0xFF, cb = color & 0xFF;
    for (int row = 0; row < h; row++) {
        int py = y + row;
        if (py < cy0 || py >= cy1) continue;
        int top = row < corner, bot = row >= h - corner;
        int cap = top || bot;
        int x0 = x + (cap ? corner : 0);
        int x1 = x + w - (cap ? corner : 0);
        if (x0 < cx0) x0 = cx0;
        if (x1 > cx1) x1 = cx1;
        int fy = row * 2, ly0 = fy / 2, ly1 = ly0 + 1 < lh ? ly0 + 1 : ly0;
        if (ly0 >= lh) ly0 = lh - 1;
        if (ly1 >= lh) ly1 = lh - 1;
        for (int px = x0; px < x1; px++) {
            int lx0 = ((px - x) * 2) / 2;
            lx0 = (px - x);
            lx0 = lx0 * lw / w;
            int lx1 = lx0 + 1 < lw ? lx0 + 1 : lx0;
            if (lx0 >= lw) lx0 = lw - 1;
            if (lx1 >= lw) lx1 = lw - 1;
            uint32_t c00 = live_lo[ly0 * lw + lx0], c10 = live_lo[ly0 * lw + lx1];
            uint32_t c01 = live_lo[ly1 * lw + lx0], c11 = live_lo[ly1 * lw + lx1];
            uint32_t r = (((c00 >> 16) & 0xFF) + ((c10 >> 16) & 0xFF) +
                          ((c01 >> 16) & 0xFF) + ((c11 >> 16) & 0xFF)) / 4;
            uint32_t g = (((c00 >> 8) & 0xFF) + ((c10 >> 8) & 0xFF) +
                          ((c01 >> 8) & 0xFF) + ((c11 >> 8) & 0xFF)) / 4;
            uint32_t b = ((c00 & 0xFF) + (c10 & 0xFF) + (c01 & 0xFF) + (c11 & 0xFF)) / 4;
            uint32_t out = ((((cr * a) + r * (255 - a)) >> 8) << 16) |
                           ((((cg * a) + g * (255 - a)) >> 8) << 8) |
                           (((cb * a) + b * (255 - a)) >> 8);
            fb[(uint32_t)py * pitch_px + (uint32_t)px] = out;
        }
        if (cap) {
            int ii = top ? row : (h - 1 - row);
            for (int j = 0; j < corner; j++) {
                int cov = cover_inside(j, ii, corner);
                if (!cov) continue;
                for (int side = 0; side < 2; side++) {
                    int px = side ? (x + w - 1 - j) : (x + j);
                    if (px < cx0 || px >= cx1 || py < cy0 || py >= cy1) continue;
                    int lx = (px - x) * lw / w;
                    if (lx >= lw) lx = lw - 1;
                    uint32_t c = live_lo[ly0 * lw + lx];
                    uint32_t base = fb[(uint32_t)py * pitch_px + (uint32_t)px];
                    uint32_t tinted = ((((cr * a) + ((c >> 16) & 0xFF) * (255 - a)) >> 8) << 16) |
                                      ((((cg * a) + ((c >> 8) & 0xFF) * (255 - a)) >> 8) << 8) |
                                      (((cb * a) + (c & 0xFF) * (255 - a)) >> 8);
                    fb[(uint32_t)py * pitch_px + (uint32_t)px] = mix_rgb(base, tinted, (uint32_t)cov);
                }
            }
        }
    }
    (void)live_hi;
}

void gfx_blur_rrect(int x, int y, int w, int h, int corner, int radius)
{
    if (!fb || w <= 0 || h <= 0) return;
    size_t need = (size_t)w * h;
    if (need > blur_tmp_px) {
        blur_tmp = (uint32_t *)kmalloc(need * 4);
        blur_tmp_px = blur_tmp ? need : 0;
        if (!blur_tmp) return;
    }
    gfx_read_region(blur_tmp, x, y, w, h);
    gfx_blur_buffer(blur_tmp, w, h, radius);
    gfx_blit_rrect_aa(blur_tmp, w, x, y, w, h, corner);
}

void gfx_frost_rrect(const uint32_t *src, int src_w, int sx, int sy,
                     int x, int y, int w, int h, int radius,
                     uint32_t color, uint8_t alpha)
{
    if (!fb || !src) return;
    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;
    if (radius < 1) radius = 1;

    uint32_t a = alpha;
    uint32_t cr = (color >> 16) & 0xFF, cg = (color >> 8) & 0xFF, cb = color & 0xFF;

    for (int row = 0; row < h; row++) {
        int py = y + row, syy = sy + row;
        int top = row < radius;
        int bot = row >= h - radius;
        int cap = top || bot;

        /* the rounded caps are resolved per pixel against the background,
           never by whole-row spans, so the arc stays smooth */
        int x0 = x + (cap ? radius : 0);
        int x1 = x + w - (cap ? radius : 0);
        if (x0 < cx0) x0 = cx0;
        if (x1 > cx1) x1 = cx1;
        if (x1 > x0 && py >= cy0 && py < cy1 && syy >= 0 && syy < src_w * 4096) {
            uint32_t *drow = fb + (uint32_t)py * pitch_px;
            int sxo = sx + (x0 - x);
            const uint32_t *sptr = src + (uint32_t)syy * src_w + (uint32_t)sxo;
            for (int px = x0; px < x1; px++) drow[px] = frost_px(*sptr++, cr, cg, cb, a);
        }

        if (!cap) continue;
        int ii = top ? row : (h - 1 - row);
        for (int j = 0; j < radius; j++) {
            int cov = cover_inside(j, ii, radius);
            if (!cov) continue;
            for (int side = 0; side < 2; side++) {
                int px = side ? (x + w - 1 - j) : (x + j);
                if (px < cx0 || px >= cx1 || py < cy0 || py >= cy1) continue;
                int csx = sx + (side ? w - 1 - j : j);
                uint32_t base = fb[(uint32_t)py * pitch_px + (uint32_t)px];
                if (cov >= 250) {
                    fb[(uint32_t)py * pitch_px + (uint32_t)px] = frost_px(src[(uint32_t)syy * src_w + (uint32_t)csx], cr, cg, cb, a);
                } else {
                    uint32_t tinted = frost_px(src[(uint32_t)syy * src_w + (uint32_t)csx], cr, cg, cb, a);
                    fb[(uint32_t)py * pitch_px + (uint32_t)px] = mix_rgb(base, tinted, (uint32_t)cov);
                }
            }
        }
    }
}

void gfx_rrect_vgrad(int x, int y, int w, int h, int radius, uint32_t top, uint32_t bottom)
{
    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;
    uint32_t r1 = (top >> 16) & 0xFF, g1 = (top >> 8) & 0xFF, b1 = top & 0xFF;
    uint32_t r2 = (bottom >> 16) & 0xFF, g2 = (bottom >> 8) & 0xFF, b2 = bottom & 0xFF;
    for (int yy = 0; yy < h; yy++) {
        int inset = 0, dy;
        if (yy < radius) { dy = radius - yy - 1; inset = radius - isqrt_i(radius * radius - dy * dy); }
        else if (yy >= h - radius) { dy = yy - (h - radius); inset = radius - isqrt_i(radius * radius - dy * dy); }
        int t = yy * 255 / (h > 1 ? h - 1 : 1);
        uint32_t rr = (r1 * (255 - t) + r2 * t) / 255;
        uint32_t gg = (g1 * (255 - t) + g2 * t) / 255;
        uint32_t bb = (b1 * (255 - t) + b2 * t) / 255;
        gfx_fill(x + inset, y + yy, w - 2 * inset, 1, (rr << 16) | (gg << 8) | bb);
    }
}

void gfx_line(int x0, int y0, int x1, int y1, int thick, uint32_t color, uint8_t alpha)
{
    int dx = x1 - x0, dy = y1 - y0;
    int steps = (dx > 0 ? dx : -dx) + (dy > 0 ? dy : -dy);
    if (steps <= 0) return;
    for (int i = 0; i <= steps; i++) {
        int px = x0 + dx * i / steps;
        int py = y0 + dy * i / steps;
        gfx_circle_aa(px, py, thick / 2, color, alpha);
    }
}


/* ------------------------------------------------------------------ MTRR */
/* The linear frame buffer is mapped UC by default.  Every full-screen blit
   then crawls, which is exactly what "卡" feels like on real hardware.  If
   the CPU has variable MTRRs we mark the LFB write-combining. */
static uint32_t msr_read_lo(uint32_t msr)
{
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return lo;
}
static void msr_write(uint32_t msr, uint32_t lo, uint32_t hi)
{
    asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static int mtrr_wc(uint32_t base, uint32_t bytes)
{
    uint32_t eax, ebx, ecx, edx;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1u));
    if (!(edx & (1u << 12))) return -1;               /* no MTRR at all */

    uint32_t def = msr_read_lo(0x1FF);
    if (def & (1u << 10)) return -1;          /* firmware locked MTRRs */
    uint32_t cap = msr_read_lo(0xFE);
    int vcnt = (int)(cap & 0xFF);
    if (vcnt <= 0) return -1;

    uint32_t size = 1u << 20;
    while (size < bytes) size <<= 1;
    uint32_t b = base & ~(size - 1u);
    if (b + size < base + bytes) b += size;           /* range overshoots */

    int slot = -1;
    for (int i = 0; i < vcnt; i++)
        if (!(msr_read_lo(0x200 + 2 * i) & (1u << 11))) { slot = i; break; }
    if (slot < 0) return -1;

    msr_write(0x200 + 2 * slot, b | 0x01u, 0);                 /* WC type */
    msr_write(0x201 + 2 * slot, (~(size - 1u) & 0xFFFFF000u) | (1u << 11), 0);
    msr_write(0x1FF, def | (1u << 11), 0);                     /* MTRR enable */
    return 0;
}

void gfx_init(uint32_t addr, uint32_t pitch_bytes, int w, int h)
{
    fb = (uint32_t*)addr;
    pitch_px = pitch_bytes / 4;
    W = w; H = h;
    front_fb = fb; front_pitch = pitch_px; front_w = w; front_h = h;
    tgt_depth = 0;
    scan_shadow = 0; scan_shadow_px = 0; scan_shadow_ready = 0;
    /* Give the LFB a write-combining MTRR when firmware left it uncached.
       This is a real-hardware path: TCG does not model the cost of UC reads,
       which is exactly why the desktop could look fine in QEMU and stutter on
       a laptop. */
    lfb_wc = addr ? mtrr_wc(addr, (uint32_t)pitch_bytes * (uint32_t)h) : -1;
    klog("gfx: LFB %s", lfb_wc == 0 ? "write-combining (MTRR)" : "uncached (MTRR unavailable)");
    gfx_reset_clip();
}

int gfx_width(void) { return W; }
int gfx_height(void) { return H; }
int gfx_ready(void) { return fb != 0; }
int gfx_lfb_wc(void) { return lfb_wc == 0; }
uint32_t gfx_lfb_addr(void) { return (uint32_t)(uintptr_t)front_fb; }
int gfx_pitch_px(void) { return front_pitch; }
int gfx_bpp(void) { return 32; }

void gfx_set_clip(int x, int y, int w, int h)
{
    cx0 = x; cy0 = y;
    cx1 = x + w; cy1 = y + h;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > W) cx1 = W;
    if (cy1 > H) cy1 = H;
}

void gfx_reset_clip(void)
{
    cx0 = 0; cy0 = 0; cx1 = W; cy1 = H;
}

void gfx_pixel(int x, int y, uint32_t color)
{
    if (!fb || x < cx0 || y < cy0 || x >= cx1 || y >= cy1) return;
    fb[(uint32_t)y * pitch_px + (uint32_t)x] = color;
}

void gfx_blit(const uint32_t *src, int src_pitch_px)
{
    if (!fb) return;
    for (int y = 0; y < H; y++) {
        uint32_t *d = fb + (uint32_t)y * pitch_px;
        const uint32_t *s = src + (uint32_t)y * src_pitch_px;
        memcpy(d, s, (size_t)W * 4);
    }
}

void gfx_capture(uint32_t *dst)
{
    if (!fb) return;
    for (int y = 0; y < H; y++) {
        const uint32_t *s = fb + (uint32_t)y * pitch_px;
        uint32_t *d = dst + (uint32_t)y * W;
        memcpy(d, s, (size_t)W * 4);
    }
}

void gfx_glow(int cx, int cy, int radius, uint32_t color, int strength)
{
    if (!fb || radius <= 0) return;
    uint32_t r = (color >> 16) & 0xFF, g = (color >> 8) & 0xFF, b = color & 0xFF;
    int r2 = radius * radius;
    for (int y = cy - radius; y <= cy + radius; y++) {
        if (y < cy0 || y >= cy1) continue;
        uint32_t *row = fb + (uint32_t)y * pitch_px;
        for (int x = cx - radius; x <= cx + radius; x++) {
            if (x < cx0 || x >= cx1) continue;
            int dx = x - cx, dy = y - cy;
            int d2 = dx * dx + dy * dy;
            if (d2 >= r2) continue;
            int fall = (r2 - d2) * strength / r2;   /* linear falloff */
            uint32_t px = row[x];
            uint32_t pr = (px >> 16) & 0xFF, pg = (px >> 8) & 0xFF, pb = px & 0xFF;
            row[x] = (((r * fall + pr * (255 - fall)) / 255) << 16) |
                     (((g * fall + pg * (255 - fall)) / 255) << 8) |
                     ((b * fall + pb * (255 - fall)) / 255);
        }
    }
}

uint32_t gfx_getpixel(int x, int y)
{
    if (!fb || x < 0 || y < 0 || x >= W || y >= H) return 0;
    return fb[(uint32_t)y * pitch_px + (uint32_t)x];
}

void gfx_fill(int x, int y, int w, int h, uint32_t color)
{
    if (!fb || w <= 0 || h <= 0) return;
    int x0 = x < cx0 ? cx0 : x;
    int y0 = y < cy0 ? cy0 : y;
    int x1 = (x + w) > cx1 ? cx1 : (x + w);
    int y1 = (y + h) > cy1 ? cy1 : (y + h);
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *row = fb + (uint32_t)yy * pitch_px;
        for (int xx = x0; xx < x1; xx++) row[xx] = color;
    }
}

void gfx_blend(int x, int y, int w, int h, uint32_t color, uint8_t alpha)
{
    if (!fb || w <= 0 || h <= 0 || alpha == 0) return;
    int x0 = x < cx0 ? cx0 : x;
    int y0 = y < cy0 ? cy0 : y;
    int x1 = (x + w) > cx1 ? cx1 : (x + w);
    int y1 = (y + h) > cy1 ? cy1 : (y + h);
    uint32_t a = alpha;
    uint32_t r = (color >> 16) & 0xFF, g = (color >> 8) & 0xFF, b = color & 0xFF;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *row = fb + (uint32_t)yy * pitch_px;
        for (int xx = x0; xx < x1; xx++) {
            uint32_t d = row[xx];
            uint32_t dr = (d >> 16) & 0xFF, dg = (d >> 8) & 0xFF, db = d & 0xFF;
            uint32_t nr = (r * a + dr * (255 - a)) >> 8;
            uint32_t ng = (g * a + dg * (255 - a)) >> 8;
            uint32_t nb = (b * a + db * (255 - a)) >> 8;
            row[xx] = (nr << 16) | (ng << 8) | nb;
        }
    }
}

void gfx_vgradient(int x, int y, int w, int h, uint32_t top, uint32_t bottom)
{
    if (h <= 0) return;
    uint32_t r1 = (top >> 16) & 0xFF, g1 = (top >> 8) & 0xFF, b1 = top & 0xFF;
    uint32_t r2 = (bottom >> 16) & 0xFF, g2 = (bottom >> 8) & 0xFF, b2 = bottom & 0xFF;
    for (int i = 0; i < h; i++) {
        uint32_t t = (uint32_t)i * 255u / (uint32_t)(h > 1 ? h - 1 : 1);
        uint32_t r = (r1 * (255 - t) + r2 * t) / 255;
        uint32_t g = (g1 * (255 - t) + g2 * t) / 255;
        uint32_t b = (b1 * (255 - t) + b2 * t) / 255;
        gfx_fill(x, y + i, w, 1, (r << 16) | (g << 8) | b);
    }
}

void gfx_hline(int x, int y, int w, uint32_t color) { gfx_fill(x, y, w, 1, color); }
void gfx_vline(int x, int y, int h, uint32_t color) { gfx_fill(x, y, 1, h, color); }

void gfx_outline(int x, int y, int w, int h, uint32_t color)
{
    gfx_hline(x, y, w, color);
    gfx_hline(x, y + h - 1, w, color);
    gfx_vline(x, y, h, color);
    gfx_vline(x + w - 1, y, h, color);
}

static int isqrt_i(int v)
{
    if (v <= 0) return 0;
    int r = 1;
    while ((r + 1) * (r + 1) <= v) r++;
    return r;
}

static int edge16(int r16, int dy16)
{
    int d2 = r16 * r16 - dy16 * dy16;
    if (d2 < 0) d2 = 0;
    int sq = isqrt_i(d2);
    int rem = (2 * sq + 1) ? (d2 - sq * sq) / (2 * sq + 1) : 0;
    if (rem > 15) rem = 15;
    return r16 - sq - rem;          /* exact inset, 1/16 px units */
}

/* Rounded-rect fill. 直边整条填，四个角改成 4x4 超采样的逐像素覆盖率：
   旧做法每行只给边界上 1 个像素做混合，圆弧第一行就直接内缩 12px，
   放大之后是一道"咬掉一块"的台阶（窗口、按钮四个角全是这个毛病）。
   逐像素覆盖率会让第一行的像素各自拿到 0..255 之间的值，弧线才是连续的。 */
static int cover4(int j, int i, int r)
{
    int inside = 0, R = r * 16;
    for (int a = 0; a < 4; a++) {
        int dx = R - (j * 16 + 2 + a * 4);
        for (int b = 0; b < 4; b++) {
            int dy = R - (i * 16 + 2 + b * 4);
            if (dx * dx + dy * dy <= R * R) inside++;
        }
    }
    return inside * 255 / 16;
}

static void rrect_emit(int x, int y, int w, int h, uint32_t color, int blend, uint8_t alpha)
{
    if (w <= 0 || h <= 0) return;
    if (blend) gfx_blend(x, y, w, h, color, alpha);
    else       gfx_fill(x, y, w, h, color);
}

static void rrect_spans(int x, int y, int w, int h, int radius,
                        uint32_t color, int blend, uint8_t alpha)
{
    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;
    if (radius < 0) radius = 0;
    if (radius == 0) { rrect_emit(x, y, w, h, color, blend, alpha); return; }

    /* 中间竖带整高铺满，左右两条去掉角的竖条，四角单独算覆盖率 */
    rrect_emit(x + radius, y, w - 2 * radius, h, color, blend, alpha);
    rrect_emit(x, y + radius, radius, h - 2 * radius, color, blend, alpha);
    rrect_emit(x + w - radius, y + radius, radius, h - 2 * radius, color, blend, alpha);

    for (int i = 0; i < radius; i++) {
        for (int j = 0; j < radius; j++) {
            int cov = cover4(j, i, radius);
            if (!cov) continue;
            uint8_t a = blend ? (uint8_t)(cov * alpha / 255) : (uint8_t)cov;
            blend_pixel(x + j, y + i, color, a);
            blend_pixel(x + w - 1 - j, y + i, color, a);
            blend_pixel(x + j, y + h - 1 - i, color, a);
            blend_pixel(x + w - 1 - j, y + h - 1 - i, color, a);
        }
    }
}

void gfx_rrect(int x, int y, int w, int h, int radius, uint32_t color)
{
    rrect_spans(x, y, w, h, radius, color, 0, 255);
}

void gfx_rrect_blend(int x, int y, int w, int h, int radius, uint32_t color, uint8_t alpha)
{
    rrect_spans(x, y, w, h, radius, color, 1, alpha);
}

/* outline by drawing two rounded rects would be costly; approximate with
 * hline/vline plus corner pixels */
void gfx_rrect_outline(int x, int y, int w, int h, int radius, uint32_t color)
{
    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;
    if (radius < 0) radius = 0;
    if (radius == 0) {
        gfx_hline(x, y, w, color); gfx_hline(x, y + h - 1, w, color);
        gfx_vline(x, y, h, color); gfx_vline(x + w - 1, y, h, color);
        return;
    }

    int r16 = radius * 16;
    gfx_hline(x + radius, y, w - 2 * radius, color);
    gfx_hline(x + radius, y + h - 1, w - 2 * radius, color);
    gfx_vline(x, y + radius, h - 2 * radius, color);
    gfx_vline(x + w - 1, y + radius, h - 2 * radius, color);

    for (int i = 0; i < radius; i++) {
        int e16 = (edge16(r16, r16 - (i * 16 + 2)) + edge16(r16, r16 - (i * 16 + 14))) / 2;
        int e = e16 >> 4, f16 = e16 & 15;
        uint8_t a = (uint8_t)(255 * (16 - f16) / 16);
        blend_pixel(x + e, y + i, color, a);
        blend_pixel(x + w - 1 - e, y + i, color, a);
        blend_pixel(x + e, y + h - 1 - i, color, a);
        blend_pixel(x + w - 1 - e, y + h - 1 - i, color, a);
    }
}

void gfx_circle(int cx, int cy, int r, uint32_t color)
{
    for (int dy = -r; dy <= r; dy++) {
        int dx = isqrt_i(r * r - dy * dy);
        gfx_hline(cx - dx, cy + dy, 2 * dx + 1, color);
    }
}

/* --------------------------------------------------------- alpha blending */
static inline uint32_t mix_rgb(uint32_t dst, uint32_t src, uint32_t a)
{
    uint32_t dr = (dst >> 16) & 0xFF, dg = (dst >> 8) & 0xFF, db = dst & 0xFF;
    uint32_t sr = (src >> 16) & 0xFF, sg = (src >> 8) & 0xFF, sb = src & 0xFF;
    uint32_t ia = 255 - a;
    uint32_t r = (sr * a + dr * ia) >> 8;
    uint32_t g = (sg * a + dg * ia) >> 8;
    uint32_t b = (sb * a + db * ia) >> 8;
    return (r << 16) | (g << 8) | b;
}

static inline void blend_pixel(int x, int y, uint32_t color, uint32_t a)
{
    if (!fb || !a || x < cx0 || y < cy0 || x >= cx1 || y >= cy1) return;
    uint32_t *p = fb + (uint32_t)y * pitch_px + (uint32_t)x;
    if (a >= 255) { *p = color; return; }
    *p = mix_rgb(*p, color, a);
}

static void draw_glyph(int x, int y, const uint8_t *g, int gw, int gh, int scale, uint32_t color)
{
    for (int row = 0; row < gh; row++) {
        const uint8_t *gr = g + (size_t)row * gw;
        for (int col = 0; col < gw; col++) {
            uint32_t a = gr[col];
            if (!a) continue;
            if (scale == 1) blend_pixel(x + col, y + row, color, a);
            else gfx_blend(x + col * scale, y + row * scale, scale, scale, color, (uint8_t)a);
        }
    }
}

/* body text is authored at 16x32 and box-filtered down to 8x16, so every
   pixel already carries four samples of the outline: curves stop stair-stepping */
static void draw_glyph_body(int x, int y, const uint8_t *g, uint32_t color)
{
    for (int row = 0; row < 16; row++) {
        for (int col = 0; col < 8; col++) {
            int a = 0;
            for (int sy = 0; sy < 3; sy++) {
                const uint8_t *gr = g + (size_t)(row * 3 + sy) * 24 + col * 3;
                a += gr[0] + gr[1] + gr[2];
            }
            a = (a + 4) / 9;
            /* the 3x source has thinner stems than the old 13 px bitmap; a
               square-root gamma puts the weight back without hardening edges */
            if (a) a = 255 - ((255 - a) * (255 - a)) / 255;
            if (a) blend_pixel(x + col, y + row, color, (uint32_t)a);
        }
    }
}

void gfx_char(int x, int y, char c, uint32_t color)
{
    uint8_t ch = (uint8_t)c;
    if (ch < 32 || ch > 126) return;
    if (!fb || x < cx0 || y < cy0 || x + 8 > cx1 || y + 16 > cy1) {
        /* fall back to the clipped path so a glyph never leaks outside */
        draw_glyph_body(x, y, &font24x48[ch - 32][0][0], color);
        return;
    }
    draw_glyph_body(x, y, &font24x48[ch - 32][0][0], color);
}

void gfx_mask_blit(int x, int y, int w, int h, const uint8_t *mask, uint32_t color)
{
    if (!fb || !mask || w <= 0 || h <= 0) return;
    for (int row = 0; row < h; row++) {
        for (int col = 0; col < w; col++) {
            uint32_t a = mask[(size_t)row * w + col];
            if (a) blend_pixel(x + col, y + row, color, a);
        }
    }
}


/* --- UTF-8 aware text ---------------------------------------------------
   The 8x16 and 24x48 atlases only carry ascii. Anything above 0x7f is
   decoded as UTF-8 and routed to the bitmap CJK table, which is 16x16 with
   four bits of alpha per pixel; blend_pixel() does the mixing so the glyphs
   pick up the same gamma corrected antialiasing as the latin face. */
static int utf8_code(const char *p, int *used)
{
    const unsigned char *s = (const unsigned char *)p;
    if (s[0] < 0x80) { *used = 1; return s[0]; }
    if ((s[0] & 0xE0) == 0xC0) { *used = 2; return ((s[0] & 0x1F) << 6) | (s[1] & 0x3F); }
    if ((s[0] & 0xF0) == 0xE0) { *used = 3; return ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); }
    if ((s[0] & 0xF8) == 0xF0) { *used = 4; return 0x2FFF; }
    *used = 1; return -1;
}

void gfx_cjk(int x, int y, const uint8_t *g, uint32_t color, int scale)
{
    if (!g || !fb) return;
    if (scale < 1) scale = 1;
    for (int row = 0; row < 16; row++) {
        const uint8_t *src = g + row * 8;
        for (int col = 0; col < 16; col++) {
            uint8_t a = (col & 1) ? (uint8_t)(src[col >> 1] & 0x0F) : (uint8_t)(src[col >> 1] >> 4);
            if (!a) continue;
            uint32_t aa = (uint32_t)a * 17u;
            if (scale == 1) { blend_pixel(x + col, y + row, color, aa); continue; }
            for (int dy = 0; dy < scale; dy++)
                for (int dx = 0; dx < scale; dx++)
                    blend_pixel(x + col * scale + dx, y + row * scale + dy,
                                color, aa);
        }
    }
}

void gfx_cjk32(int x, int y, const uint8_t *g, uint32_t color)
{
    if (!g || !fb) return;
    for (int row = 0; row < 32; row++) {
        const uint8_t *src = g + row * 16;
        for (int col = 0; col < 32; col++) {
            uint8_t a = (col & 1) ? (uint8_t)(src[col >> 1] & 0x0F)
                                 : (uint8_t)(src[col >> 1] >> 4);
            if (!a) continue;
            blend_pixel(x + col, y + row, color, (uint32_t)a * 17u);
        }
    }
}

void gfx_text(int x, int y, const char *s, uint32_t color, int scale)
{
    if (scale < 1) scale = 1;
    int cx = x;
    for (const char *p = s; *p; ) {
        if (*p == '\n') { cx = x; y += 16 * scale; p++; continue; }
        unsigned char b = (unsigned char)*p;
        if (b < 0x80) {
            if (b >= 32 && b <= 126) {
                if (scale == 1) draw_glyph_body(cx, y, &font24x48[b - 32][0][0], color);
                else if (scale == 2) draw_glyph(cx, y, &font16x32[b - 32][0][0], 16, 32, 1, color);
                else draw_glyph(cx, y, &font8x16[b - 32][0][0], 8, 16, scale, color);
            }
            cx += 8 * scale;
            p++;
            continue;
        }
        int code = 0, used = 1;
        code = utf8_code(p, &used);
        const uint8_t *g32 = cjk32_glyph(code);
        const uint8_t *gl = cjk_glyph(code);
        if (scale == 2 && g32) { gfx_cjk32(cx, y, g32, color); cx += 32; }
        else if (gl) { gfx_cjk(cx, y, gl, color, scale); cx += 16 * scale; }
        else if (code > 0x7F) { cx += 8 * scale; }
        p += used;
    }
}

void gfx_text_large(int x, int y, const char *s, uint32_t color)
{
    int cx = x;
    for (const char *p = s; *p; ) {
        if (*p == '\n') { cx = x; y += 32; p++; continue; }
        if ((unsigned char)*p < 0x80) {
            uint8_t ch = (uint8_t)*p;
            if (ch >= 32 && ch <= 126) {
                draw_glyph(cx, y, &font16x32[ch - 32][0][0], 16, 32, 1, color);
            }
            cx += 16; p++; continue;
        }
        int code = 0, used = 1;
        code = utf8_code(p, &used);
        const uint8_t *g32 = cjk32_glyph(code);
        if (g32) gfx_cjk32(cx, y, g32, color);
        else {
            const uint8_t *g16 = cjk_glyph(code);
            if (g16) gfx_cjk(cx, y, g16, color, 2);
        }
        cx += 32;
        p += used;
    }
}

/* 16x32 text resampled from the 24x48 grayscale atlas with bilinear alpha.
   Used where notification titles must stay smooth on ordinary LCDs. */
void gfx_text_aa(int x, int y, const char *s, uint32_t color)
{
    int cx = x;
    for (const char *p = s; *p; ) {
        if (*p == '\n') { cx = x; y += 32; p++; continue; }
        if ((unsigned char)*p < 0x80) {
            uint8_t ch = (uint8_t)*p;
            if (ch >= 32 && ch <= 126) {
                const uint8_t *g = &font24x48[ch - 32][0][0];
                for (int row = 0; row < 32; row++) {
                    for (int col = 0; col < 16; col++) {
                        float sy = ((float)row + 0.5f) * 48.0f / 32.0f - 0.5f;
                        float sx = ((float)col + 0.5f) * 24.0f / 16.0f - 0.5f;
                        int y0 = (int)sy, x0 = (int)sx;
                        float fy = sy - y0, fx = sx - x0;
                        if (y0 < 0) { y0 = 0; fy = 0; }
                        if (x0 < 0) { x0 = 0; fx = 0; }
                        int y1 = y0 + 1 < 48 ? y0 + 1 : y0;
                        int x1 = x0 + 1 < 24 ? x0 + 1 : x0;
                        float a00 = g[y0 * 24 + x0], a10 = g[y0 * 24 + x1];
                        float a01 = g[y1 * 24 + x0], a11 = g[y1 * 24 + x1];
                        float top = a00 * (1.0f - fx) + a10 * fx;
                        float bot = a01 * (1.0f - fx) + a11 * fx;
                        int a = (int)(top * (1.0f - fy) + bot * fy + 0.5f);
                        if (a) blend_pixel(cx + col, y + row, color, (uint32_t)a);
                    }
                }
            }
            cx += 16; p++; continue;
        }
        int code = 0, used = 1;
        code = utf8_code(p, &used);
        const uint8_t *g32 = cjk32_glyph(code);
        if (g32) gfx_cjk32(cx, y, g32, color);
        else {
            const uint8_t *g16 = cjk_glyph(code);
            if (g16) gfx_cjk(cx, y, g16, color, 2);
        }
        cx += 32;
        p += used;
    }
}

void gfx_text_clipped(int x, int y, int max_w, const char *s, uint32_t color, int scale)
{
    if (scale < 1) scale = 1;
    int cx = x;
    for (const char *p = s; *p; ) {
        unsigned char b = (unsigned char)*p;
        int adv = 8 * scale;
        if (b >= 0x80) {
            int code = 0, used = 1;
            code = utf8_code(p, &used);
            const uint8_t *gl = cjk_glyph(code);
            if (gl) adv = 16 * scale;
            if (cx + adv > x + max_w) break;
            if (gl) gfx_cjk(cx, y, gl, color, scale);
            cx += adv;
            p += used;
            continue;
        }
        if (cx + adv > x + max_w) break;
        if (*p == '\n') { cx = x; y += 16 * scale; p++; continue; }
        if (b >= 32 && b <= 126) {
            if (scale == 1) draw_glyph_body(cx, y, &font24x48[b - 32][0][0], color);
            else draw_glyph(cx, y, &font8x16[b - 32][0][0], 8, 16, scale, color);
        }
        cx += adv;
        p++;
    }
}

int gfx_text_width(const char *s, int scale)
{
    if (scale < 1) scale = 1;
    int w = 0;
    for (const char *p = s; *p; ) {
        if (*p == '\n') { p++; continue; }
        if ((unsigned char)*p < 0x80) { w += 8; p++; continue; }
        int code = 0, used = 1;
        code = utf8_code(p, &used);
        w += cjk_glyph(code) ? 16 : 8;
        p += used;
    }
    return w * scale;
}

/* --------------------------------------------------------- region blitting */
void gfx_clip_bounds(int *a, int *b, int *c, int *d)
{
    *a = cx0; *b = cy0; *c = cx1; *d = cy1;
}

void gfx_read_region(uint32_t *dst, int x, int y, int w, int h)
{
    for (int row = 0; row < h; row++)
        for (int col = 0; col < w; col++)
            dst[(uint32_t)row * w + col] = gfx_getpixel(x + col, y + row);
}

void gfx_blit_scaled(const uint32_t *src, int sw, int sh, int dx, int dy, int dw, int dh)
{
    if (!fb || !src || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    uint32_t sx_step = (uint32_t)(((uint32_t)sw << 16) / (uint32_t)dw);
    uint32_t sy_step = (uint32_t)(((uint32_t)sh << 16) / (uint32_t)dh);
    for (int y = 0; y < dh; y++) {
        int py = dy + y;
        if (py < cy0 || py >= cy1) continue;
        uint32_t syf = (uint32_t)y * sy_step;
        int sy0 = (int)(syf >> 16);
        int fy = (int)(syf & 0xFFFF);
        int sy1 = sy0 + 1;
        if (sy0 >= sh) sy0 = sw ? sh - 1 : 0;
        if (sy1 >= sh) sy1 = sh - 1;
        const uint32_t *r0 = src + (size_t)sy0 * (uint32_t)sw;
        const uint32_t *r1 = src + (size_t)sy1 * (uint32_t)sw;
        uint32_t *drow = fb + (uint32_t)py * pitch_px;
        for (int x = 0; x < dw; x++) {
            int px = dx + x;
            if (px < cx0 || px >= cx1) continue;
            uint32_t sxf = (uint32_t)x * sx_step;
            int sx0 = (int)(sxf >> 16);
            int fx = (int)(sxf & 0xFFFF);
            int sx1 = sx0 + 1;
            if (sx0 >= sw) sx0 = sw - 1;
            if (sx1 >= sw) sx1 = sw - 1;
            uint32_t a = r0[sx0], b = r0[sx1], c = r1[sx0], d = r1[sx1];
            int fx8 = fx >> 8, fy8 = fy >> 8;
            int w00 = (256 - fx8) * (256 - fy8);
            int w10 = fx8 * (256 - fy8);
            int w01 = (256 - fx8) * fy8;
            int w11 = fx8 * fy8;
            int rr = (((a >> 16) & 0xFF) * w00 + ((b >> 16) & 0xFF) * w10 +
                      ((c >> 16) & 0xFF) * w01 + ((d >> 16) & 0xFF) * w11) >> 16;
            int gg = (((a >> 8) & 0xFF) * w00 + ((b >> 8) & 0xFF) * w10 +
                      ((c >> 8) & 0xFF) * w01 + ((d >> 8) & 0xFF) * w11) >> 16;
            int bb = ((a & 0xFF) * w00 + (b & 0xFF) * w10 +
                      (c & 0xFF) * w01 + (d & 0xFF) * w11) >> 16;
            if (rr > 255) rr = 255;
            if (gg > 255) gg = 255;
            if (bb > 255) bb = 255;
            drow[px] = RGB(rr, gg, bb);
        }
    }
}

const uint32_t *gfx_front(int *w, int *h, int *pitch_px)
{
    if (w) *w = front_w;
    if (h) *h = front_h;
    if (pitch_px) *pitch_px = front_pitch;
    return front_fb;
}

void gfx_blit_region(const uint32_t *src, int src_w, int sx, int sy,
                     int w, int h, int dx, int dy)
{
    if (!fb) return;
    for (int row = 0; row < h; row++) {
        int y = dy + row, srow = sy + row;
        if (y < cy0 || y >= cy1 || srow < 0 || srow >= gfx_height()) continue;
        for (int col = 0; col < w; col++) {
            int x = dx + col, scol = sx + col;
            if (x < cx0 || x >= cx1 || scol < 0 || scol >= src_w) continue;
            fb[(uint32_t)y * pitch_px + (uint32_t)x] = src[(uint32_t)srow * (uint32_t)src_w + (uint32_t)scol];
        }
    }
}

/* -------------------------------------------------------- gaussian blur ----
 * Three box-blur passes approximate a gaussian closely enough for UI glass.
 */
#define BLUR_MAX_W 1024
#define BLUR_MAX_H 768
static uint32_t *blur_scratch;
static uint32_t *blur_spare;    /* ping-pong target, never the source itself */

static uint32_t *blur_work(void)
{
    if (!blur_scratch)
        blur_scratch = (uint32_t *)kmalloc((size_t)BLUR_MAX_W * BLUR_MAX_H * 4);
    return blur_scratch;
}

static uint32_t *blur_aux(void)
{
    if (!blur_spare)
        blur_spare = (uint32_t *)kmalloc((size_t)BLUR_MAX_W * BLUR_MAX_H * 4);
    return blur_spare;
}

/* exact reciprocal for the window mean: win is 3..33 and the channel sum is
   at most 255*win, so (sum*magic)>>24 == sum/win with no integer division */
static inline uint32_t blur_magic(int win)
{
    return (uint32_t)((0x1000000u + (uint32_t)win - 1u) / (uint32_t)win);
}

static void box_blur_h(uint32_t *img, uint32_t *tmp, int w, int h, int radius)
{
    if (radius < 1) radius = 1;
    uint32_t magic = blur_magic(2 * radius + 1);
    for (int y = 0; y < h; y++) {
        uint32_t *row = img + (uint32_t)y * w;
        uint32_t *out = tmp + (uint32_t)y * w;
        uint32_t sr = 0, sg = 0, sb = 0;
        int win = 0;
        for (int x = -radius; x <= radius; x++) {
            int xi = x < 0 ? 0 : (x >= w ? w - 1 : x);
            uint32_t p = row[xi];
            sr += (p >> 16) & 0xFF; sg += (p >> 8) & 0xFF; sb += p & 0xFF;
            win++;
        }
        for (int x = 0; x < w; x++) {
            out[x] = (((sr * magic) >> 24) << 16) | (((sg * magic) >> 24) << 8) | ((sb * magic) >> 24);
            int xo = x - radius;      xo = xo < 0 ? 0 : (xo >= w ? w - 1 : xo);
            int xn = x + radius + 1;  xn = xn < 0 ? 0 : (xn >= w ? w - 1 : xn);
            uint32_t po = row[xo], pn = row[xn];
            sr -= (po >> 16) & 0xFF; sg -= (po >> 8) & 0xFF; sb -= po & 0xFF;
            sr += (pn >> 16) & 0xFF; sg += (pn >> 8) & 0xFF; sb += pn & 0xFF;
        }
    }
}

static void box_blur_v(uint32_t *img, uint32_t *tmp, int w, int h, int radius)
{
    if (radius < 1) radius = 1;
    uint32_t magic = blur_magic(2 * radius + 1);
    for (int x = 0; x < w; x++) {
        uint32_t sr = 0, sg = 0, sb = 0;
        int win = 0;
        for (int y = -radius; y <= radius; y++) {
            int yi = y < 0 ? 0 : (y >= h ? h - 1 : y);
            uint32_t p = img[(uint32_t)yi * w + x];
            sr += (p >> 16) & 0xFF; sg += (p >> 8) & 0xFF; sb += p & 0xFF;
            win++;
        }
        for (int y = 0; y < h; y++) {
            tmp[(uint32_t)y * w + x] = (((sr * magic) >> 24) << 16) | (((sg * magic) >> 24) << 8) | ((sb * magic) >> 24);
            int yo = y - radius;     yo = yo < 0 ? 0 : (yo >= h ? h - 1 : yo);
            int yn = y + radius + 1; yn = yn < 0 ? 0 : (yn >= h ? h - 1 : yn);
            uint32_t po = img[(uint32_t)yo * w + x], pn = img[(uint32_t)yn * w + x];
            sr -= (po >> 16) & 0xFF; sg -= (po >> 8) & 0xFF; sb -= po & 0xFF;
            sr += (pn >> 16) & 0xFF; sg += (pn >> 8) & 0xFF; sb += pn & 0xFF;
        }
    }
}

/*
 * Three box passes approximate a gaussian. The old version copied the whole
 * buffer back after every sweep (six full-frame memcpys); this ping-pongs
 * between the image and the scratch page instead, so the six sweeps run
 * back-to-back with no memory traffic. The third pass ends in the image
 * itself, which is where the result needs to be.
 */
void gfx_blur_buffer(uint32_t *img, int w, int h, int radius)
{
    if (!img || w <= 0 || h <= 0 || w > BLUR_MAX_W || h > BLUR_MAX_H) return;
    if (radius < 1) return;
    int r = radius > 16 ? 16 : radius;
    uint32_t *tmp = blur_aux();
    if (!tmp || tmp == img) return;
    for (int pass = 0; pass < 3; pass++) {
        box_blur_h(img, tmp, w, h, r);   /* img -> tmp */
        box_blur_v(tmp, img, w, h, r);   /* tmp -> img */
    }
}

void gfx_blur_rect(int x, int y, int w, int h, int radius)
{
    /* clamp the request to the screen and to the scratch buffer */
    if (!fb || w <= 0 || h <= 0) return;
    int rx0 = x, ry0 = y, rx1 = x + w, ry1 = y + h;
    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx1 > gfx_width()) rx1 = gfx_width();
    if (ry1 > gfx_height()) ry1 = gfx_height();
    int bw = rx1 - rx0, bh = ry1 - ry0;
    if (bw <= 2 || bh <= 2 || bw > BLUR_MAX_W || bh > BLUR_MAX_H) return;

    for (int row = 0; row < bh; row++) {
        uint32_t *src = fb + (uint32_t)(ry0 + row) * pitch_px + (uint32_t)rx0;
        memcpy(blur_work() + (uint32_t)row * bw, src, (size_t)bw * 4);
    }
    gfx_blur_buffer(blur_work(), bw, bh, radius);
    for (int row = 0; row < bh; row++) {
        uint32_t *dst = fb + (uint32_t)(ry0 + row) * pitch_px + (uint32_t)rx0;
        memcpy(dst, blur_work() + (uint32_t)row * bw, (size_t)bw * 4);
    }
}

/* RGB565 frame blit, used by the remote browser view.  The source is exactly
   the destination size; clipping keeps it inside the window content area. */
void gfx_blit_rgb565(const uint16_t *src, int sw, int sh, int dx, int dy)
{
    if (!fb || !src) return;
    for (int row = 0; row < sh; row++) {
        int y = dy + row;
        if (y < cy0 || y >= cy1 || y < 0 || y >= H) continue;
        const uint16_t *s = src + (uint32_t)row * (uint32_t)sw;
        uint32_t *d = fb + (uint32_t)y * pitch_px;
        for (int col = 0; col < sw; col++) {
            int x = dx + col;
            if (x < cx0 || x >= cx1 || x < 0 || x >= W) continue;
            uint16_t v = s[col];
            uint32_t r = (v >> 11) & 0x1F, g = (v >> 5) & 0x3F, b = v & 0x1F;
            d[x] = ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
        }
    }
}
