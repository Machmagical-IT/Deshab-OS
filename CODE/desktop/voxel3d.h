/* voxel3d.h — 3D 我的世界风格房间桌面（P2 / MC 材质包统一版）
 *
 * 纯整数 16.16 定点软件体素光线投射，零浮点（编译带 -mno-sse/-msoft-float）。
 * 房间体素网格 + MC 默认材质包（mcpack.c）+ 合并底栏（物品栏+任务栏）+ 墙角切换口。
 * 展示框/底栏/手持配置持久化到 FAT32 根目录 VOXEL3D.CNF（8.3 名）。
 *
 * 交互状态机：
 *   FREE      （默认）：光标可见不转视角；可点底栏/墙角按钮/点击场景空白→CAPTURED
 *   CAPTURED  （点击桌面后）：光标隐藏锁中心，移动鼠标转视角；Esc/Ctrl+Alt+F1→FREE
 *   打开应用后自动释放鼠标（回 FREE）；3D 覆盖 2D，仅墙角按钮回 2D，2D 侧 F3/按钮回 3D
 *
 *   1-9          选手持应用（g_hotbar_sel / g_held_app）
 *   双击底栏槽    打开应用
 *   长按底栏槽    固定应用到任务栏常驻区
 *   手持点击空槽  放置到物品栏
 *   E / X        在准星指向的墙面放置 / 移除展示框（CAPTURED）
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

/* 方块数量（贴图来自 mcpack.h 的 MCP_* tile） */
#define VX_BLK_COUNT 13
#define VX_TEX_SIZE  16

#define VX_MAX_FRAMES  32          /* 展示框上限 */
#define VX_MAX_HOTBAR  9           /* 物品栏槽位（1-9 数字键） */
#define VX_MAX_PINNED  8           /* 任务栏常驻区（长按固定） */
#define VX_STEP_LIMIT  64          /* 单条射线最大体素步进 */

/* 方块类型 */
enum {
    VX_AIR = 0,
    VX_OAK_PLANK,      /* 1 橡木木板（墙/地板） */
    VX_COBBLE,         /* 2 圆石（地基/柱） */
    VX_GRASS,          /* 3 草方块（窗外地面） */
    VX_DIRT,           /* 4 泥土 */
    VX_OAK_LOG,        /* 5 橡木原木（角柱） */
    VX_STONE_BRICK,    /* 6 石砖（天花板/壁炉） */
    VX_GLASS,          /* 7 玻璃（窗） */
    VX_BOOKSHELF,      /* 8 书架（装饰） */
    VX_CRAFTING,       /* 9 工作台（装饰） */
    VX_WOOL_RED,       /* 10 红羊毛（地毯） */
    VX_WOOL_BLUE,      /* 11 蓝羊毛（地毯） */
    VX_SWITCH,         /* 12 墙角 2D/3D 切换按钮（B） */
};

/* 面朝向：0=+X 1=-X 2=+Y 3=-Y 4=+Z 5=-Z */
#define VX_FACE_PX 0
#define VX_FACE_NX 1
#define VX_FACE_PY 2
#define VX_FACE_NY 3
#define VX_FACE_PZ 4
#define VX_FACE_NZ 5

/* 指针状态（g_voxel3d_captured 的取值） */
#define VX_PTR_FREE      0
#define VX_PTR_CAPTURED  1

typedef struct {
    int bx, by, bz;    /* 展示框所在墙格 */
    int face;          /* 贴附的面 */
    int app_id;        /* 绑定的 g_apps 下标，-1=空 */
    int used;
} voxel_frame;

/* 全局状态 */
extern int g_voxel3d_mode;         /* 0=Aqua 2D 桌面；1=3D 房间桌面 */
extern int g_voxel3d_captured;     /* VX_PTR_FREE / VX_PTR_CAPTURED */
extern int g_voxel3d_popup;        /* 保留兼容：恒 0（沉浸模式无弹窗） */

/* 函数 */
void voxel3d_init(void);           /* 加载材质、建房、读配置、初始相机 */
void voxel3d_frame(void);          /* 一帧：排空键鼠 + 推进移动 + 渲染 + flip */
void voxel3d_render(void);         /* 渲染到 g_fb.fb（sprite buffer，不含 flip） */
void voxel3d_enter(void);          /* 从 Aqua 2D 桌面切回 3D 房间 */

#endif /* DESHAB_VOXEL3D_H */
