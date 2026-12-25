/* mcpack.c — Minecraft Java 1.20.1 官方原版材质加载与整数 alpha 绘制
 *
 * 从 FAT32 读取 system/deshab64/desktop/textures/MCPACK.BIN（由 gen_mcpack.py
 * 从校验过 SHA-1 的官方 client.jar 提取）。仅供 3D 桌面使用；2D Dock/顶栏/菜单
 * 不读 g_mcpack，保持 Aqua 原样。所有混合与缩放均为纯整数运算，零浮点。
 */
#include "mcpack.h"

#define MCPACK_PATH "system/deshab64/desktop/textures/MCPACK.BIN"
#define MCPACK_EXPECT_BYTES MCPACK_FILE_BYTES

u32 g_mcpack[MCP_TILE_COUNT][MCP_TILE_PX];
int g_mcpack_loaded = 0;

static u32 g_ui_sprites[MCP_UI_SPR_TOTAL_PX];

typedef struct {
    int w, h, offset;   /* offset 以 u32 像素为单位 */
} mcp_spr_desc;

static const mcp_spr_desc g_spr_desc[MCP_UI_SPR_COUNT] = {
    { MCP_SPR_HOTBAR_W,     MCP_SPR_HOTBAR_H,     0 },
    { MCP_SPR_HOTBAR_SEL_W, MCP_SPR_HOTBAR_SEL_H, MCP_SPR_HOTBAR_W * MCP_SPR_HOTBAR_H },
    { MCP_SPR_CROSS_W,      MCP_SPR_CROSS_H,      MCP_SPR_HOTBAR_W * MCP_SPR_HOTBAR_H + MCP_SPR_HOTBAR_SEL_W * MCP_SPR_HOTBAR_SEL_H },
    { MCP_SPR_BUTTON_W,     MCP_SPR_BUTTON_H,     MCP_SPR_HOTBAR_W * MCP_SPR_HOTBAR_H + MCP_SPR_HOTBAR_SEL_W * MCP_SPR_HOTBAR_SEL_H + MCP_SPR_CROSS_W * MCP_SPR_CROSS_H },
    { MCP_SPR_BUTTON_W,     MCP_SPR_BUTTON_H,     MCP_SPR_HOTBAR_W * MCP_SPR_HOTBAR_H + MCP_SPR_HOTBAR_SEL_W * MCP_SPR_HOTBAR_SEL_H + MCP_SPR_CROSS_W * MCP_SPR_CROSS_H + MCP_SPR_BUTTON_W * MCP_SPR_BUTTON_H },
};

u32 mcpack_px(int tile, int x, int y) {
    if (tile < 0 || tile >= MCP_TILE_COUNT) return 0xFF000000u;
    if (x < 0) x = 0;
    if (x >= MCP_TILE) x = MCP_TILE - 1;
    if (y < 0) y = 0;
    if (y >= MCP_TILE) y = MCP_TILE - 1;
    return g_mcpack[tile][y * MCP_TILE + x];
}

int mcpack_load(void) {
    u8 *data = 0;
    u32 size = 0;
    if (f32_read_path_lfn_w(MCPACK_PATH, &data, &size) != 0 || !data) {
        slog("[mcpack] ERROR: vanilla MCPACK.BIN missing (no self-drawn fallback)");
        return -1;
    }
    if (size != MCPACK_EXPECT_BYTES) {
        slog_num("[mcpack] ERROR: MCPACK.BIN size=", size);
        slog_num("[mcpack] expected=", MCPACK_EXPECT_BYTES);
        return -1;
    }
    /* 字节流即小端 u32（0xAARRGGBB），按字节拷贝避免未对齐访问 */
    u8 *dst = (u8 *)g_mcpack;
    u32 tiles_bytes = MCP_TILE_COUNT * MCP_TILE_BYTES;
    for (u32 i = 0; i < tiles_bytes; i++) dst[i] = data[i];
    u8 *spr_dst = (u8 *)g_ui_sprites;
    for (u32 i = tiles_bytes; i < size; i++) spr_dst[i - tiles_bytes] = data[i];
    g_mcpack_loaded = 1;
    slog("[mcpack] loaded vanilla MC 1.20.1 pack (54 tiles + 5 UI sprites)");
    return 0;
}

/* 整数 alpha 混合，输出 GOP 使用的 0xFFRRGGBB */
static void mcp_put_px(du_context *ctx, int x, int y, u32 c) {
    if (!ctx || !ctx->fb) return;
    if (x < 0 || y < 0 || (u32)x >= ctx->width || (u32)y >= ctx->height) return;
    u32 a = (c >> 24) & 0xFFu;
    if (a == 0) return;
    if (a == 255) {
        du_pixel(ctx, x, y, 0xFF000000u | (c & 0x00FFFFFFu));
        return;
    }
    u32 *row = (u32 *)((u8 *)ctx->fb + (u64)y * ctx->pitch);
    u32 d = row[x];
    u32 ia = 255u - a;
    u32 r = (((c >> 16) & 0xFFu) * a + ((d >> 16) & 0xFFu) * ia) / 255u;
    u32 g = (((c >> 8) & 0xFFu) * a + ((d >> 8) & 0xFFu) * ia) / 255u;
    u32 b = ((c & 0xFFu) * a + (d & 0xFFu) * ia) / 255u;
    du_pixel(ctx, x, y, 0xFF000000u | (r << 16) | (g << 8) | b);
}

void mcpack_blit_tile(du_context *ctx, int tile, int x, int y, int scale) {
    if (!ctx || tile < 0 || tile >= MCP_TILE_COUNT || scale < 1) return;
    for (int j = 0; j < MCP_TILE; j++) {
        for (int i = 0; i < MCP_TILE; i++) {
            u32 c = g_mcpack[tile][j * MCP_TILE + i];
            for (int sy = 0; sy < scale; sy++)
                for (int sx = 0; sx < scale; sx++)
                    mcp_put_px(ctx, x + i * scale + sx, y + j * scale + sy, c);
        }
    }
}

void mcpack_blit_sprite(du_context *ctx, int spr, int x, int y, int scale) {
    if (!ctx || spr < 0 || spr >= MCP_UI_SPR_COUNT || scale < 1) return;
    const mcp_spr_desc *d = &g_spr_desc[spr];
    const u32 *src = g_ui_sprites + d->offset;
    for (int j = 0; j < d->h; j++) {
        for (int i = 0; i < d->w; i++) {
            u32 c = src[j * d->w + i];
            for (int sy = 0; sy < scale; sy++)
                for (int sx = 0; sx < scale; sx++)
                    mcp_put_px(ctx, x + i * scale + sx, y + j * scale + sy, c);
        }
    }
}

/* 把 src 的 (sx, sy, 1x1) 像素平铺到目标矩形 (dx, dy, dw, dh) */
static void mcp_tile_region(du_context *ctx, const u32 *src, int sw, int sh,
                            int sx0, int sy0, int tw, int th,
                            int dx, int dy, int dw, int dh) {
    if (tw <= 0 || th <= 0 || dw <= 0 || dh <= 0) return;
    for (int j = 0; j < dh; j++) {
        int sy = sy0 + (j % th);
        if (sy < 0 || sy >= sh) continue;
        for (int i = 0; i < dw; i++) {
            int sx = sx0 + (i % tw);
            if (sx < 0 || sx >= sw) continue;
            mcp_put_px(ctx, dx + i, dy + j, src[sy * sw + sx]);
        }
    }
}

void mcpack_blit_button(du_context *ctx, int hover, int x, int y, int w, int h) {
    if (!ctx || w <= 0 || h <= 0) return;
    int spr = hover ? MCP_UI_SPR_BUTTON_HOVER : MCP_UI_SPR_BUTTON;
    const mcp_spr_desc *d = &g_spr_desc[spr];
    const u32 *src = g_ui_sprites + d->offset;
    int b = 4;                      /* 原版按钮 1px 黑边 + 内部斜角均落在 4px 角块内 */
    int sw = d->w, sh = d->h;
    if (w < 2 * b || h < 2 * b) b = 1;
    int cw = w - 2 * b, ch = h - 2 * b;
    int csw = sw - 2 * b, csh = sh - 2 * b;

    /* 四个角原样平铺到对应角（w/h 等于源尺寸时 1:1） */
    mcp_tile_region(ctx, src, sw, sh, 0, 0, b, b, x, y, b, b);
    mcp_tile_region(ctx, src, sw, sh, sw - b, 0, b, b, x + w - b, y, b, b);
    mcp_tile_region(ctx, src, sw, sh, 0, sh - b, b, b, x, y + h - b, b, b);
    mcp_tile_region(ctx, src, sw, sh, sw - b, sh - b, b, b, x + w - b, y + h - b, b, b);
    /* 上下边水平平铺、左右边垂直平铺、中心平铺 */
    mcp_tile_region(ctx, src, sw, sh, b, 0, csw, b, x + b, y, cw, b);
    mcp_tile_region(ctx, src, sw, sh, b, sh - b, csw, b, x + b, y + h - b, cw, b);
    mcp_tile_region(ctx, src, sw, sh, 0, b, b, csh, x, y + b, b, ch);
    mcp_tile_region(ctx, src, sw, sh, sw - b, b, b, csh, x + w - b, y + b, b, ch);
    mcp_tile_region(ctx, src, sw, sh, b, b, csw, csh, x + b, y + b, cw, ch);
}
