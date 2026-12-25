/* voxel3d.h — 3D 我的世界风格房间桌面（官方 MC 1.20.1 原版 HUD）
 *
 * 纯整数 16.16 定点软件体素光线投射，零浮点（编译带 -mno-sse/-msoft-float）。
 * 房间体素与 HUD 贴图均来自经 SHA-1 校验的官方 client.jar（mcpack.c）。
 * HUD 只画原版元素（快捷栏 182x22、选中框 24x24、准星 15x15）+ 唯一允许的一条顶部新增栏。
 * 2D Aqua 桌面完全独立（原版 Dock/顶栏不受影响）。
 *
 * 交互：
 *   FREE      默认自由光标；点 3D 场景空白 → CAPTURED；双击快捷栏槽 → 打开应用；
 *             右键快捷栏槽 → 原版按钮右键菜单（重命名 / 更换绑定 / 取消）
 *   CAPTURED  光标隐藏锁中心，移动转视角，左键点墙面展示框启动；Esc/Ctrl+Alt+F1 → FREE
 *   F3        3D → 2D（全屏重绘无残帧），2D 侧 F3 → 3D
 */
#ifndef DESHAB_VOXEL3D_H
#define DESHAB_VOXEL3D_H

#include "desktop.h"

/* 体素网格尺寸（房子内部 16x16x8，1 格 = 1 米，地板 y=0、天花板 y=7） */
#define VX_GX        16
#define VX_GZ        16
#define VX_GY        8
#define VX_FP        65536          /* 16.16 定点单位/格 */
#define VX_EYE_Y     (2 * VX_FP + VX_FP / 2)  /* 眼高 2.5 格 */

/* 内部渲染分辨率（低分辨率像素风，最近邻放大到 GOP framebuffer） */
#define VX_RW        256
#define VX_RH        144
#define VX_PROJ      240            /* 焦距（像素），约 90° 水平 FOV */

#define VX_BLK_COUNT 13
#define VX_TEX_SIZE  16

#define VX_MAX_FRAMES  32          /* 展示框上限 */
#define VX_MAX_HOTBAR  9           /* 物品栏槽位（1-9 数字键） */
#define VX_MAX_PINNED  8           /* 仅保留旧配置文件第二行兼容读取，不再绘制常驻区 */
#define VX_STEP_LIMIT  64          /* 单条射线最大体素步进 */

enum {
    VX_AIR = 0,
    VX_OAK_PLANK,      /* 1 */
    VX_COBBLE,         /* 2 */
    VX_GRASS,          /* 3 */
    VX_DIRT,           /* 4 */
    VX_OAK_LOG,        /* 5 */
    VX_STONE_BRICK,    /* 6 */
    VX_GLASS,          /* 7 */
    VX_BOOKSHELF,      /* 8 */
    VX_CRAFTING,       /* 9 */
    VX_WOOL_RED,       /* 10 */
    VX_WOOL_BLUE,      /* 11 */
    VX_SWITCH,         /* 12 墙角切换方块 */
};

#define VX_FACE_PX 0
#define VX_FACE_NX 1
#define VX_FACE_PY 2
#define VX_FACE_NY 3
#define VX_FACE_PZ 4
#define VX_FACE_NZ 5

#define VX_PTR_FREE      0
#define VX_PTR_CAPTURED  1

typedef struct {
    int bx, by, bz;
    int face;
    int app_id;
    int used;
} voxel_frame;

extern int g_voxel3d_mode;         /* 0=Aqua 2D 桌面；1=3D 房间桌面 */
extern int g_voxel3d_captured;     /* VX_PTR_FREE / VX_PTR_CAPTURED */
extern int g_voxel3d_popup;        /* 保留兼容：恒 0 */

void voxel3d_init(void);
void voxel3d_frame(void);
void voxel3d_render(void);
void voxel3d_enter(void);
void voxel3d_set_cursor(int x, int y);   /* 串口 !M 绝对定位 3D 光标 */

#endif /* DESHAB_VOXEL3D_H */
