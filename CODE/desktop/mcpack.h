/* mcpack.h — Minecraft 默认材质包运行时加载（P2 统一 UI）
 *
 * MCPACK.BIN 由 gen_mcpack.py 生成：MCP_TILE_COUNT 张 16x16 tile，
 * 每像素 u32 = 0xFFRRGGBB（小端，与 GOP pixfmt=1 / aqua_draw.c 一致）。
 * 3D 体素场景与 2D 外壳共用这一份数据，彻底统一视觉且消除字节序分叉。
 */
#ifndef DESHAB_MCPACK_H
#define DESHAB_MCPACK_H

#include "desktop.h"

#define MCP_TILE      16
#define MCP_TILE_PX   (MCP_TILE * MCP_TILE)          /* 256 */
#define MCP_TILE_BYTES (MCP_TILE_PX * 4)             /* 1024 */

/* tile 索引：顺序必须与 gen_mcpack.py 的 build_tiles() 严格一致 */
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
    MCP_UI_SLOT,          /* 14 物品栏凹陷槽 */
    MCP_UI_SLOT_SEL,      /* 15 选中槽 */
    MCP_UI_BUTTON,        /* 16 石质按钮 */
    MCP_UI_BUTTON_HOVER,  /* 17 悬停按钮 */
    MCP_UI_PANEL,         /* 18 GUI 面板底 */
    MCP_UI_HOTBAR,        /* 19 快捷栏底 */
    MCP_UI_SWITCH,        /* 20 房间墙角 2D 切换按钮 */
    MCP_ITEM_0,           /* 21 .. 52，32 个应用物品图标 */
    MCP_TILE_COUNT = 53
};

extern u32 g_mcpack[MCP_TILE_COUNT][MCP_TILE_PX];
extern int g_mcpack_loaded;             /* 1=MCPACK.BIN 已成功装载，2D/3D 共用 */

int  mcpack_load(void);                 /* 读入 MCPACK.BIN；失败返回 -1，不 panic */
u32  mcpack_px(int tile, int x, int y); /* 取 tile 像素（0xFFRRGGBB） */

/* 最近邻放大绘制：把 16x16 tile 画到 (x,y) 起、边长 sz 的方形 */
void mcpack_blit(du_context *ctx, int tile, int x, int y, int sz);

/* 9-slice 平铺：把 tile 按整数倍 scale 平铺铺满 w×h（用于面板/按钮/底栏） */
void mcpack_tile_fill(du_context *ctx, int tile, int x, int y, int w, int h, int scale);

#endif /* DESHAB_MCPACK_H */
