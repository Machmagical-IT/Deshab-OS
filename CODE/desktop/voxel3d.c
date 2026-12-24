/* voxel3d.c — 3D 我的世界风格房间桌面（P2 / MC 材质包统一版）
 *
 * 纯整数 16.16 定点软件 3D DDA 体素光线投射，零浮点（-mno-sse/-msoft-float）。
 * 方块/图标/UI 全部取自 mcpack.c 的 MC 官方默认材质包（0xFFRRGGBB，与 2D/GOP 统一）。
 * 3D 覆盖 2D，仅墙角 VX_SWITCH 方块可切回 2D；2D 侧 F3 回 3D。
 *
 * 交互状态机（g_voxel3d_captured）：
 *   FREE      （默认）：光标可见并 clamp 在 3D 画面内，移动不转视角；
 *                      双击底栏槽=打开应用，长按=固定到常驻区，单击=拾取/放置，
 *                      点击墙角开关=切 2D，点击 3D 空白=吸附转视角
 *   CAPTURED  （点击桌面后）：光标隐藏锁中心，移动转视角，Esc/Ctrl+Alt+F1→FREE
 *   打开应用后自动释放鼠标（FREE）
 *
 * 错误码（登记于 docs/STATUS.md）：
 *   V3D-E01 网格/材质尺寸不变量破坏
 *   V3D-E02 展示框表溢出
 *   V3D-E03 展示框配置文件畸形/超容
 *   V3D-E04 MCPACK.BIN 尺寸不符/损坏（mcpack.c）
 */
#include "voxel3d.h"
#include "voxel3d_trig.h"
#include "mcpack.h"
#include "zhfont.h"
#include "../DKM/dkm_shared.h"   /* struct dkm_kernel_api 完整定义（sched->sleep_ms） */

/* ============================================================
 *  全局状态 / 静态缓冲
 * ============================================================ */
int g_voxel3d_mode = 0;
int g_voxel3d_cfg = 0;
int g_voxel3d_captured = VX_PTR_FREE;   /* 默认 FREE：移动鼠标不转视角 */
int g_voxel3d_popup = 0;                /* 恒 0：沉浸模式无开机弹窗 */

/* 房间体素网格 [x][y][z]：0=空气，其余见 VX_* 方块枚举 */
static u8 g_grid[VX_GX][VX_GY][VX_GZ];
/* 方块各面贴图索引 [block][6]：+X -X +Y -Y +Z -Z，值为 MCP_* tile */
static u8 g_face_tex[VX_BLK_COUNT][6];
/* 内部低分辨率帧缓冲 */
static u32 g_vx_buf[VX_RW * VX_RH];
/* 展示框表 */
static voxel_frame g_frames[VX_MAX_FRAMES];
static int g_frame_count = 0;
/* 材质包是否成功加载（失败时回退程序化贴图） */
static int g_mcp_ok = 0;
/* 程序化回退贴图（仅 MCPACK.BIN 缺失时使用），0xFFRRGGBB */
static u32 g_fb_tex[14][VX_TEX_SIZE * VX_TEX_SIZE];

/* 相机（16.16 定点） */
static int cam_x, cam_y, cam_z;
static int cam_yaw = 0;       /* 0..1023，对应 g_vx_sin 表 */
static int cam_pitch = 0;     /* 屏幕行偏移，-64..64 */
static const int g_pitch_v_unit = 512;  /* 每 1 行 pitch 对应的 v 增量 */

/* 合并底栏（物品栏 9 格 + 长按固定常驻区）：值为 g_apps 下标，-1=空 */
static int g_hotbar[VX_MAX_HOTBAR];
static int g_pinned[VX_MAX_PINNED];
static int g_hotbar_sel = 0;    /* 当前选中槽（1-9） */
static int g_held_app = -1;     /* 手上拿着的应用（-1=空手） */

/* 光标（全分辨率 GOP 坐标，FREE 态 clamp 在 [0,fw)×[0,fh)） */
static int vx_mouse_x = 0, vx_mouse_y = 0;
static int vx_cursor_init = 0;

/* 准星命中目标（CAPTURED 态射线拾取结果） */
static int g_target_frame = -1;   /* → g_frames 下标 */
static int g_target_app = -1;     /* → g_apps 下标 */
static int g_target_switch = 0;   /* 准星指向墙角开关 */

/* 手势判定 */
#define VX_GEST_LONG_MS   600     /* 长按固定阈值 */
#define VX_GEST_DBL_MS    350     /* 双击阈值 */
#define VX_GEST_MOVE_PX   8       /* 长按允许的最大位移 */
static int g_press_active = 0;    /* 左键是否处于按下待判定 */
static int g_press_slot = -1;     /* 按下的底栏物品槽 */
static int g_press_pin = -1;      /* 按下的常驻区槽 */
static int g_press_mx = 0, g_press_my = 0;
static u64 g_press_tsc = 0;
static int g_last_slot = -1;
static u64 g_last_slot_tsc = 0;

/* 移动键按住位 */
#define MK_FWD  1
#define MK_BACK 2
#define MK_LEFT 4
#define MK_RIGHT 8
#define MK_TL   16
#define MK_TR   32
static int g_move_keys = 0;
static int g_key_e0 = 0;
static int g_ctrl_down = 0, g_alt_down = 0;

/* 丝滑度：基于 TSC 的 dt 归一化 + 一阶低通起停平滑 + 亚像素转向累加 */
#define VX_SPEED_FP   471859      /* 最大移动速度 7.2 格/秒（16.16 定点/秒） */
static u64 g_last_move_tsc = 0;
static int g_vel_fwd = 0, g_vel_str = 0;   /* 当前平滑速度（16.16 格/秒） */
static int g_turn_acc = 0;                 /* 亚像素转向累加（1/32 表单位） */

/* ============================================================
 *  小工具（纯整数，统一 0xFFRRGGBB）
 * ============================================================ */
static u32 vx_hash(int x, int y, int seed) {
    u32 h = (u32)(x * 374761393 + y * 668265263 + seed * 1442695041);
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

static u32 vx_rgb(int r, int g, int b) {
    if (r < 0) r = 0; if (r > 255) r = 255;
    if (g < 0) g = 0; if (g > 255) g = 255;
    if (b < 0) b = 0; if (b > 255) b = 255;
    return 0xFF000000u | ((u32)r << 16) | ((u32)g << 8) | (u32)b;
}

static u32 vx_shade(u32 c, int sh) {
    int r = (int)((c >> 16) & 0xFFu), g = (int)((c >> 8) & 0xFFu), b = (int)(c & 0xFFu);
    if (sh < 0) sh = 0; if (sh > 256) sh = 256;
    return vx_rgb((r * sh) >> 8, (g * sh) >> 8, (b * sh) >> 8);
}

static int vx_in_grid(int x, int y, int z) {
    return x >= 0 && x < VX_GX && y >= 0 && y < VX_GY && z >= 0 && z < VX_GZ;
}

static u8 vx_block(int x, int y, int z) {
    if (!vx_in_grid(x, y, z)) return VX_COBBLE;  /* 越界视为实体，防止射线逸出 */
    return g_grid[x][y][z];
}

/* 取方块某面贴图：优先 mcpack，缺失时回退程序化（索引 1..13，0=灰） */
static u32 vx_tex_px(int ti, int tu, int tv) {
    if (g_mcp_ok && ti >= 0 && ti < MCP_TILE_COUNT)
        return mcpack_px(ti, tu, tv);
    int k = ti > 0 && ti < 14 ? ti : 0;
    return g_fb_tex[k][(tv & 15) * VX_TEX_SIZE + (tu & 15)];
}

/* 应用物品图标像素：mcpack 的 MCP_ITEM_0..31 */
static u32 vx_app_icon_px(int app_id, int tu, int tv) {
    if (g_mcp_ok) {
        int tile = MCP_ITEM_0 + (app_id & 31);
        return mcpack_px(tile, tu, tv);
    }
    return vx_tex_px(1 + (app_id % 12), tu, tv);
}

/* ============================================================
 *  方块面贴图映射 + 程序化回退贴图
 * ============================================================ */
static void vx_build_textures(void) {
    for (int b = 0; b < VX_BLK_COUNT; b++)
        for (int f = 0; f < 6; f++) g_face_tex[b][f] = MCP_OAK_PLANK;
    for (int f = 0; f < 6; f++) {
        g_face_tex[VX_OAK_PLANK][f]   = MCP_OAK_PLANK;
        g_face_tex[VX_COBBLE][f]      = MCP_COBBLE;
        g_face_tex[VX_GRASS][f]       = (f == 2) ? MCP_GRASS_TOP : (f == 3) ? MCP_DIRT : MCP_GRASS_SIDE;
        g_face_tex[VX_DIRT][f]        = MCP_DIRT;
        g_face_tex[VX_OAK_LOG][f]     = (f == 2 || f == 3) ? MCP_OAK_LOG_TOP : MCP_OAK_LOG_SIDE;
        g_face_tex[VX_STONE_BRICK][f] = MCP_STONE_BRICK;
        g_face_tex[VX_GLASS][f]       = MCP_GLASS;
        g_face_tex[VX_BOOKSHELF][f]   = MCP_BOOKSHELF;
        g_face_tex[VX_CRAFTING][f]    = (f == 2) ? MCP_CRAFTING_TOP : (f == 3) ? MCP_OAK_PLANK : MCP_OAK_LOG_SIDE;
        g_face_tex[VX_WOOL_RED][f]    = MCP_RED_WOOL;
        g_face_tex[VX_WOOL_BLUE][f]   = MCP_BLUE_WOOL;
        g_face_tex[VX_SWITCH][f]      = MCP_UI_SWITCH;
    }

    /* 回退贴图（MCPACK.BIN 缺失时保证画面仍有可辨识方块） */
    for (int t = 1; t < 14; t++) {
        for (int y = 0; y < VX_TEX_SIZE; y++) {
            for (int x = 0; x < VX_TEX_SIZE; x++) {
                int d = (int)(vx_hash(x, y, t * 7919) & 15u) - 8;
                u32 c = vx_rgb(128, 128, 128);
                switch (t) {
                case 1:  c = ((y % 4 == 0) ? -38 : d / 2) + vx_rgb(160, 124, 78); break;
                case 2:  c = vx_rgb(122 + d / 3, 122 + d / 3, 126 + d / 3); break;
                case 3:  c = vx_rgb(88 + d, 152 + d, 62 + d / 2); break;
                case 4:  c = (y < 5) ? vx_rgb(88 + d, 150 + d, 62 + d / 2)
                                     : vx_rgb(134 + d, 96 + d / 2, 66 + d / 2); break;
                case 5:  c = vx_rgb(134 + d, 96 + d / 2, 66 + d / 2); break;
                case 6:  c = vx_rgb(104 + d / 3, 78 + d / 3, 50 + d / 3); break;
                case 7:  c = vx_rgb(168 + d / 3, 134 + d / 3, 88 + d / 3); break;
                case 8:  c = vx_rgb(126 + d / 3, 126 + d / 3, 130 + d / 3); break;
                case 9:  c = vx_rgb(150, 200, 220); break;
                case 10: c = vx_rgb(150 + d / 3, 114 + d / 3, 70 + d / 3); break;
                case 11: c = vx_rgb(168 + d / 3, 126 + d / 3, 80 + d / 3); break;
                case 12: c = vx_rgb(178 + d / 2, 46 + d / 3, 46 + d / 3); break;
                case 13: c = vx_rgb(52 + d / 3, 82 + d / 3, 172 + d / 2); break;
                default: break;
                }
                g_fb_tex[t][y * VX_TEX_SIZE + x] = c;
            }
        }
    }
}

/* ============================================================
 *  建造「我的世界房子内部」：橡木墙、圆石地基、原木角柱、窗、书架、地毯、墙角开关
 * ============================================================ */
static void vx_build_house(void) {
    for (int x = 0; x < VX_GX; x++)
        for (int y = 0; y < VX_GY; y++)
            for (int z = 0; z < VX_GZ; z++) g_grid[x][y][z] = VX_AIR;

    /* 地板：y=0 圆石基座，y=1 橡木地板；天花板 y=7 石砖 */
    for (int x = 0; x < VX_GX; x++) {
        for (int z = 0; z < VX_GZ; z++) {
            g_grid[x][0][z] = VX_COBBLE;
            g_grid[x][1][z] = VX_OAK_PLANK;
            g_grid[x][7][z] = VX_STONE_BRICK;
        }
    }
    /* 红/蓝地毯条 */
    for (int x = 3; x <= 12; x++) {
        g_grid[x][1][5] = VX_WOOL_RED;
        g_grid[x][1][10] = VX_WOOL_BLUE;
    }

    /* 四面墙：y=2 圆石基座 + y=3..6 橡木板；四角原木柱 */
    for (int y = 2; y <= 6; y++) {
        for (int x = 0; x < VX_GX; x++) {
            g_grid[x][y][0] = (y == 2) ? VX_COBBLE : VX_OAK_PLANK;
            g_grid[x][y][VX_GZ - 1] = (y == 2) ? VX_COBBLE : VX_OAK_PLANK;
        }
        for (int z = 0; z < VX_GZ; z++) {
            g_grid[0][y][z] = (y == 2) ? VX_COBBLE : VX_OAK_PLANK;
            g_grid[VX_GX - 1][y][z] = (y == 2) ? VX_COBBLE : VX_OAK_PLANK;
        }
    }
    int corners[4][2] = { {0,0},{0,VX_GZ-1},{VX_GX-1,0},{VX_GX-1,VX_GZ-1} };
    for (int c = 0; c < 4; c++)
        for (int y = 2; y <= 6; y++)
            g_grid[corners[c][0]][y][corners[c][1]] = VX_OAK_LOG;

    /* 侧墙开窗（玻璃，透出淡青） */
    for (int y = 4; y <= 5; y++) {
        for (int z = 5; z <= 10; z++) g_grid[0][y][z] = VX_GLASS;
        for (int z = 5; z <= 10; z++) g_grid[VX_GX - 1][y][z] = VX_GLASS;
    }
    /* 后墙 z=VX_GZ-1 中间开一扇玻璃窗 */
    for (int y = 4; y <= 5; y++)
        for (int x = 6; x <= 9; x++) g_grid[x][y][VX_GZ - 1] = VX_GLASS;

    /* 屋内装饰：书架贴墙、工作台靠角 */
    for (int y = 3; y <= 5; y++) {
        g_grid[1][y][3] = VX_BOOKSHELF;
        g_grid[1][y][4] = VX_BOOKSHELF;
        g_grid[14][y][11] = VX_BOOKSHELF;
        g_grid[14][y][12] = VX_BOOKSHELF;
    }
    g_grid[3][2][3] = VX_OAK_LOG;
    g_grid[3][3][3] = VX_OAK_LOG;
    g_grid[3][4][3] = VX_OAK_LOG;
    g_grid[3][5][3] = VX_OAK_LOG;
    g_grid[3][6][3] = VX_OAK_LOG;
    g_grid[12][2][12] = VX_CRAFTING;

    /* 墙角切换按钮（B）：出生点正对 z=0 墙右端，单一可点击的 2D 切换口 */
    g_grid[13][3][0] = VX_SWITCH;
    g_grid[13][4][0] = VX_SWITCH;
}

/* ============================================================
 *  配置持久化：VOXEL3D.CNF（展示框）、VOXEL3DB.CNF（合并底栏）
 * ============================================================ */
static void vx_load_frames(void) {
    u8 *data = 0;
    u32 size = 0;
    if (f32_read_path_lfn_w("VOXEL3D.CNF", &data, &size) != 0 || !data || size == 0)
        return;
    g_frame_count = 0;
    u32 pos = 0;
    while (pos < size && g_frame_count < VX_MAX_FRAMES) {
        int v[5], n = 0;
        while (pos < size && n < 5) {
            while (pos < size && (data[pos] == ' ' || data[pos] == '\t' ||
                                  data[pos] == '\r' || data[pos] == '\n')) pos++;
            if (pos >= size || data[pos] == '\n' || data[pos] == '\r') break;
            int x = 0, ok = 0;
            while (pos < size && data[pos] >= '0' && data[pos] <= '9') {
                x = x * 10 + (int)(data[pos] - '0'); pos++; ok = 1;
            }
            if (!ok) { pos++; continue; }
            v[n++] = x;
        }
        while (pos < size && data[pos] != '\n' && data[pos] != '\r') pos++;
        while (pos < size && (data[pos] == '\n' || data[pos] == '\r')) pos++;
        if (n != 5 || v[0] >= VX_GX || v[1] >= VX_GY || v[2] >= VX_GZ ||
            v[3] < 0 || v[3] > 5 || v[4] < 0 || v[4] >= g_app_count) {
            desktop_fatal("V3D-E03 VOXEL3D.CNF MALFORMED");
            return;
        }
        voxel_frame *f = &g_frames[g_frame_count++];
        f->bx = v[0]; f->by = v[1]; f->bz = v[2];
        f->face = v[3]; f->app_id = v[4]; f->used = 1;
    }
}

static void vx_save_frames(void) {
    char buf[1024];
    int p = 0;
    for (int i = 0; i < g_frame_count && p < 960; i++) {
        voxel_frame *f = &g_frames[i];
        if (!f->used) continue;
        int v[5] = { f->bx, f->by, f->bz, f->face, f->app_id };
        for (int k = 0; k < 5; k++) p += u32dec((u32)v[k], buf + p);
        if (p < 1000) { buf[p++] = '\n'; buf[p] = 0; }
    }
    if (p > 0) (void)f32_write_root_file_w("VOXEL3D.CNF", (const u8 *)buf, (u32)p);
}

static void vx_load_bar(void) {
    u8 *data = 0;
    u32 size = 0;
    if (f32_read_path_lfn_w("VOXEL3DB.CNF", &data, &size) != 0 || !data || size == 0)
        return;
    /* 格式：第一行 9 个 hotbar id，第二行 8 个 pinned id（-1 用 255 表示） */
    int *rows[2] = { g_hotbar, g_pinned };
    int lens[2] = { VX_MAX_HOTBAR, VX_MAX_PINNED };
    u32 pos = 0;
    for (int r = 0; r < 2; r++) {
        for (int i = 0; i < lens[r]; i++) {
            while (pos < size && (data[pos] < '0' || data[pos] > '9')) {
                if (data[pos] == '\n') { pos++; break; }
                pos++;
            }
            if (pos >= size || data[pos] == '\n') { rows[r][i] = -1; continue; }
            int x = 0;
            while (pos < size && data[pos] >= '0' && data[pos] <= '9') {
                x = x * 10 + (int)(data[pos] - '0'); pos++;
            }
            rows[r][i] = (x == 255 || x >= g_app_count) ? -1 : x;
        }
    }
}

static void vx_save_bar(void) {
    char buf[256];
    int p = 0;
    for (int i = 0; i < VX_MAX_HOTBAR; i++)
        p += u32dec((u32)(g_hotbar[i] < 0 ? 255 : g_hotbar[i]), buf + p);
    if (p < 250) buf[p++] = '\n';
    for (int i = 0; i < VX_MAX_PINNED; i++)
        p += u32dec((u32)(g_pinned[i] < 0 ? 255 : g_pinned[i]), buf + p);
    if (p < 250) buf[p++] = '\n';
    if (p > 0) (void)f32_write_root_file_w("VOXEL3DB.CNF", (const u8 *)buf, (u32)p);
}

static int vx_frame_at(int bx, int by, int bz, int face) {
    for (int i = 0; i < g_frame_count; i++) {
        voxel_frame *f = &g_frames[i];
        if (f->used && f->bx == bx && f->by == by && f->bz == bz && f->face == face)
            return i;
    }
    return -1;
}

/* 默认展示框：面向出生点的 z=0 内墙（面 +Z = VX_FACE_PZ） */
static void vx_seed_default_frames(void) {
    if (g_frame_count > 0) return;
    int xs[4] = { 4, 6, 8, 10 };
    for (int i = 0; i < 4; i++) {
        int app = (g_hotbar[i] >= 0) ? g_hotbar[i] : i;
        if (app >= g_app_count) app = i % (g_app_count > 0 ? g_app_count : 1);
        voxel_frame *f = &g_frames[g_frame_count++];
        f->bx = xs[i]; f->by = 4; f->bz = 0;
        f->face = VX_FACE_PZ; f->app_id = app; f->used = 1;
    }
}

/* ============================================================
 *  3D DDA 射线投射（纯整数 i64，返回命中体素/面/UV/距离）
 * ============================================================ */
typedef struct {
    int hit;                 /* 1=命中实体 */
    int bx, by, bz;          /* 命中体素坐标 */
    int face;                /* 命中面 VX_FACE_* */
    int tu, tv;              /* 纹理坐标 0..15 */
    int dist_cells;          /* 近似距离（格） */
} vx_hit;

#define VX_TSCALE 65536      /* 射线参数 t 的定点比例 */

static vx_hit vx_cast(int sx, int sy, int for_crosshair) {
    vx_hit r;
    r.hit = 0; r.bx = r.by = r.bz = 0; r.face = 0;
    r.tu = r.tv = 0; r.dist_cells = VX_STEP_LIMIT;

    int cy = cam_yaw & 1023;
    i64 fx = (i64)g_vx_sin[(cy + 256) & 1023] * 64;   /* cos * FP */
    i64 fz = (i64)g_vx_sin[cy] * 64;                  /* sin * FP */
    i64 rx = -fz, rz = fx;

    const i64 tanH = 43253;
    const i64 tanV = 43253 * VX_RH / VX_RW;
    i64 u, v;
    if (for_crosshair) {
        u = 0;
        v = (i64)cam_pitch * g_pitch_v_unit;
    } else {
        u = ((i64)(2 * sx - VX_RW + 1) * tanH) / VX_RW;
        v = ((i64)(VX_RH - 2 * sy - 1) * tanV) / VX_RH + (i64)cam_pitch * g_pitch_v_unit;
    }

    i64 Dx = fx + ((rx * u) >> 16);
    i64 Dy = v;
    i64 Dz = fz + ((rz * u) >> 16);
    if (Dx == 0 && Dy == 0 && Dz == 0) return r;

    int ix = cam_x >> 16, iy = cam_y >> 16, iz = cam_z >> 16;
    int sxstep = Dx > 0 ? 1 : -1;
    int systep = Dy > 0 ? 1 : -1;
    int szstep = Dz > 0 ? 1 : -1;

    i64 tMaxX = Dx ? (((i64)(sxstep > 0 ? (ix + 1) * VX_FP : ix * VX_FP) - cam_x) * VX_TSCALE) / Dx : (1LL << 60);
    i64 tMaxY = Dy ? (((i64)(systep > 0 ? (iy + 1) * VX_FP : iy * VX_FP) - cam_y) * VX_TSCALE) / Dy : (1LL << 60);
    i64 tMaxZ = Dz ? (((i64)(szstep > 0 ? (iz + 1) * VX_FP : iz * VX_FP) - cam_z) * VX_TSCALE) / Dz : (1LL << 60);
    i64 tDeltaX = Dx ? ((i64)sxstep * VX_FP * VX_TSCALE) / Dx : (1LL << 60);
    i64 tDeltaY = Dy ? ((i64)systep * VX_FP * VX_TSCALE) / Dy : (1LL << 60);
    i64 tDeltaZ = Dz ? ((i64)szstep * VX_FP * VX_TSCALE) / Dz : (1LL << 60);
    if (tMaxX < 0) tMaxX = 0;
    if (tMaxY < 0) tMaxY = 0;
    if (tMaxZ < 0) tMaxZ = 0;

    int face = VX_FACE_PX;
    for (int step = 0; step < VX_STEP_LIMIT; step++) {
        i64 t;
        if (tMaxX <= tMaxY && tMaxX <= tMaxZ) {
            t = tMaxX; tMaxX += tDeltaX; ix += sxstep;
            face = sxstep > 0 ? VX_FACE_NX : VX_FACE_PX;
        } else if (tMaxY <= tMaxX && tMaxY <= tMaxZ) {
            t = tMaxY; tMaxY += tDeltaY; iy += systep;
            face = systep > 0 ? VX_FACE_NY : VX_FACE_PY;
        } else {
            t = tMaxZ; tMaxZ += tDeltaZ; iz += szstep;
            face = szstep > 0 ? VX_FACE_NZ : VX_FACE_PZ;
        }
        if (!vx_in_grid(ix, iy, iz)) break;
        int blk = g_grid[ix][iy][iz];
        if (blk != VX_AIR) {
            i64 hx = cam_x + (Dx * t) / VX_TSCALE;
            i64 hy = cam_y + (Dy * t) / VX_TSCALE;
            i64 hz = cam_z + (Dz * t) / VX_TSCALE;
            int tu = 0, tv = 0;
            if (face == VX_FACE_PX || face == VX_FACE_NX) {
                tu = (int)((hz & 0xFFFF) >> 12);
                tv = (int)((hy & 0xFFFF) >> 12);
                if (face == VX_FACE_PX) tu = 15 - tu;
            } else if (face == VX_FACE_PY || face == VX_FACE_NY) {
                tu = (int)((hx & 0xFFFF) >> 12);
                tv = (int)((hz & 0xFFFF) >> 12);
            } else {
                tu = (int)((hx & 0xFFFF) >> 12);
                tv = (int)((hy & 0xFFFF) >> 12);
                if (face == VX_FACE_PZ) tu = 15 - tu;
            }
            r.hit = 1; r.bx = ix; r.by = iy; r.bz = iz; r.face = face;
            r.tu = tu & 15; r.tv = tv & 15;
            r.dist_cells = (int)(t >> 16);
            if (r.dist_cells < 0) r.dist_cells = 0;
            return r;
        }
    }
    return r;
}

/* 采样命中点颜色：展示框用应用物品图标，否则用方块面材质 */
static u32 vx_sample(const vx_hit *h, int *is_frame) {
    *is_frame = 0;
    if (h->face < 0 || h->face > 5) desktop_fatal("V3D-E01 INVALID FACE");
    int blk = vx_block(h->bx, h->by, h->bz);
    if (blk < 0 || blk >= VX_BLK_COUNT) desktop_fatal("V3D-E01 INVALID BLOCK");

    int sh = 256 - h->dist_cells * 10;
    if (h->face == VX_FACE_PY) sh += 24;
    else if (h->face == VX_FACE_NY) sh -= 70;
    else if (h->face == VX_FACE_PX || h->face == VX_FACE_NZ) sh -= 24;
    if (sh < 72) sh = 72;
    if (sh > 256) sh = 256;

    int fi = vx_frame_at(h->bx, h->by, h->bz, h->face);
    if (fi >= 0) {
        int app = g_frames[fi].app_id;
        if (app >= 0) {
            u32 c = (fi == g_target_frame) ? vx_shade(vx_app_icon_px(app, h->tu, h->tv), 320)
                                           : vx_app_icon_px(app, h->tu, h->tv);
            *is_frame = 1;
            return vx_shade(c, sh);
        }
    }
    if (blk == VX_SWITCH) sh = 256;   /* 墙角开关保持高亮醒目 */
    int ti = g_face_tex[blk][h->face];
    return vx_shade(vx_tex_px(ti, h->tu, h->tv), sh);
}

/* ============================================================
 *  布局常量：合并底栏（全分辨率 GOP 坐标）
 * ============================================================ */
#define VX_BAR_H      60       /* 底栏高度 */
#define VX_SLOT       44       /* 物品栏槽边长 */
#define VX_GAP        6        /* 槽间距 */
#define VX_PIN_SZ     36       /* 常驻区槽边长 */
#define VX_PIN_GAP    6

static int vx_bar_y(void) { return (int)g_fb_h - VX_BAR_H; }
static int vx_pin_x0(void) { return 12; }

/* 物品栏 9 格起始 X（居中偏右，常驻区在左） */
static int vx_hot_x0(void) {
    int total = VX_MAX_HOTBAR * (VX_SLOT + VX_GAP) - VX_GAP;
    return (int)g_fb_w - total - 16;
}
static int vx_hot_y0(void) { return vx_bar_y() + (VX_BAR_H - VX_SLOT) / 2; }
static int vx_pin_y0(void) { return vx_bar_y() + (VX_BAR_H - VX_PIN_SZ) / 2; }

static int vx_slot_hit(int mx, int my) {
    int hy = vx_hot_y0();
    if (my < hy || my >= hy + VX_SLOT) return -1;
    int hx = vx_hot_x0();
    for (int i = 0; i < VX_MAX_HOTBAR; i++) {
        int x = hx + i * (VX_SLOT + VX_GAP);
        if (mx >= x && mx < x + VX_SLOT) return i;
    }
    return -1;
}

static int vx_pin_hit(int mx, int my) {
    int py = vx_pin_y0();
    if (my < py || my >= py + VX_PIN_SZ) return -1;
    int px = vx_pin_x0();
    for (int i = 0; i < VX_MAX_PINNED; i++) {
        int x = px + i * (VX_PIN_SZ + VX_PIN_GAP);
        if (mx >= x && mx < x + VX_PIN_SZ) return i;
    }
    return -1;
}

/* ============================================================
 *  渲染：3D 场景 + MC 材质底栏 + 光标 + 墙角开关提示
 * ============================================================ */
static void vx_draw_rect(du_context *ctx, int x, int y, int w, int h, u32 c) {
    du_fill_rect(ctx, x, y, w, h, c);
}

static void vx_render_3d(void) {
    for (int sy = 0; sy < VX_RH; sy++) {
        for (int sx = 0; sx < VX_RW; sx++) {
            vx_hit h = vx_cast(sx, sy, 0);
            u32 c;
            if (h.hit) {
                int isf = 0;
                c = vx_sample(&h, &isf);
            } else {
                c = 0xFF18202Cu;   /* 未命中兜底（封闭房间不会触发） */
            }
            g_vx_buf[sy * VX_RW + sx] = c;
        }
    }
    /* 最近邻放大到 GOP framebuffer */
    int fw = (int)g_fb_w, fh = (int)g_fb_h;
    if (fw < VX_RW || fh < VX_RH) desktop_fatal("V3D-E01 FB TOO SMALL");
    int scaleX = fw / VX_RW, scaleY = fh / VX_RH;
    int ox = (fw - scaleX * VX_RW) / 2;
    int oy = (fh - scaleY * VX_RH) / 2;
    u8 *base = (u8 *)g_fb.fb;
    for (int y = 0; y < VX_RH; y++) {
        u32 *row = (u32 *)(base + (u64)(oy + y * scaleY) * g_fb.pitch);
        for (int x = 0; x < VX_RW; x++) {
            u32 c = g_vx_buf[y * VX_RW + x];
            int px = ox + x * scaleX;
            for (int k = 0; k < scaleX; k++) row[px + k] = c;
        }
        for (int r = 1; r < scaleY; r++) {
            u32 *dst = (u32 *)(base + (u64)(oy + y * scaleY + r) * g_fb.pitch);
            for (int p = 0; p < scaleX * VX_RW; p++) dst[ox + p] = row[ox + p];
        }
    }
}

/* 画放大版 16x16 应用图标到全分辨率 fb（mcpack / 回退） */
static void vx_blit_icon(du_context *ctx, int app_id, int x, int y, int sz) {
    if (app_id < 0) return;
    int s = sz / 16;
    if (s < 1) s = 1;
    for (int j = 0; j < 16; j++) {
        for (int i = 0; i < 16; i++) {
            u32 c = vx_app_icon_px(app_id, i, j);
            du_fill_rect(ctx, x + i * s, y + j * s, s, s, c);
        }
    }
}

/* 画 MC 风格像素光标（白芯黑描边箭头） */
static void vx_draw_cursor(int mx, int my) {
    static const char arrow[12][8] = {
        "X......",
        "XX.....",
        "XBX....",
        "XBBX...",
        "XBBBX..",
        "XBBBBX.",
        "XBBBBBX",
        "XBBBBXX",
        "XBBXBX.",
        "XX..BX.",
        "X....BX",
        ".....XX"
    };
    for (int r = 0; r < 12; r++) {
        for (int c = 0; c < 7; c++) {
            char ch = arrow[r][c];
            if (ch == '.') continue;
            u32 col = (ch == 'X') ? 0xFF101018u : 0xFFFFFFFFu;
            du_fill_rect(&g_fb, mx + c, my + r, 1, 1, col);
        }
    }
}

static void vx_render_hud(void) {
    int fw = (int)g_fb_w, fh = (int)g_fb_h;
    int cx = fw / 2, cy = fh / 2;
    int bar_y = vx_bar_y();

    /* 合并底栏：MC 快捷栏底纹平铺 + 上沿一圈高光凹槽 */
    if (g_mcp_ok) mcpack_tile_fill(&g_fb, MCP_UI_HOTBAR, 0, bar_y, fw, VX_BAR_H, 2);
    else vx_draw_rect(&g_fb, 0, bar_y, fw, VX_BAR_H, 0xFF2A2E38u);
    vx_draw_rect(&g_fb, 0, bar_y, fw, 3, 0xFF101218u);
    vx_draw_rect(&g_fb, 0, bar_y + 3, fw, 2, 0xFF6A6E78u);

    /* 常驻区（长按固定）：最多 VX_MAX_PINNED 个 */
    int px0 = vx_pin_x0(), py0 = vx_pin_y0();
    for (int i = 0; i < VX_MAX_PINNED; i++) {
        int x = px0 + i * (VX_PIN_SZ + VX_PIN_GAP);
        u32 border = (g_pinned[i] >= 0) ? 0xFFB8944Cu : 0xFF40444Eu;
        vx_draw_rect(&g_fb, x - 2, py0 - 2, VX_PIN_SZ + 4, VX_PIN_SZ + 4, border);
        vx_draw_rect(&g_fb, x, py0, VX_PIN_SZ, VX_PIN_SZ, 0xFF1E222Cu);
        if (g_pinned[i] >= 0 && g_pinned[i] < g_app_count)
            vx_blit_icon(&g_fb, g_pinned[i], x + 2, py0 + 2, VX_PIN_SZ - 4);
    }
    /* 常驻区与物品栏分隔线 */
    int sep = vx_hot_x0() - 14;
    vx_draw_rect(&g_fb, sep, bar_y + 8, 2, VX_BAR_H - 16, 0xFF101218u);
    vx_draw_rect(&g_fb, sep + 2, bar_y + 8, 1, VX_BAR_H - 16, 0xFF6A6E78u);

    /* 物品栏 9 格（1-9 数字键） */
    int hx = vx_hot_x0(), hy = vx_hot_y0();
    for (int i = 0; i < VX_MAX_HOTBAR; i++) {
        int x = hx + i * (VX_SLOT + VX_GAP);
        /* MC 选中框：白色高亮 4px */
        u32 border = (i == g_hotbar_sel) ? 0xFFFFFFFFu : 0xFF3C404Au;
        int bw = (i == g_hotbar_sel) ? 4 : 2;
        vx_draw_rect(&g_fb, x - bw, hy - bw, VX_SLOT + bw * 2, VX_SLOT + bw * 2, border);
        if (g_mcp_ok) {
            int tile = (i == g_hotbar_sel) ? MCP_UI_SLOT_SEL : MCP_UI_SLOT;
            mcpack_blit(&g_fb, tile, x, hy, VX_SLOT);
        } else {
            vx_draw_rect(&g_fb, x, hy, VX_SLOT, VX_SLOT, 0xFF2A3040u);
        }
        if (g_hotbar[i] >= 0 && g_hotbar[i] < g_app_count)
            vx_blit_icon(&g_fb, g_hotbar[i], x + 4, hy + 4, VX_SLOT - 8);
        char num[2] = { (char)('1' + i), 0 };
        du_draw_string(&g_fb, num, x + 3, hy + VX_SLOT - 12, 0xFFFFFFFFu, 0xAA000000u, DU_ASCII_STEP);
    }

    /* CAPTURED 态：中心十字准星 + 命中展示框应用名 */
    if (g_voxel3d_captured == VX_PTR_CAPTURED) {
        for (int d = -10; d <= 10; d++) {
            du_pixel(&g_fb, cx + d, cy - 1, 0xFF000000u);
            du_pixel(&g_fb, cx + d, cy + 1, 0xFF000000u);
            du_pixel(&g_fb, cx - 1, cy + d, 0xFF000000u);
            du_pixel(&g_fb, cx + 1, cy + d, 0xFF000000u);
        }
        for (int d = -9; d <= 9; d++) {
            du_pixel(&g_fb, cx + d, cy, 0xFFFFFFFFu);
            du_pixel(&g_fb, cx, cy + d, 0xFFFFFFFFu);
        }
        if (g_target_frame >= 0 && g_target_app >= 0 && g_target_app < g_app_count) {
            const char *label = g_apps[g_target_app].display_name;
            if (!label) label = g_apps[g_target_app].name;
            int tw = zh_string_width(label, 0);
            int bx = cx - tw / 2 - 10, by = cy + 22;
            vx_draw_rect(&g_fb, bx, by, tw + 20, 26, 0xD0181C24u);
            zh_draw_string(&g_fb, label, bx + 10, by + 4, 0xFFFFFFFFu, 0);
        }
    }

    /* FREE 态：光标 + 手持应用 + 悬停墙角开关提示（沉浸，无顶部调试条/白弹窗） */
    if (g_voxel3d_captured == VX_PTR_FREE) {
        /* 手持应用画在光标右下方 */
        if (g_held_app >= 0 && g_held_app < g_app_count) {
            vx_blit_icon(&g_fb, g_held_app, vx_mouse_x + 10, vx_mouse_y + 10, 40);
        }
        vx_draw_cursor(vx_mouse_x, vx_mouse_y);

        /* 光标射线命中墙角开关 → 显示"点击返回 2D"提示 */
        if (g_target_switch) {
            vx_draw_rect(&g_fb, vx_mouse_x + 12, vx_mouse_y - 22, 120, 22, 0xD0181C24u);
            zh_draw_string(&g_fb, "点击返回 2D 桌面", vx_mouse_x + 18, vx_mouse_y - 19, 0xFFFFFFFFu, 0);
        }
    }
}

/* 更新光标悬停的墙角开关状态（FREE 态用光标位置投射） */
static void vx_update_hover(void) {
    g_target_switch = 0;
    if (g_voxel3d_captured != VX_PTR_FREE) return;
    int fw = (int)g_fb_w, fh = (int)g_fb_h;
    int scaleX = fw / VX_RW, scaleY = fh / VX_RH;
    int ox = (fw - scaleX * VX_RW) / 2;
    int oy = (fh - scaleY * VX_RH) / 2;
    int sx = (vx_mouse_x - ox) / scaleX;
    int sy = (vx_mouse_y - oy) / scaleY;
    if (sx < 0 || sx >= VX_RW || sy < 0 || sy >= VX_RH) return;
    vx_hit h = vx_cast(sx, sy, 0);
    if (h.hit && vx_block(h.bx, h.by, h.bz) == VX_SWITCH) g_target_switch = 1;
}

void voxel3d_render(void) {
    /* 中心十字准星射线拾取（CAPTURED 态用于高亮与点击） */
    vx_hit ch = vx_cast(VX_RW / 2, VX_RH / 2, 1);
    g_target_frame = -1;
    g_target_app = -1;
    if (ch.hit) {
        int fi = vx_frame_at(ch.bx, ch.by, ch.bz, ch.face);
        if (fi >= 0 && g_frames[fi].app_id >= 0 && g_frames[fi].app_id < g_app_count) {
            g_target_frame = fi;
            g_target_app = g_frames[fi].app_id;
        }
    }
    vx_update_hover();
    vx_render_3d();
    vx_render_hud();
}

/* ============================================================
 *  交互：启动应用、切换桌面、手势
 * ============================================================ */
static void vx_launch(int app) {
    if (app < 0 || app >= g_app_count) return;
    slog("[voxel3d] launch app=");
    slog_num("[voxel3d] app id=", app);
    g_voxel3d_captured = VX_PTR_FREE;   /* 打开应用后自动释放鼠标 */
    g_move_keys = 0;
    g_voxel3d_mode = 0;                 /* 复用已验证的 2D 窗口系统展示应用 */
    g_page = 3;
    launch_app(app);
}

static void vx_switch_2d(void) {
    g_voxel3d_captured = VX_PTR_FREE;
    g_move_keys = 0;
    g_voxel3d_mode = 0;
    g_page = 3;
    slog("[voxel3d] switch to 2D via corner button");
}

/* 长按固定应用到合并底栏常驻区 */
static void vx_pin_app(int app) {
    if (app < 0 || app >= g_app_count) return;
    for (int i = 0; i < VX_MAX_PINNED; i++) if (g_pinned[i] == app) return;
    for (int i = 0; i < VX_MAX_PINNED; i++) {
        if (g_pinned[i] < 0) { g_pinned[i] = app; vx_save_bar(); return; }
    }
    /* 常驻区满：替换最后一个 */
    g_pinned[VX_MAX_PINNED - 1] = app;
    vx_save_bar();
}

/* 左键按下：记录手势起点 */
static void vx_on_press(int mx, int my) {
    u64 now = rdtsc();
    g_press_active = 1;
    g_press_mx = mx; g_press_my = my;
    g_press_tsc = now;
    g_press_slot = vx_slot_hit(mx, my);
    g_press_pin = vx_pin_hit(mx, my);
}

/* 左键释放：判定长按 / 双击 / 单击（拾取-放置） */
static void vx_on_release(int mx, int my) {
    u64 now = rdtsc();
    u64 dt_ms = (g_tsc_per_sec && g_press_tsc)
                ? (now - g_press_tsc) * 1000u / g_tsc_per_sec : 0;
    int moved = (mx - g_press_mx) * (mx - g_press_mx) +
                (my - g_press_my) * (my - g_press_my);
    int slot = vx_slot_hit(mx, my);
    int pin = vx_pin_hit(mx, my);

    g_press_active = 0;
    g_press_slot = -1;
    g_press_pin = -1;

    /* 常驻区：单击直接启动 */
    if (g_press_pin >= 0 && pin == g_press_pin && dt_ms < VX_GEST_LONG_MS) {
        if (g_pinned[pin] >= 0) vx_launch(g_pinned[pin]);
        return;
    }

    /* 物品栏槽手势 */
    if (g_press_slot >= 0 && slot == g_press_slot) {
        /* 长按 → 固定到常驻区 */
        if (dt_ms >= VX_GEST_LONG_MS && moved <= VX_GEST_MOVE_PX * VX_GEST_MOVE_PX) {
            if (g_hotbar[slot] >= 0) vx_pin_app(g_hotbar[slot]);
            return;
        }
        /* 手持应用 + 目标空槽 → 放置到物品栏 */
        if (g_held_app >= 0 && g_hotbar[slot] < 0) {
            g_hotbar[slot] = g_held_app;
            g_held_app = -1;
            vx_save_bar();
            return;
        }
        /* 双击同槽 → 打开应用 */
        int dbl = (g_last_slot == slot && g_last_slot_tsc &&
                   g_tsc_per_sec && (now - g_last_slot_tsc) * 1000u / g_tsc_per_sec < VX_GEST_DBL_MS);
        g_last_slot = slot;
        g_last_slot_tsc = now;
        if (dbl) {
            if (g_hotbar[slot] >= 0) vx_launch(g_hotbar[slot]);
            return;
        }
        /* 单击 → 拾起（MC 拾取/放置） */
        if (g_hotbar[slot] >= 0) {
            g_held_app = g_hotbar[slot];
            g_hotbar[slot] = -1;
            vx_save_bar();
        }
        return;
    }

    /* 点击 3D 场景空白 → 吸附鼠标转视角（#13） */
    {
        int fw = (int)g_fb_w, fh = (int)g_fb_h;
        int scaleX = fw / VX_RW, scaleY = fh / VX_RH;
        int ox = (fw - scaleX * VX_RW) / 2;
        int oy = (fh - scaleY * VX_RH) / 2;
        int sx = (mx - ox) / scaleX, sy = (my - oy) / scaleY;
        vx_hit h = (sx >= 0 && sx < VX_RW && sy >= 0 && sy < VX_RH)
                   ? vx_cast(sx, sy, 0) : vx_cast(VX_RW / 2, VX_RH / 2, 1);
        if (h.hit && vx_block(h.bx, h.by, h.bz) == VX_SWITCH) {
            vx_switch_2d();
        } else if (my < vx_bar_y()) {
            g_voxel3d_captured = VX_PTR_CAPTURED;
            g_turn_acc = 0;
            slog("[voxel3d] mouse captured (click desktop)");
        }
    }
}

/* CAPTURED 态准星左键：命中展示框→启动，命中墙角开关→切 2D */
static void vx_click_crosshair(void) {
    if (g_target_switch) { vx_switch_2d(); return; }
    if (g_target_frame >= 0 && g_target_app >= 0) vx_launch(g_target_app);
}

/* ============================================================
 *  移动（dt 归一化 + 一阶低通平滑）
 * ============================================================ */
static int vx_can_stand(int x, int z) {
    int ix = x >> 16, iz = z >> 16;
    if (ix < 1 || ix >= VX_GX - 1 || iz < 1 || iz >= VX_GZ - 1) return 0;
    if (vx_block(ix, 2, iz) != VX_AIR) return 0;
    if (vx_block(ix, 3, iz) != VX_AIR) return 0;
    return 1;
}

static void vx_apply_movement(void) {
    u64 now = rdtsc();
    int dt_ms = 16;
    if (g_tsc_per_sec && g_last_move_tsc) {
        u64 d = now - g_last_move_tsc;
        dt_ms = (int)(d * 1000u / g_tsc_per_sec);
        if (dt_ms < 1) dt_ms = 1;
        if (dt_ms > 100) dt_ms = 100;
    }
    g_last_move_tsc = now;

    int cy = cam_yaw & 1023;
    i64 fx = (i64)g_vx_sin[(cy + 256) & 1023];
    i64 fz = (i64)g_vx_sin[cy];
    i64 rx = -fz, rz = fx;

    int tf = 0, ts = 0;
    if (g_move_keys & MK_FWD)   tf += 1;
    if (g_move_keys & MK_BACK)  tf -= 1;
    if (g_move_keys & MK_RIGHT) ts += 1;
    if (g_move_keys & MK_LEFT)  ts -= 1;
    if (g_move_keys & MK_TL)    cam_yaw = (cam_yaw - 3) & 1023;
    if (g_move_keys & MK_TR)    cam_yaw = (cam_yaw + 3) & 1023;

    /* 一阶低通：v += (target - v) * α，α = dt*6/1000 ≈ 0.096@16ms */
    int alpha = (dt_ms * 6) / 1000;
    if (alpha < 1) alpha = 1;
    if (alpha > 96) alpha = 96;
    g_vel_fwd += (tf * VX_SPEED_FP - g_vel_fwd) * alpha / 256;
    g_vel_str += (ts * VX_SPEED_FP - g_vel_str) * alpha / 256;
    /* 静止收敛到 0，避免残留微漂移 */
    if (!tf && g_vel_fwd > -64 && g_vel_fwd < 64) g_vel_fwd = 0;
    if (!ts && g_vel_str > -64 && g_vel_str < 64) g_vel_str = 0;

    i64 df = (i64)g_vel_fwd * dt_ms / 1000;   /* 沿 forward 位移（16.16 格/帧） */
    i64 ds = (i64)g_vel_str * dt_ms / 1000;
    if (df == 0 && ds == 0) return;
    int nx = cam_x + (int)((fx * df + rx * ds) / 1024);
    int nz = cam_z + (int)((fz * df + rz * ds) / 1024);
    if (vx_can_stand(nx, cam_z)) cam_x = nx;
    if (vx_can_stand(cam_x, nz)) cam_z = nz;
}

/* ============================================================
 *  展示框放置/移除（CAPTURED 态 E/X）
 * ============================================================ */
static void vx_place_frame(void) {
    vx_hit h = vx_cast(VX_RW / 2, VX_RH / 2, 1);
    if (!h.hit || h.face < 0 || h.face > 5) return;
    if (vx_block(h.bx, h.by, h.bz) == VX_SWITCH) return;
    int existing = vx_frame_at(h.bx, h.by, h.bz, h.face);
    int app = (g_held_app >= 0) ? g_held_app : g_hotbar[g_hotbar_sel];
    if (app < 0 || app >= g_app_count) return;
    if (existing >= 0) {
        g_frames[existing].app_id = app;
    } else {
        if (g_frame_count >= VX_MAX_FRAMES) {
            desktop_fatal("V3D-E02 FRAME TABLE FULL");
            return;
        }
        voxel_frame *f = &g_frames[g_frame_count++];
        f->bx = h.bx; f->by = h.by; f->bz = h.bz;
        f->face = h.face; f->app_id = app; f->used = 1;
    }
    vx_save_frames();
}

static void vx_remove_frame(void) {
    vx_hit h = vx_cast(VX_RW / 2, VX_RH / 2, 1);
    if (!h.hit) return;
    int fi = vx_frame_at(h.bx, h.by, h.bz, h.face);
    if (fi < 0) return;
    g_frames[fi].used = 0;
    for (int i = fi; i + 1 < g_frame_count; i++) g_frames[i] = g_frames[i + 1];
    g_frame_count--;
    g_target_frame = -1; g_target_app = -1;
    vx_save_frames();
}

static void vx_key(u8 sc) {
    if (sc == 0xE0) { g_key_e0 = 1; return; }
    int rel = (sc & 0x80) != 0;
    u8 b = (u8)(sc & 0x7F);

    if (b == 0x1D) { g_ctrl_down = !rel; g_key_e0 = 0; return; }
    if (b == 0x38) { g_alt_down = !rel; g_key_e0 = 0; return; }
    if (rel) {
        int e0 = g_key_e0; g_key_e0 = 0;
        int bit = 0;
        if (e0) {
            if (b == 0x48) bit = MK_FWD;
            else if (b == 0x50) bit = MK_BACK;
            else if (b == 0x4B) bit = MK_LEFT;
            else if (b == 0x4D) bit = MK_RIGHT;
        } else {
            if (b == 0x11) bit = MK_FWD;
            else if (b == 0x1F) bit = MK_BACK;
            else if (b == 0x1E) bit = MK_LEFT;
            else if (b == 0x20) bit = MK_RIGHT;
            else if (b == 0x10) bit = MK_TL;
            else if (b == 0x13) bit = MK_TR;
        }
        g_move_keys &= ~bit;
        return;
    }

    /* Esc / Ctrl+Alt+F1：CAPTURED → FREE（释放鼠标） */
    if (b == 0x01 || (g_ctrl_down && g_alt_down && b == 0x3B)) {
        if (g_voxel3d_captured == VX_PTR_CAPTURED)
            slog("[voxel3d] mouse released");
        g_voxel3d_captured = VX_PTR_FREE;
        g_key_e0 = 0;
        return;
    }
    /* F3：切回 2D（2D 侧 F3 回 3D，双向入口） */
    if (b == 0x3D) {
        vx_switch_2d();
        g_key_e0 = 0;
        return;
    }
    /* 数字键 1-9：切换手上的应用（g_held_app = 该槽应用） */
    if (!g_key_e0 && b >= 0x02 && b <= 0x0A) {
        g_hotbar_sel = b - 0x02;
        g_held_app = g_hotbar[g_hotbar_sel];
        g_key_e0 = 0;
        return;
    }
    int e0 = g_key_e0; g_key_e0 = 0;
    if (e0) {
        if (b == 0x48) g_move_keys |= MK_FWD;
        else if (b == 0x50) g_move_keys |= MK_BACK;
        else if (b == 0x4B) g_move_keys |= MK_LEFT;
        else if (b == 0x4D) g_move_keys |= MK_RIGHT;
        return;
    }
    if (b == 0x11) g_move_keys |= MK_FWD;
    else if (b == 0x1F) g_move_keys |= MK_BACK;
    else if (b == 0x1E) g_move_keys |= MK_LEFT;
    else if (b == 0x20) g_move_keys |= MK_RIGHT;
    else if (b == 0x10) g_move_keys |= MK_TL;
    else if (b == 0x13) g_move_keys |= MK_TR;
    else if (b == 0x12) vx_place_frame();   /* E 放置展示框 */
    else if (b == 0x2D) vx_remove_frame();  /* X 移除展示框 */
    else if (b == 0x1C && g_voxel3d_captured == VX_PTR_CAPTURED) vx_click_crosshair();
}

/* ============================================================
 *  初始化与每帧驱动
 * ============================================================ */
void voxel3d_init(void) {
    if (VX_GX > 32 || VX_GY > 16 || VX_GZ > 32 ||
        VX_TEX_SIZE != 16 || VX_RW > 512 || VX_RH > 512 ||
        VX_MAX_HOTBAR != 9)
        desktop_fatal("V3D-E01 GEOMETRY INVARIANT");

    for (int i = 0; i < VX_MAX_PINNED; i++) g_pinned[i] = -1;
    for (int i = 0; i < VX_MAX_HOTBAR; i++) {
        g_hotbar[i] = (i < g_sm_count && i < SM_MAX_APPS) ? g_sm_ids[i] : -1;
    }
    if (g_hotbar[0] < 0 && g_app_count > 0) {
        for (int i = 0; i < VX_MAX_HOTBAR && i < g_app_count; i++) g_hotbar[i] = i;
    }
    vx_load_bar();
    vx_load_frames();
    vx_build_textures();
    g_mcp_ok = (mcpack_load() == 0);
    vx_build_house();
    vx_seed_default_frames();

    /* 出生点：房间中央偏南，面向 z=0 展示框墙（yaw=768 → sin=-1，朝 -Z） */
    cam_x = 8 * VX_FP + VX_FP / 2;
    cam_y = VX_EYE_Y;
    cam_z = 7 * VX_FP + VX_FP / 2;
    cam_yaw = 768;
    cam_pitch = 0;
    g_voxel3d_captured = VX_PTR_FREE;   /* 默认自由光标，移动不转视角 */
    g_voxel3d_popup = 0;                /* 沉浸模式无开机弹窗 */
    g_held_app = -1;
    g_hotbar_sel = 0;
    g_move_keys = 0;
    g_last_move_tsc = 0;
    vx_cursor_init = 0;
    slog("[voxel3d] 3D room desktop ready");
}

void voxel3d_enter(void) {
    g_voxel3d_mode = 1;
    g_voxel3d_captured = VX_PTR_FREE;   /* 回到 3D 默认 FREE，点击桌面才吸附 */
    g_move_keys = 0;
    vx_cursor_init = 0;
    slog("[voxel3d] enter 3D room desktop");
}

void voxel3d_frame(void) {
    const struct dkm_kernel_api *api = (const struct dkm_kernel_api *)g_kernel_api;
    int fw = (int)g_fb_w, fh = (int)g_fb_h;
    if (!vx_cursor_init) {
        vx_mouse_x = fw / 2;
        vx_mouse_y = fh / 2;
        vx_cursor_init = 1;
    }

    /* 键盘：排空 srv.input.kbd.poll */
    {
        u8 sc;
        while (dt_kbd_poll(&sc)) vx_key(sc);
    }
    /* 鼠标：驱动绝对坐标增量 → 自维护光标并 clamp 在 3D 画面内（不溢出） */
    {
        int dx = 0, dy = 0;
        u32 btns = 0;
        int old_btn = 0;
        while (dt_mouse_delta(&dx, &dy, &btns)) {
            int new_btn = (int)(btns & 1u);
            if (g_voxel3d_captured == VX_PTR_CAPTURED) {
                /* 吸附态：转视角（亚像素累加消除整数截断），光标锁中心 */
                g_turn_acc += dx * 16;
                cam_yaw = (cam_yaw + (g_turn_acc >> 5)) & 1023;
                g_turn_acc &= 31;
                cam_pitch -= dy / 3;
                if (cam_pitch < -64) cam_pitch = -64;
                if (cam_pitch > 64) cam_pitch = 64;
                if (new_btn && !old_btn) vx_click_crosshair();
            } else {
                /* FREE 态：移动光标不转视角，clamp 在 [0,fw)×[0,fh) */
                vx_mouse_x += dx;
                vx_mouse_y += dy;
                if (vx_mouse_x < 0) vx_mouse_x = 0;
                if (vx_mouse_y < 0) vx_mouse_y = 0;
                if (vx_mouse_x >= fw) vx_mouse_x = fw - 1;
                if (vx_mouse_y >= fh) vx_mouse_y = fh - 1;
                if (new_btn && !old_btn) vx_on_press(vx_mouse_x, vx_mouse_y);
                if (!new_btn && old_btn) vx_on_release(vx_mouse_x, vx_mouse_y);
            }
            old_btn = new_btn;
        }
    }

    vx_apply_movement();
    voxel3d_render();
    flip_buffer();

    if (api && api->sched && api->sched->sleep_ms) api->sched->sleep_ms(1);
    else __asm__("pause");
}
