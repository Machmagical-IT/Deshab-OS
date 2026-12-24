# -*- coding: utf-8 -*-
"""gen_mcpack.py — Minecraft 默认材质包像素复刻 → 裸 u32 字节流

纯 Python 标准库，零第三方依赖。按 Minecraft Java Edition 默认资源包的
16x16 像素图案复刻方块/UI/物品图标，输出 MCPACK.BIN：

    每个 tile = 16x16 个 u32，小端存储，值 = 0xFFRRGGBB（R 在 bit16，
    与 GOP pixfmt=1 (BlueGreenRedReserved) 及 aqua_draw.c/textures.c 一致）。
    tile 顺序 = mcpack.h 的 MCP_* 枚举，严格一一对应。

用法：
    python gen_mcpack.py [输出路径]
默认输出：SYSTEM/ESP/system/deshab64/desktop/textures/MCPACK.BIN
"""
import os
import struct
import sys

T = 16


def h(x, y, seed):
    """确定性 16 位哈希噪声，返回 0..15"""
    n = (x * 374761393 + y * 668265263 + seed * 1442695041) & 0xFFFFFFFF
    n = ((n ^ (n >> 13)) * 1274126177) & 0xFFFFFFFF
    return (n ^ (n >> 16)) & 15


def clamp(v):
    return 0 if v < 0 else (255 if v > 255 else v)


def rgb(r, g, b):
    return (clamp(int(r)), clamp(int(g)), clamp(int(b)))


def new_tile():
    return [[(0, 0, 0) for _ in range(T)] for _ in range(T)]


def shade(c, d):
    return rgb(c[0] + d, c[1] + d, c[2] + d)


# ---------------------------------------------------------------- 方块贴图
def oak_planks():
    t = new_tile()
    for y in range(T):
        row = y // 4
        seam_y = (y % 4 == 0)
        for x in range(T):
            seam_x = ((x + row * 5) % 16 == 0)
            d = h(x, y, 1) - 8
            if seam_y or seam_x:
                c = rgb(104 + d // 3, 78 + d // 3, 48 + d // 3)
            else:
                grain = (h(x // 2, y, 3) - 8) // 2
                c = rgb(162 + d // 2 + grain, 128 + d // 2 + grain, 82 + d // 3 + grain)
            t[y][x] = c
    return t


def cobblestone():
    t = new_tile()
    # 不规则石块：用 4x4 粗块 + 错缝
    for y in range(T):
        for x in range(T):
            bx = (x + (y // 4) * 3) // 4
            by = y // 4
            b = h(bx, by, 11) - 8
            edge = (y % 4 == 0) or ((x + (y // 4) * 3) % 4 == 0)
            d = h(x, y, 12) - 8
            v = 125 + b * 2 + d // 2 - (34 if edge else 0)
            t[y][x] = rgb(v, v, v + 3)
    return t


def dirt():
    t = new_tile()
    for y in range(T):
        for x in range(T):
            d = h(x, y, 21) - 8
            speck = -20 if h(x, y, 22) < 3 else 0
            t[y][x] = rgb(134 + d + speck, 96 + d // 2 + speck, 67 + d // 2 + speck)
    return t


def grass_top():
    t = new_tile()
    for y in range(T):
        for x in range(T):
            d = h(x, y, 31) - 8
            t[y][x] = rgb(124 + d, 191 + d, 74 + d // 2)
    return t


def grass_side():
    t = new_tile()
    d_tile = dirt()
    for y in range(T):
        for x in range(T):
            edge = 3 + (h(x, 0, 33) % 3)
            if y < edge:
                d = h(x, y, 34) - 8
                t[y][x] = rgb(124 + d, 186 + d, 74 + d // 2)
            else:
                t[y][x] = d_tile[y][x]
    return t


def oak_log_side():
    t = new_tile()
    for y in range(T):
        for x in range(T):
            bark = -28 if (x % 3 == 0) else (16 if (x % 5 == 0) else 0)
            d = h(x, y, 41) - 8
            t[y][x] = rgb(106 + bark + d // 2, 82 + bark + d // 2, 50 + bark + d // 3)
    return t


def oak_log_top():
    t = new_tile()
    for y in range(T):
        for x in range(T):
            dx, dy = x - 7.5, y - 7.5
            r2 = dx * dx + dy * dy
            ring = 16 if ((int(r2) // 5) % 2 == 0) else -16
            d = h(x, y, 45) - 8
            edge = -38 if (x <= 1 or x >= 14 or y <= 1 or y >= 14) else 0
            t[y][x] = rgb(170 + ring + d // 3 + edge, 136 + ring + d // 3 + edge,
                          88 + ring // 2 + d // 3 + edge)
    return t


def stone_bricks():
    t = new_tile()
    for y in range(T):
        off = 4 if ((y // 4) % 2) else 0
        for x in range(T):
            seam = (y % 4 == 0) or ((x + off) % 8 == 0)
            d = h(x, y, 51) - 8
            v = 126 + d // 2 - (38 if seam else 0)
            t[y][x] = rgb(v, v, v + 4)
    return t


def glass():
    t = new_tile()
    for y in range(T):
        for x in range(T):
            edge = (x <= 1 or x >= 14 or y <= 1 or y >= 14)
            glint = (x == 3 + y // 3) or (x == 4 + y // 3)
            if edge:
                t[y][x] = rgb(205, 228, 232)
            elif glint:
                t[y][x] = rgb(232, 248, 252)
            else:
                d = h(x, y, 61) - 8
                t[y][x] = rgb(168 + d, 210 + d, 224 + d)
    return t


def bookshelf():
    t = new_tile()
    cols = [(176, 64, 56), (62, 92, 170), (66, 138, 66), (196, 158, 62), (140, 78, 150), (92, 62, 44)]
    for y in range(T):
        for x in range(T):
            shelf = (y % 8 == 0 or y % 8 == 7 or x < 2 or x > 13)
            if shelf:
                d = h(x, y, 71) - 8
                t[y][x] = rgb(150 + d // 2, 114 + d // 2, 70 + d // 3)
            else:
                c = cols[h(x // 2, y // 8, 72) % len(cols)]
                spine = -24 if (x % 2 == 1) else 0
                band = 30 if (y % 8 == 2) else 0
                t[y][x] = shade(c, spine + band)
    return t


def crafting_top():
    t = new_tile()
    for y in range(T):
        for x in range(T):
            grid = (x in (0, 1, 5, 10, 14, 15) or y in (0, 1, 5, 10, 14, 15))
            d = h(x, y, 81) - 8
            if grid:
                t[y][x] = rgb(92 + d // 3, 62 + d // 3, 36 + d // 3)
            else:
                t[y][x] = rgb(172 + d // 2, 130 + d // 2, 82 + d // 3)
    return t


def wool(base):
    t = new_tile()
    for y in range(T):
        for x in range(T):
            d = h(x, y, 91) - 8
            tuft = 8 if h(x // 2, y // 2, 92) > 11 else 0
            t[y][x] = shade(base, d + tuft)
    return t


# ---------------------------------------------------------------- UI 贴图
def gui_slot(sel=False):
    t = new_tile()
    for y in range(T):
        for x in range(T):
            if x == 0 or y == 0:
                c = (20, 20, 20) if sel else (40, 40, 40)
            elif x == 15 or y == 15:
                c = (255, 255, 255) if sel else (139, 139, 139)
            else:
                c = (56, 56, 56)
            t[y][x] = c
    if sel:
        for i in range(1, 15):
            t[1][i] = (255, 244, 160)
            t[14][i] = (255, 244, 160)
            t[i][1] = (255, 244, 160)
            t[i][14] = (255, 244, 160)
    return t


def gui_button(hover=False):
    t = new_tile()
    for y in range(T):
        for x in range(T):
            if x == 0 or y == 0:
                c = (255, 255, 255)
            elif x == 15 or y == 15:
                c = (60, 60, 60)
            else:
                d = h(x, y, 101) - 8
                v = (162 if hover else 136) + d // 4
                c = rgb(v, v, v + (12 if hover else 0))
            t[y][x] = c
    return t


def gui_panel():
    t = new_tile()
    for y in range(T):
        for x in range(T):
            if x == 0 or y == 0:
                c = (255, 255, 255)
            elif x == 15 or y == 15:
                c = (60, 60, 60)
            else:
                d = h(x, y, 111) - 8
                v = 198 + d // 4
                c = rgb(v, v, v)
            t[y][x] = c
    return t


def gui_hotbar():
    """快捷栏底：MC 经典半透明深灰石板 + 亮边"""
    t = new_tile()
    for y in range(T):
        for x in range(T):
            if x == 0 or y == 0:
                c = (139, 139, 139)
            elif x == 15 or y == 15:
                c = (30, 30, 30)
            else:
                d = h(x, y, 121) - 8
                v = 60 + d // 3
                c = rgb(v, v, v + 4)
            t[y][x] = c
    return t


def gui_switch():
    """房间墙角 2D 切换按钮：MC 草方块 + 白色 '2D' 像素字"""
    t = grass_side()
    # 顶部绿色描边
    for i in range(T):
        t[0][i] = (255, 255, 255)
        t[15][i] = (32, 32, 32)
    # 简单 "2D" 点阵（白）
    glyph = [
        "01110 1110",
        "10001 1001",
        "00010 1001",
        "00100 1001",
        "01000 1001",
        "10000 1001",
        "11111 1110",
    ]
    for gy, row in enumerate(glyph):
        for gx, ch in enumerate(row):
            if ch == '1':
                t[4 + gy][3 + gx] = (255, 255, 255)
    return t


# ---------------------------------------------------------------- 应用物品图标（32 个 MC 风格）
ITEM_PALETTE = [
    (216, 176, 62),   # 金锭
    (200, 208, 216),  # 铁锭
    (58, 214, 208),   # 钻石
    (82, 214, 102),   # 绿宝石
    (176, 118, 66),   # 书
    (186, 154, 92),   # 地图
    (214, 64, 64),    # 红石
    (92, 66, 168),    # 末影珍珠
    (232, 184, 76),   # 火把
    (214, 74, 74),    # 苹果
    (150, 158, 166),  # 镐
    (188, 196, 204),  # 剑
    (156, 112, 62),   # 箱子
    (108, 184, 232),  # 药水
    (136, 86, 56),    # 木斧
    (226, 226, 232),  # 纸
    (118, 198, 86),   # 青草
    (196, 150, 96),   # 面包
    (82, 140, 210),   # 指南针
    (228, 128, 48),   # 熔岩桶
    (152, 92, 196),   # 紫水晶
    (92, 178, 108),   # 叶片
    (212, 212, 212),  # 骨
    (188, 72, 92),    # 皮革
    (74, 116, 188),   # 蓝冰
    (212, 168, 84),   # 沙
    (96, 96, 104),    # 石
    (236, 224, 148),  # 南瓜灯
    (128, 72, 42),    # 原木
    (64, 188, 176),   # 海晶
    (224, 96, 152),   # 粉羊毛
    (120, 120, 128),  # 铁块
]


def item_icon(app_id):
    """MC 物品风格 16x16：深色描边 + 主色渐变 + 高光斜线 + 物品符号"""
    t = new_tile()
    base = ITEM_PALETTE[app_id % len(ITEM_PALETTE)]
    kind = app_id % 4
    for y in range(T):
        for x in range(T):
            # 菱形/方形物品轮廓
            if kind == 0:
                inside = (abs(x - 7.5) + abs(y - 7.5) <= 9.5)   # 菱形（宝石/锭）
            elif kind == 1:
                inside = (2 <= x <= 13 and 2 <= y <= 13)        # 方形（书/地图）
            elif kind == 2:
                inside = (abs(x - 7.5) + abs(y - 7.5) <= 10.5) and (x >= 2)  # 工具
            else:
                inside = (3 <= x <= 12 and 1 <= y <= 14)        # 竖形（剑/火把/药水）
            border = (not inside) or (abs(x - 7.5) + abs(y - 7.5) > 8.5 and kind == 0)
            if border:
                t[y][x] = (46, 40, 34)
            else:
                d = h(x, y, 200 + app_id) - 8
                c = shade(base, d)
                if x == y or x == y + 1:
                    c = shade(c, 44)   # 对角高光
                if kind == 1 and (y == 4 or y == 11):
                    c = shade(c, -32)
                t[y][x] = c
    return t


# ---------------------------------------------------------------- tile 表
def build_tiles():
    """返回 (tile 列表, 名称列表)，顺序必须与 mcpack.h 的 MCP_* 枚举一致"""
    tiles = [
        ("EMPTY",       new_tile()),
        ("OAK_PLANK",   oak_planks()),
        ("COBBLE",      cobblestone()),
        ("GRASS_TOP",   grass_top()),
        ("GRASS_SIDE",  grass_side()),
        ("DIRT",        dirt()),
        ("OAK_LOG_SIDE", oak_log_side()),
        ("OAK_LOG_TOP", oak_log_top()),
        ("STONE_BRICK", stone_bricks()),
        ("GLASS",       glass()),
        ("BOOKSHELF",   bookshelf()),
        ("CRAFTING_TOP", crafting_top()),
        ("RED_WOOL",    wool((176, 46, 38))),
        ("BLUE_WOOL",   wool((60, 68, 170))),
        ("UI_SLOT",     gui_slot(False)),
        ("UI_SLOT_SEL", gui_slot(True)),
        ("UI_BUTTON",   gui_button(False)),
        ("UI_BUTTON_HOVER", gui_button(True)),
        ("UI_PANEL",    gui_panel()),
        ("UI_HOTBAR",   gui_hotbar()),
        ("UI_SWITCH",   gui_switch()),
    ]
    for i in range(32):
        tiles.append(("ITEM_%02d" % i, item_icon(i)))
    return tiles


def main():
    root = os.path.join(os.path.dirname(__file__), "..", "..")
    default_out = os.path.join(root, "SYSTEM", "ESP", "system", "deshab64",
                               "desktop", "textures", "MCPACK.BIN")
    out = sys.argv[1] if len(sys.argv) > 1 else default_out
    tiles = build_tiles()
    with open(out, "wb") as f:
        for name, t in tiles:
            for y in range(T):
                for x in range(T):
                    r, g, b = t[y][x]
                    f.write(struct.pack("<I", 0xFF000000 | (r << 16) | (g << 8) | b))
    print("MCPACK.BIN: %d tiles x %d bytes = %d bytes -> %s" %
          (len(tiles), T * T * 4, len(tiles) * T * T * 4, out))
    print("tile order:", ", ".join(n for n, _ in tiles))


if __name__ == "__main__":
    main()
