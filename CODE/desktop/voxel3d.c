/* voxel3d.c — 3D 我的世界风格房间桌面（P2）
 *
 * 纯整数 16.16 定点软件 3D DDA 体素光线投射，零浮点（编译带 -mno-sse /
 * -msoft-float）。程序化 16x16 方块材质包、房子内部网格、墙面展示框
 * （应用作为物品）、十字准星拾取、前后左右走动与转视角、开机操作弹窗。
 *
 * 错误码（登记于 docs/STATUS.md）：
 *   V3D-E01 网格/材质尺寸不变量破坏
 *   V3D-E02 展示框表溢出
 *   V3D-E03 展示框配置文件畸形/超容
 */
#include "voxel3d.h"
#include "voxel3d_trig.h"
#include "zhfont.h"
#include "../DKM/dkm_shared.h"   /* struct dkm_kernel_api 完整定义（sched->sleep_ms） */

/* ============================================================
 *  全局状态 / 静态缓冲
 * ============================================================ */
int g_voxel3d_mode = 0;
int g_voxel3d_cfg = 0;
int g_voxel3d_captured = 1;
int g_voxel3d_popup = 0;

/* 房间体素网格 [x][y][z]：0=空气，其余见 VX_* 方块枚举 */
static u8 g_grid[VX_GX][VX_GY][VX_GZ];
/* 程序化方块材质 [tex][16*16]，ARGB (0xFFBBGGRR) */
static u32 g_tex[VX_TEX_COUNT][VX_TEX_SIZE * VX_TEX_SIZE];
/* 应用物品图标 [app_id][16*16]，按 app_id 确定性生成 */
#define VX_ICON_APPS  32
static u32 g_app_icon[VX_ICON_APPS][VX_TEX_SIZE * VX_TEX_SIZE];
/* 方块各面贴图索引 [block][6]：+X -X +Y -Y +Z -Z */
static u8 g_face_tex[VX_BLK_COUNT][6];
/* 内部低分辨率帧缓冲 */
static u32 g_vx_buf[VX_RW * VX_RH];
/* 展示框表 */
static voxel_frame g_frames[VX_MAX_FRAMES];
static int g_frame_count = 0;

/* 相机（16.16 定点） */
static int cam_x, cam_y, cam_z;
static int cam_yaw = 0;       /* 0..1023，对应 g_vx_sin 表 */
static int cam_pitch = 0;     /* 屏幕行偏移，-64..64 */
static const int g_pitch_v_unit = 512;  /* 每 1 行 pitch 对应的 v 增量 */

/* 物品栏：8 个槽位 → g_apps 下标，-1=空 */
static int g_hotbar[VX_MAX_HOTBAR];
static int g_hotbar_sel = 0;

/* 准星命中目标（射线拾取结果） */
static int g_target_frame = -1;   /* → g_frames 下标 */
static int g_target_app = -1;     /* → g_apps 下标 */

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

/* ============================================================
 *  小工具（纯整数）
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
    return 0xFF000000u | ((u32)b << 16) | ((u32)g << 8) | (u32)r;
}

static u32 vx_shade(u32 c, int sh) {
    int r = (int)(c & 0xFFu), g = (int)((c >> 8) & 0xFFu), b = (int)((c >> 16) & 0xFFu);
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

/* ============================================================
 *  程序化材质包（16x16 Minecraft 风格方块贴图）
 * ============================================================ */
static void vx_build_textures(void) {
    /* 12 种方块 × 面 → 14 张贴图索引
     * 0 未用, 1 木板, 2 圆石, 3 草顶, 4 草侧, 5 泥土, 6 原木侧,
     * 7 原木顶, 8 石砖, 9 玻璃, 10 书架, 11 工作台, 12 红羊毛, 13 蓝羊毛 */
    for (int b = 0; b < VX_BLK_COUNT; b++)
        for (int f = 0; f < 6; f++) g_face_tex[b][f] = 1;
    for (int f = 0; f < 6; f++) {
        g_face_tex[VX_OAK_PLANK][f]   = 1;
        g_face_tex[VX_COBBLE][f]      = 2;
        g_face_tex[VX_GRASS][f]       = (f == 2) ? 3 : (f == 3) ? 5 : 4;
        g_face_tex[VX_DIRT][f]        = 5;
        g_face_tex[VX_OAK_LOG][f]     = (f == 2 || f == 3) ? 7 : 6;
        g_face_tex[VX_STONE_BRICK][f] = 8;
        g_face_tex[VX_GLASS][f]       = 9;
        g_face_tex[VX_BOOKSHELF][f]   = 10;
        g_face_tex[VX_CRAFTING][f]    = (f == 2) ? 11 : (f == 3) ? 1 : 6;
        g_face_tex[VX_WOOL_RED][f]    = 12;
        g_face_tex[VX_WOOL_BLUE][f]   = 13;
    }

    for (int t = 1; t < VX_TEX_COUNT; t++) {
        for (int y = 0; y < VX_TEX_SIZE; y++) {
            for (int x = 0; x < VX_TEX_SIZE; x++) {
                u32 n = vx_hash(x, y, t * 7919) & 15u;
                int d = (int)n - 8;
                u32 c = 0xFF808080u;
                switch (t) {
                case 1: { /* 橡木木板：横向板缝 + 木纹 */
                    int seam = (y % 4 == 0) || ((x + (y / 4) * 5) % 16 == 0);
                    int v = seam ? -38 : d / 2;
                    c = vx_rgb(160 + v, 124 + v, 78 + v / 2);
                    break;
                }
                case 2: { /* 圆石：块状高低差 */
                    int bx = (x + (y / 4) * 3) / 4, by = y / 4;
                    int b = (int)(vx_hash(bx, by, 77) & 15u) - 8;
                    c = vx_rgb(122 + b + d / 3, 122 + b + d / 3, 126 + b + d / 3);
                    break;
                }
                case 3: { /* 草顶 */
                    c = vx_rgb(88 + d, 152 + d, 62 + d / 2);
                    break;
                }
                case 4: { /* 草侧：上 4 行草，下泥土 */
                    if (y < 4 + (int)(vx_hash(x, 0, 33) % 3u))
                        c = vx_rgb(88 + d, 150 + d, 62 + d / 2);
                    else
                        c = vx_rgb(134 + d, 96 + d / 2, 66 + d / 2);
                    break;
                }
                case 5: /* 泥土 */
                    c = vx_rgb(134 + d, 96 + d / 2, 66 + d / 2); break;
                case 6: { /* 原木侧：竖条纹树皮 */
                    int v = (x % 3 == 0) ? -26 : d / 3;
                    c = vx_rgb(104 + v, 78 + v, 50 + v / 2);
                    break;
                }
                case 7: { /* 原木顶：同心年轮 */
                    int dx = x - 8, dy = y - 8, r2 = dx * dx + dy * dy;
                    int ring = ((r2 / 5) % 2) ? 14 : -14;
                    c = vx_rgb(168 + ring + d / 3, 134 + ring + d / 3, 88 + ring / 2);
                    break;
                }
                case 8: { /* 石砖：错缝 */
                    int off = (y / 4) % 2 ? 4 : 0;
                    int seam = (y % 4 == 0) || ((x + off) % 8 == 0);
                    int v = seam ? -42 : d / 3;
                    c = vx_rgb(126 + v, 126 + v, 130 + v);
                    break;
                }
                case 9: { /* 玻璃：淡青 + 亮边框 */
                    int edge = (x <= 1 || x >= 14 || y <= 1 || y >= 14);
                    int glint = (x == 4 + y / 3) ? 30 : 0;
                    c = edge ? vx_rgb(180, 200, 205)
                             : vx_rgb(150 + glint, 200 + glint, 220 + glint);
                    break;
                }
                case 10: { /* 书架：木框 + 彩色书脊 */
                    int shelf = (y % 8 == 0 || y % 8 == 7 || x < 2 || x > 13);
                    if (shelf) c = vx_rgb(150 + d / 3, 114 + d / 3, 70 + d / 3);
                    else {
                        int book = vx_hash(x / 2, y / 8, 91) % 4u;
                        u32 col[4] = { 0xFFB04040u, 0xFF4060B0u, 0xFF408040u, 0xFFC0A030u };
                        c = vx_shade(col[book], 224 + (int)(d / 2));
                    }
                    break;
                }
                case 11: { /* 工作台顶：网格 */
                    int grid = (x % 5 == 0 || y % 5 == 0);
                    c = grid ? vx_rgb(92, 62, 36) : vx_rgb(168 + d / 3, 126 + d / 3, 80 + d / 3);
                    break;
                }
                case 12: c = vx_rgb(178 + d / 2, 46 + d / 3, 46 + d / 3); break; /* 红羊毛 */
                case 13: c = vx_rgb(52 + d / 3, 82 + d / 3, 172 + d / 2); break; /* 蓝羊毛 */
                default: c = vx_rgb(128, 128, 128); break;
                }
                g_tex[t][y * VX_TEX_SIZE + x] = c;
            }
        }
    }
}

/* 应用物品图标：按 app_id 确定性生成 16x16（木框 + 色块 + 对角高光） */
static void vx_build_app_icon(int app_id, u32 out[VX_TEX_SIZE * VX_TEX_SIZE]) {
    static const u32 palette[8] = {
        0xFFE06C75u, 0xFF61AFEFu, 0xFF98C379u, 0xFFE5C07Bu,
        0xFFC678DDu, 0xFF56B6C2u, 0xFFD19A66u, 0xFF7F848Eu
    };
    u32 base = palette[app_id & 7];
    for (int y = 0; y < VX_TEX_SIZE; y++) {
        for (int x = 0; x < VX_TEX_SIZE; x++) {
            int border = (x <= 1 || x >= 14 || y <= 1 || y >= 14);
            u32 c;
            if (border) c = vx_rgb(96, 68, 40);       /* 展示框木边 */
            else {
                int sh = 230 + (int)(vx_hash(x, y, app_id + 501) & 15u) - 8;
                c = vx_shade(base, sh);
                if (x == y || x == y + 1) c = vx_shade(c, 320); /* 斜向高光 */
                if (x == 4 || y == 4) c = vx_shade(c, 180);     /* 简单图案 */
            }
            out[y * VX_TEX_SIZE + x] = c;
        }
    }
}

static void vx_build_icons(void) {
    for (int i = 0; i < VX_ICON_APPS; i++) vx_build_app_icon(i, g_app_icon[i]);
}

/* ============================================================
 *  建造「我的世界房子内部」：橡木墙、圆石地基、原木角柱、窗、书架、地毯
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
    /* 红/蓝地毯条（地板上方 y=1 覆盖为羊毛，走上去仍是实体地板） */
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

    /* 侧墙开窗（玻璃，透出淡青），让房间有采光感 */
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
    g_grid[3][2][3] = VX_OAK_LOG;   /* 室内立柱（从地板起） */
    g_grid[3][3][3] = VX_OAK_LOG;
    g_grid[3][4][3] = VX_OAK_LOG;
    g_grid[3][5][3] = VX_OAK_LOG;
    g_grid[3][6][3] = VX_OAK_LOG;
    g_grid[12][2][12] = VX_CRAFTING;
}

/* ============================================================
 *  展示框持久化：FAT32 根 VOXEL3D.CNF（每行 "bx by bz face app_id"）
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

static int vx_frame_at(int bx, int by, int bz, int face) {
    for (int i = 0; i < g_frame_count; i++) {
        voxel_frame *f = &g_frames[i];
        if (f->used && f->bx == bx && f->by == by && f->bz == bz && f->face == face)
            return i;
    }
    return -1;
}

/* 默认展示框：面向出生点的 z=0 内墙（面 +Z = VX_FACE_PZ），让开机即可看到应用 */
static void vx_seed_default_frames(void) {
    if (g_frame_count > 0) return;
    int xs[4] = { 5, 7, 9, 11 };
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

    /* 方向：forward=(cos yaw, 0, sin yaw)，right=(-sin yaw, 0, cos yaw) */
    int cy = cam_yaw & 1023;
    i64 fx = (i64)g_vx_sin[(cy + 256) & 1023] * 64;   /* cos * FP */
    i64 fz = (i64)g_vx_sin[cy] * 64;                  /* sin * FP */
    i64 rx = -fz, rz = fx;

    /* 屏幕坐标 → 视角偏移（tanHalfFov=0.66） */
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

/* 采样命中点颜色：若该面挂有展示框，用应用物品图标替代墙面贴图 */
static u32 vx_sample(const vx_hit *h, int *is_frame) {
    *is_frame = 0;
    if (h->face < 0 || h->face > 5) desktop_fatal("V3D-E01 INVALID FACE");
    int blk = vx_block(h->bx, h->by, h->bz);
    if (blk < 0 || blk >= VX_BLK_COUNT) desktop_fatal("V3D-E01 INVALID BLOCK");

    int sh = 256 - h->dist_cells * 10;
    if (h->face == VX_FACE_PY) sh += 24;       /* 朝上面略亮 */
    else if (h->face == VX_FACE_NY) sh -= 70;  /* 朝下面略暗 */
    else if (h->face == VX_FACE_PX || h->face == VX_FACE_NZ) sh -= 24;
    if (sh < 72) sh = 72;
    if (sh > 256) sh = 256;

    int fi = vx_frame_at(h->bx, h->by, h->bz, h->face);
    if (fi >= 0) {
        int app = g_frames[fi].app_id;
        if (app >= 0 && app < VX_ICON_APPS) {
            u32 c = (fi == g_target_frame) ? vx_shade(g_app_icon[app][h->tv * 16 + h->tu], 320)
                                           : g_app_icon[app][h->tv * 16 + h->tu];
            *is_frame = 1;
            return vx_shade(c, sh);
        }
    }
    int ti = g_face_tex[blk][h->face];
    if (ti < 0 || ti >= VX_TEX_COUNT) desktop_fatal("V3D-E01 INVALID TEX");
    return vx_shade(g_tex[ti][h->tv * 16 + h->tu], sh);
}

/* ============================================================
 *  渲染：3D 房间 + HUD（十字准星 / 物品栏 / 提示 / 开机弹窗）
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
                c = vx_rgb(24, 30, 44);   /* 未命中兜底（封闭房间不会触发） */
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

/* 画放大版 16x16 应用图标到全分辨率 fb */
static void vx_blit_icon(du_context *ctx, int app_id, int x, int y, int sz) {
    if (app_id < 0 || app_id >= VX_ICON_APPS) return;
    int s = sz / 16;
    if (s < 1) s = 1;
    for (int j = 0; j < 16; j++) {
        for (int i = 0; i < 16; i++) {
            u32 c = g_app_icon[app_id][j * 16 + i];
            du_fill_rect(ctx, x + i * s, y + j * s, s, s, c);
        }
    }
}

static void vx_render_hud(void) {
    int fw = (int)g_fb_w, fh = (int)g_fb_h;
    int cx = fw / 2, cy = fh / 2;

    /* 十字准星（中心：黑描边 + 白芯） */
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

    /* 命中展示框时显示应用名 */
    if (g_target_frame >= 0 && g_target_app >= 0 && g_target_app < g_app_count) {
        const char *label = g_apps[g_target_app].display_name;
        if (!label) label = g_apps[g_target_app].name;
        int tw = zh_string_width(label, 0);
        int bx = cx - tw / 2 - 10, by = cy + 22;
        vx_draw_rect(&g_fb, bx, by, tw + 20, 26, 0xD0181C24u);
        zh_draw_string(&g_fb, label, bx + 10, by + 4, 0xFFFFFFFFu, 0);
    }

    /* 顶部状态条 */
    vx_draw_rect(&g_fb, 0, 0, fw, 34, 0xCC10141Cu);
    du_draw_string(&g_fb, "3D DESKTOP  |  Arrows/WASD move  |  Mouse look  |  Ctrl+Alt+F1 release mouse  |  F3 Aqua",
                   12, 10, 0xFFE8ECF4u, 0xCC10141Cu, DU_ASCII_STEP);

    /* 底部物品栏（8 槽） */
    int slot = 48, gap = 8, total = VX_MAX_HOTBAR * (slot + gap) - gap;
    int hx = cx - total / 2, hy = fh - slot - 18;
    vx_draw_rect(&g_fb, hx - 10, hy - 10, total + 20, slot + 20, 0xCC10141Cu);
    for (int i = 0; i < VX_MAX_HOTBAR; i++) {
        int x = hx + i * (slot + gap);
        u32 border = (i == g_hotbar_sel) ? 0xFFFFD24Cu : 0xFF5A6472u;
        vx_draw_rect(&g_fb, x - 2, hy - 2, slot + 4, slot + 4, border);
        vx_draw_rect(&g_fb, x, hy, slot, slot, 0xFF2A3040u);
        int app = g_hotbar[i];
        if (app >= 0 && app < g_app_count) {
            vx_blit_icon(&g_fb, app, x + 4, hy + 4, slot - 8);
        }
        char num[2] = { (char)('1' + i), 0 };
        du_draw_string(&g_fb, num, x + 3, hy + slot - 12, 0xFFFFFFFFu, 0xAA000000u, DU_ASCII_STEP);
    }

    /* 开机操作提示弹窗 */
    if (g_voxel3d_popup) {
        int w = 620, h = 250, x = cx - w / 2, y = cy - h / 2;
        vx_draw_rect(&g_fb, x, y, w, h, 0xFFF5F7FAu);
        vx_draw_rect(&g_fb, x, y, w, 4, 0xFF4A7BD0u);
        zh_draw_string(&g_fb, "欢迎来到 3D 房间桌面", x + 28, y + 24, 0xFF1A1A1Au, 1);
        zh_draw_string(&g_fb, "前后左右键 / WASD 移动，鼠标转视角", x + 28, y + 78, 0xFF2B323Cu, 0);
        zh_draw_string(&g_fb, "Ctrl+Alt+F1 释放鼠标 · F3 切回普通桌面", x + 28, y + 112, 0xFF2B323Cu, 0);
        zh_draw_string(&g_fb, "十字准星瞄准墙上展示框，左键点击运行应用", x + 28, y + 146, 0xFF2B323Cu, 0);
        zh_draw_string(&g_fb, "数字键 1-8 选物品 · E 放展示框 · X 移除", x + 28, y + 180, 0xFF2B323Cu, 0);
        zh_draw_string(&g_fb, "按任意键或点击继续", x + 28, y + 214, 0xFF4A7BD0u, 0);
    }
}

void voxel3d_render(void) {
    /* 先做中心十字准星射线拾取，供高亮与点击使用 */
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
    vx_render_3d();
    vx_render_hud();
}

/* ============================================================
 *  输入、移动与交互
 * ============================================================ */
static int vx_can_stand(int x, int z) {
    int ix = x >> 16, iz = z >> 16;
    if (ix < 1 || ix >= VX_GX - 1 || iz < 1 || iz >= VX_GZ - 1) return 0;
    /* 眼高 2 格与脚 2 格均须空气 */
    if (vx_block(ix, 2, iz) != VX_AIR) return 0;
    if (vx_block(ix, 3, iz) != VX_AIR) return 0;
    return 1;
}

static void vx_apply_movement(void) {
    /* 方向由 yaw 决定，前进 = (cos, sin)，右移 = (-sin, cos) */
    int cy = cam_yaw & 1023;
    i64 fx = (i64)g_vx_sin[(cy + 256) & 1023];
    i64 fz = (i64)g_vx_sin[cy];
    i64 rx = -fz, rz = fx;
    i64 fwd = 0, str = 0;
    if (g_move_keys & MK_FWD)   fwd += 1;
    if (g_move_keys & MK_BACK)  fwd -= 1;
    if (g_move_keys & MK_RIGHT) str += 1;
    if (g_move_keys & MK_LEFT)  str -= 1;
    if (g_move_keys & MK_TL)    cam_yaw = (cam_yaw - 3) & 1023;
    if (g_move_keys & MK_TR)    cam_yaw = (cam_yaw + 3) & 1023;
    if (!fwd && !str) return;
    /* 步长 0.12 格/帧：trig 幅值 1024 → dx = (fx*fwd + rx*str) * 12 / 1024 * FP ... 简化：× 7864 / 1024 */
    int nx = cam_x + (int)((fx * fwd + rx * str) * 7864 / 1024);
    int nz = cam_z + (int)((fz * fwd + rz * str) * 7864 / 1024);
    if (vx_can_stand(nx, cam_z)) cam_x = nx;
    if (vx_can_stand(cam_x, nz)) cam_z = nz;
}

static void vx_place_frame(void) {
    vx_hit h = vx_cast(VX_RW / 2, VX_RH / 2, 1);
    if (!h.hit || h.face < 0 || h.face > 5) return;
    int existing = vx_frame_at(h.bx, h.by, h.bz, h.face);
    int app = g_hotbar[g_hotbar_sel];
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
    /* 压缩数组，保持计数紧凑 */
    for (int i = fi; i + 1 < g_frame_count; i++) g_frames[i] = g_frames[i + 1];
    g_frame_count--;
    g_target_frame = -1; g_target_app = -1;
    vx_save_frames();
}

static void vx_click(void) {
    if (g_voxel3d_popup) { g_voxel3d_popup = 0; return; }
    if (g_target_frame >= 0 && g_target_app >= 0) {
        int app = g_target_app;
        slog("[voxel3d] frame click launch app=");
        slog_num("[voxel3d] app id=", app);
        g_voxel3d_mode = 0;            /* 切回 Aqua 桌面显示运行中的应用窗口 */
        g_page = 3;
        launch_app(app);
    }
}

static void vx_key(u8 sc) {
    if (sc == 0xE0) { g_key_e0 = 1; return; }
    int rel = (sc & 0x80) != 0;
    u8 b = (u8)(sc & 0x7F);

    if (b == 0x1D) { g_ctrl_down = !rel; g_key_e0 = 0; return; }
    if (b == 0x38) { g_alt_down = !rel; g_key_e0 = 0; return; }
    if (rel) {
        /* 移动键释放 */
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

    /* 开机弹窗：任意键关闭 */
    if (g_voxel3d_popup) { g_voxel3d_popup = 0; g_key_e0 = 0; return; }

    /* Ctrl+Alt+F1 释放/重新捕获鼠标 */
    if (g_ctrl_down && g_alt_down && b == 0x3B) {
        g_voxel3d_captured = !g_voxel3d_captured;
        slog(g_voxel3d_captured ? "[voxel3d] mouse captured" : "[voxel3d] mouse released");
        g_key_e0 = 0;
        return;
    }
    /* F3 切回普通 Aqua 桌面 */
    if (b == 0x3D) {
        g_voxel3d_mode = 0;
        g_page = 3;
        g_move_keys = 0;
        slog("[voxel3d] switch to Aqua desktop");
        g_key_e0 = 0;
        return;
    }
    /* 数字键 1..8 选手持物品 */
    if (!g_key_e0 && b >= 0x02 && b <= 0x09) {
        g_hotbar_sel = b - 0x02;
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
    else if (b == 0x1C) vx_click();         /* Enter 等同点击 */
}

/* ============================================================
 *  初始化与每帧驱动
 * ============================================================ */
void voxel3d_init(void) {
    if (VX_GX > 32 || VX_GY > 16 || VX_GZ > 32 ||
        VX_TEX_SIZE != 16 || VX_RW > 512 || VX_RH > 512)
        desktop_fatal("V3D-E01 GEOMETRY INVARIANT");

    /* 物品栏取开始菜单前 8 项（与 Aqua Dock 一致） */
    for (int i = 0; i < VX_MAX_HOTBAR; i++) {
        g_hotbar[i] = (i < g_sm_count && i < SM_MAX_APPS) ? g_sm_ids[i] : -1;
    }
    if (g_hotbar[0] < 0 && g_app_count > 0) {
        for (int i = 0; i < VX_MAX_HOTBAR && i < g_app_count; i++) g_hotbar[i] = i;
    }

    vx_build_textures();
    vx_build_icons();
    vx_build_house();
    vx_load_frames();
    vx_seed_default_frames();

    /* 出生点：房间中央偏南，面向 z=0 展示框墙（yaw=768 → sin=-1，朝 -Z） */
    cam_x = 8 * VX_FP + VX_FP / 2;
    cam_y = VX_EYE_Y;
    cam_z = 7 * VX_FP + VX_FP / 2;
    cam_yaw = 768;
    cam_pitch = 0;
    g_voxel3d_captured = 1;
    g_voxel3d_popup = 1;
    g_move_keys = 0;
    slog("[voxel3d] 3D room desktop ready");
}

void voxel3d_enter(void) {
    g_voxel3d_mode = 1;
    g_voxel3d_captured = 1;
    slog("[voxel3d] enter 3D room desktop");
}

void voxel3d_frame(void) {
    const struct dkm_kernel_api *api = (const struct dkm_kernel_api *)g_kernel_api;

    /* 键盘：排空 srv.input.kbd.poll */
    {
        u8 sc;
        while (dt_kbd_poll(&sc)) vx_key(sc);
    }
    /* 鼠标：捕获态用相对位移转视角，并支持左键点击展示框 */
    {
        int dx = 0, dy = 0;
        u32 btns = 0;
        while (dt_mouse_delta(&dx, &dy, &btns)) {
            if (g_voxel3d_popup) {
                if (btns & 1u) g_voxel3d_popup = 0;
                continue;
            }
            if (g_voxel3d_captured) {
                cam_yaw = (cam_yaw + dx / 2) & 1023;
                cam_pitch -= dy / 3;
                if (cam_pitch < -64) cam_pitch = -64;
                if (cam_pitch > 64) cam_pitch = 64;
                if (btns & 1u) vx_click();
            }
            dx = 0; dy = 0;
        }
    }

    vx_apply_movement();
    voxel3d_render();
    flip_buffer();

    if (api && api->sched && api->sched->sleep_ms) api->sched->sleep_ms(1);
    else __asm__("pause");
}
