/* mcpack.h — Minecraft Java 1.20.1 官方原版材质包运行时加载与绘制
 *
 * MCPACK.BIN 仅由 gen_mcpack.py 从官方 client.jar（SHA-1 固定校验）提取生成，
 * 不含任何程序化仿画 UI。每像素小端 u32 = 0xAARRGGBB（含 alpha，供整数混合）。
 * 文件布局：MCP_TILE_COUNT 张 16x16 tile，随后按 MCP_UI_SPR_* 顺序紧排原版 UI sprite。
 */
#ifndef DESHAB_MCPACK_H
#define DESHAB_MCPACK_H

#include "desktop.h"

#define MCP_TILE      16
#define MCP_TILE_PX   (MCP_TILE * MCP_TILE)          /* 256 */
#define MCP_TILE_BYTES (MCP_TILE_PX * 4)             /* 1024 */

/* tile 索引：顺序必须与 gen_mcpack.py 的 build 顺序严格一致 */
enum {
    MCP_EMPTY = 0,
    MCP_OAK_PLANK,        /* 1 */
    MCP_COBBLE,           /* 2 */
    MCP_GRASS_TOP,        /* 3 */
    MCP_GRASS_SIDE,       /* 4 */
    MCP_DIRT,             /* 5 */
    MCP_OAK_LOG_SIDE,     /* 6 */
    MCP_OAK_LOG_TOP,      /* 7 */
    MCP_STONE_BRICK,      /* 8 */
    MCP_GLASS,            /* 9 */
    MCP_BOOKSHELF,        /* 10 */
    MCP_CRAFTING_TOP,     /* 11 */
    MCP_RED_WOOL,         /* 12 */
    MCP_BLUE_WOOL,        /* 13 */
    MCP_UI_SLOT,          /* 14 旧索引保留（官方切片，3D hotbar 不使用） */
    MCP_UI_SLOT_SEL,      /* 15 同上 */
    MCP_UI_BUTTON,        /* 16 同上 */
    MCP_UI_BUTTON_HOVER,  /* 17 同上 */
    MCP_UI_PANEL,         /* 18 同上 */
    MCP_UI_HOTBAR,        /* 19 同上（禁止当底栏平铺） */
    MCP_UI_SWITCH,        /* 20 墙角切换方块（原版绿宝石块） */
    MCP_ITEM_0,           /* 21 .. 52，32 个官方原版物品贴图 */
    MCP_CRAFTING_SIDE,    /* 53 工作台侧面 */
    MCP_TILE_COUNT = 54
};

/* 追加的原版 UI sprite 描述与尺寸 */
enum {
    MCP_UI_SPR_HOTBAR = 0,       /* 182x22 */
    MCP_UI_SPR_HOTBAR_SEL,       /* 24x24  */
    MCP_UI_SPR_CROSSHAIR,        /* 15x15  */
    MCP_UI_SPR_BUTTON,           /* 200x20 正常按钮 */
    MCP_UI_SPR_BUTTON_HOVER,     /* 200x20 悬停按钮 */
    MCP_UI_SPR_COUNT
};

#define MCP_SPR_HOTBAR_W     182
#define MCP_SPR_HOTBAR_H     22
#define MCP_SPR_HOTBAR_SEL_W 24
#define MCP_SPR_HOTBAR_SEL_H 24
#define MCP_SPR_CROSS_W      15
#define MCP_SPR_CROSS_H      15
#define MCP_SPR_BUTTON_W     200
#define MCP_SPR_BUTTON_H     20

#define MCP_UI_SPR_TOTAL_PX \
    (MCP_SPR_HOTBAR_W * MCP_SPR_HOTBAR_H + \
     MCP_SPR_HOTBAR_SEL_W * MCP_SPR_HOTBAR_SEL_H + \
     MCP_SPR_CROSS_W * MCP_SPR_CROSS_H + \
     MCP_SPR_BUTTON_W * MCP_SPR_BUTTON_H * 2)
#define MCPACK_FILE_BYTES (MCP_TILE_COUNT * MCP_TILE_BYTES + MCP_UI_SPR_TOTAL_PX * 4)

extern u32 g_mcpack[MCP_TILE_COUNT][MCP_TILE_PX];
extern int g_mcpack_loaded;             /* 1=MCPACK.BIN 已加载（仅 3D 使用） */

int  mcpack_load(void);                 /* 读入并校验 MCPACK.BIN；失败返回 -1，不 panic */
u32  mcpack_px(int tile, int x, int y); /* 取 tile 像素（0xAARRGGBB） */

/* 整数倍最近邻绘制 16x16 tile（含 alpha），scale >= 1 */
void mcpack_blit_tile(du_context *ctx, int tile, int x, int y, int scale);
/* 整数倍最近邻绘制原版非方形 UI sprite（含 alpha），scale >= 1 */
void mcpack_blit_sprite(du_context *ctx, int spr, int x, int y, int scale);
/* 原版 200x20 按钮九宫格绘制（4px 边距，像素平铺不拉伸边角） */
void mcpack_blit_button(du_context *ctx, int hover, int x, int y, int w, int h);

#endif /* DESHAB_MCPACK_H */
