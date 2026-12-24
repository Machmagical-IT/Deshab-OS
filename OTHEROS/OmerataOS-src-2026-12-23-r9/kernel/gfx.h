#ifndef GFX_H
#define GFX_H
#include "kstd.h"

#define RGB(r, g, b) ((uint32_t)(((r) << 16) | ((g) << 8) | (b)))

void gfx_init(uint32_t fb_addr, uint32_t pitch_bytes, int w, int h);
int  gfx_width(void);
int  gfx_height(void);
int  gfx_ready(void);
int  gfx_lfb_wc(void);
uint32_t gfx_lfb_addr(void);
int  gfx_pitch_px(void);
int  gfx_bpp(void);

void gfx_set_clip(int x, int y, int w, int h);
void gfx_reset_clip(void);

void gfx_fill(int x, int y, int w, int h, uint32_t color);
void gfx_blend(int x, int y, int w, int h, uint32_t color, uint8_t alpha);
void gfx_vgradient(int x, int y, int w, int h, uint32_t top, uint32_t bottom);
void gfx_hline(int x, int y, int w, uint32_t color);
void gfx_vline(int x, int y, int h, uint32_t color);
void gfx_outline(int x, int y, int w, int h, uint32_t color);
void gfx_rrect(int x, int y, int w, int h, int radius, uint32_t color);
void gfx_rrect_blend(int x, int y, int w, int h, int radius, uint32_t color, uint8_t alpha);
void gfx_rrect_outline(int x, int y, int w, int h, int radius, uint32_t color);
void gfx_circle(int cx, int cy, int r, uint32_t color);
void gfx_pixel(int x, int y, uint32_t color);
uint32_t gfx_getpixel(int x, int y);
void gfx_blit(const uint32_t *src, int src_pitch_px);
/* nearest-neighbour scale blit, used by Mission Control thumbnails */
void gfx_blit_scaled(const uint32_t *src, int sw, int sh, int dx, int dy, int dw, int dh);
/* the scanout surface, for code that needs to read what is on screen */
const uint32_t *gfx_front(int *w, int *h, int *pitch_px);
void gfx_capture(uint32_t *dst);
void gfx_glow(int cx, int cy, int radius, uint32_t color, int strength);

void gfx_text(int x, int y, const char *s, uint32_t color, int scale);
void gfx_cjk(int x, int y, const uint8_t *glyph, uint32_t color, int scale);
void gfx_cjk32(int x, int y, const uint8_t *glyph, uint32_t color);
void gfx_text_large(int x, int y, const char *s, uint32_t color);
void gfx_text_aa(int x, int y, const char *s, uint32_t color);
void gfx_char(int x, int y, char c, uint32_t color);
void gfx_mask_blit(int x, int y, int w, int h, const uint8_t *mask, uint32_t color);
void gfx_text_clipped(int x, int y, int max_w, const char *s, uint32_t color, int scale);
int  gfx_text_width(const char *s, int scale);
int  gfx_font_h(int scale);

void gfx_read_region(uint32_t *dst, int x, int y, int w, int h);
void gfx_blit_rgb565(const uint16_t *src, int sw, int sh, int dx, int dy);
void gfx_blit_region(const uint32_t *src, int src_w, int sx, int sy,
                     int w, int h, int dx, int dy);
void gfx_blur_buffer(uint32_t *img, int w, int h, int radius);
void gfx_clip_bounds(int *x0, int *y0, int *x1, int *y1);
void gfx_blur_rect(int x, int y, int w, int h, int radius);
/* blur the screen region and write it back clipped to a rounded rect --
   a square blur pass would leave hard corners behind the glass */
void gfx_blur_rrect(int x, int y, int w, int h, int corner, int radius);
/* copy a buffer back with rounded, anti-aliased coverage */
void gfx_blit_rrect_aa(const uint32_t *src, int src_w, int x, int y, int w, int h, int radius);
/* real-time frosted glass: reads what is on screen right now, blurs it at half
   resolution (2x2 downsample) and writes it back tinted with rounded corners */
void gfx_frost_cache(const uint32_t *src, int sw, int sh,
                    int x, int y, int w, int h, int radius,
                    uint32_t tint, uint8_t alpha);
void gfx_frost_live(int x, int y, int w, int h, int corner, int blur,
                    uint32_t color, uint8_t alpha);

/* copy a region of `src` to the screen while tinting it in the same pass --
   the single cheapest way to composite frosted glass */
void gfx_frost_rrect(const uint32_t *src, int src_w, int sx, int sy,
                     int x, int y, int w, int h, int radius,
                     uint32_t color, uint8_t alpha);
/* 1px anti-aliased rounded border */
void gfx_border_aa(int x, int y, int w, int h, int radius, uint32_t color, uint8_t alpha);

/* offscreen surface: while active every draw call lands in `buf` instead of
   the frame buffer (used to supersample icons/wallpapers before downscaling) */
void gfx_target_begin(uint32_t *buf, int w, int h);
void gfx_target_end(void);
uint32_t *gfx_back_alloc(int w, int h);
void gfx_present(const uint32_t *buf);
void gfx_front_dirty(void);

/* anti-aliased shapes (analytic coverage, used by icons and glass edges) */
void gfx_rrect_vgrad(int x, int y, int w, int h, int radius, uint32_t top, uint32_t bottom);
void gfx_rrect_aa(int x, int y, int w, int h, int radius, uint32_t color, uint8_t alpha);
void gfx_circle_aa(int cx, int cy, int r, uint32_t color, uint8_t alpha);
void gfx_line(int x0, int y0, int x1, int y1, int thick, uint32_t color, uint8_t alpha);

#endif
