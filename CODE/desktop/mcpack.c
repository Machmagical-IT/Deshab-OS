/* mcpack.c — Minecraft 默认材质包运行时加载与绘制（P2 统一 UI）
 *
 * 从 FAT32 读取 system/deshab64/desktop/textures/MCPACK.BIN（53×1024B），
 * 直接落到 g_mcpack。零浮点、无 libc、整数运算。
 * 3D 场景与 2D 外壳共用 g_mcpack，颜色统一 0xFFRRGGBB。
 *
 * 错误码（登记于 docs/STATUS.md）：
 *   V3D-E04 MCPACK.BIN 尺寸不符/损坏
 */
#include "mcpack.h"

#define MCPACK_PATH "system/deshab64/desktop/textures/MCPACK.BIN"
#define MCPACK_EXPECT_BYTES (MCP_TILE_COUNT * MCP_TILE_BYTES)

u32 g_mcpack[MCP_TILE_COUNT][MCP_TILE_PX];
int g_mcpack_loaded = 0;

u32 mcpack_px(int tile, int x, int y) {
    if (tile < 0 || tile >= MCP_TILE_COUNT) return 0xFF000000u;
    if (x < 0) x = 0; if (x >= MCP_TILE) x = MCP_TILE - 1;
    if (y < 0) y = 0; if (y >= MCP_TILE) y = MCP_TILE - 1;
    return g_mcpack[tile][y * MCP_TILE + x];
}

int mcpack_load(void) {
    u8 *data = 0;
    u32 size = 0;
    if (f32_read_path_lfn_w(MCPACK_PATH, &data, &size) != 0 || !data) {
        slog("[mcpack] MCPACK.BIN missing, keep procedural fallback");
        return -1;
    }
    if (size != MCPACK_EXPECT_BYTES) {
        desktop_fatal("V3D-E04 MCPACK.BIN SIZE MISMATCH");
        return -1;
    }
    /* 字节流即小端 u32（0xFFRRGGBB），按字节拷贝到静态缓冲，避免未对齐访问 */
    u8 *dst = (u8 *)g_mcpack;
    for (u32 i = 0; i < size; i++) dst[i] = data[i];
    g_mcpack_loaded = 1;
    slog("[mcpack] loaded 53 tiles (MC default textures)");
    return 0;
}

void mcpack_blit(du_context *ctx, int tile, int x, int y, int sz) {
    if (!ctx || tile < 0 || tile >= MCP_TILE_COUNT || sz <= 0) return;
    int s = sz / MCP_TILE;
    if (s < 1) s = 1;
    for (int j = 0; j < MCP_TILE; j++) {
        int py = y + j * s;
        if (py >= (int)ctx->height) break;
        for (int i = 0; i < MCP_TILE; i++) {
            int px = x + i * s;
            if (px >= (int)ctx->width) break;
            u32 c = g_mcpack[tile][j * MCP_TILE + i];
            du_fill_rect(ctx, px, py, s, s, c);
        }
    }
}

void mcpack_tile_fill(du_context *ctx, int tile, int x, int y, int w, int h, int scale) {
    if (!ctx || tile < 0 || tile >= MCP_TILE_COUNT || scale < 1) return;
    int cell = MCP_TILE * scale;
    for (int cy = y; cy < y + h; cy += cell) {
        int rh = (cy + cell <= y + h) ? cell : (y + h - cy);
        for (int cx = x; cx < x + w; cx += cell) {
            int rw = (cx + cell <= x + w) ? cell : (x + w - cx);
            for (int j = 0; j < rh; j++) {
                int ty = ((cy - y + j) / scale) & (MCP_TILE - 1);
                for (int i = 0; i < rw; i++) {
                    int tx = ((cx - x + i) / scale) & (MCP_TILE - 1);
                    du_pixel(ctx, cx + i, cy + j, g_mcpack[tile][ty * MCP_TILE + tx]);
                }
            }
        }
    }
}
