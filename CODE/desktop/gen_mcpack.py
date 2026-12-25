# -*- coding: utf-8 -*-
"""gen_mcpack.py — 从 Mojang 官方客户端提取原版材质 → MCPACK.BIN

严禁程序化仿画：所有 tile 与 UI sprite 像素都来自官方 Minecraft Java 1.20.1
client.jar（先校验官方 SHA-1）。像素编码为小端 u32 0xAARRGGBB，alpha 原样保留，
供 mcpack.c 做整数 alpha 混合（不引入浮点）。

用法：
    python3 gen_mcpack.py [输出路径] [--client-jar client.jar] [--no-download]

默认输出：SYSTEM/ESP/system/deshab64/desktop/textures/MCPACK.BIN
默认缓存：.build_tmp/mc-1.20.1-client.jar（缺失时从 piston-data.mojang.com 下载并校验）
"""
import argparse
import hashlib
import io
import os
import struct
import sys
import urllib.request
import zipfile

from PIL import Image

MC_VERSION = "1.20.1"
CLIENT_SHA1 = "0c3ec587af28e5a785c0b4a7b8a30f9a8f78f838"
CLIENT_URL = (
    "https://piston-data.mojang.com/v1/objects/"
    + CLIENT_SHA1 + "/client.jar"
)
T = 16

TEX_BLOCK = "assets/minecraft/textures/block/"
TEX_ITEM = "assets/minecraft/textures/item/"
GUI_WIDGETS = "assets/minecraft/textures/gui/widgets.png"
GUI_ICONS = "assets/minecraft/textures/gui/icons.png"
GUI_GENERIC54 = "assets/minecraft/textures/gui/container/generic_54.png"

# 与 mcpack.h 的 MCP_* 枚举严格同序；0..52 保持既有索引，53 为追加的工作台侧面。
BLOCK_TILES = [
    "oak_planks.png",          # 1 MCP_OAK_PLANK (0 为 EMPTY)
    "cobblestone.png",         # 2 MCP_COBBLE
    "grass_block_top.png",     # 3 MCP_GRASS_TOP
    "grass_block_side.png",    # 4 MCP_GRASS_SIDE
    "dirt.png",               # 5 MCP_DIRT
    "oak_log.png",             # 6 MCP_OAK_LOG_SIDE
    "oak_log_top.png",         # 7 MCP_OAK_LOG_TOP
    "stone_bricks.png",        # 8 MCP_STONE_BRICK
    "glass.png",               # 9 MCP_GLASS
    "bookshelf.png",           # 10 MCP_BOOKSHELF
    "crafting_table_top.png",  # 11 MCP_CRAFTING_TOP
    "red_wool.png",            # 12 MCP_RED_WOOL
    "blue_wool.png",           # 13 MCP_BLUE_WOOL
]
# 14..20 保留旧枚举槽位，像素同样取自官方贴图（3D hotbar 不再使用这些槽位）
LEGACY_UI_TILES = [
    (GUI_GENERIC54, 8, 18, 16, 16),    # 14 MCP_UI_SLOT
    (GUI_GENERIC54, 8, 18, 16, 16),    # 15 MCP_UI_SLOT_SEL
    (GUI_WIDGETS, 92, 71, 16, 16),     # 16 MCP_UI_BUTTON (正常按钮中心切片)
    (GUI_WIDGETS, 92, 91, 16, 16),     # 17 MCP_UI_BUTTON_HOVER (悬停按钮中心切片)
    (GUI_GENERIC54, 8, 1, 16, 16),     # 18 MCP_UI_PANEL
    (GUI_WIDGETS, 0, 0, 16, 16),       # 19 MCP_UI_HOTBAR (兼容占位，不再平铺底栏)
    "emerald_block.png",         # 20 MCP_UI_SWITCH (原版绿宝石块作墙角切换方块)
]

# 32 个原版 16x16 物品贴图（compass/clock 为官方动画第 0 帧原图）
ITEM_SPRITES = [
    "apple.png", "golden_apple.png", "bread.png", "cooked_beef.png",
    "book.png", "writable_book.png", "written_book.png", "paper.png",
    "map.png", "compass_00.png", "clock_00.png", "shears.png",
    "iron_pickaxe.png", "diamond_pickaxe.png", "diamond_sword.png", "bow.png",
    "arrow.png", "lantern.png", "lead.png", "name_tag.png",
    "ender_pearl.png", "diamond.png", "emerald.png", "gold_ingot.png",
    "iron_ingot.png", "amethyst_shard.png", "redstone.png", "lava_bucket.png",
    "water_bucket.png", "bucket.png", "flint_and_steel.png", "wooden_axe.png",
]

# 追加的非方形原版 UI sprite（顺序与 mcpack.h MCP_UI_SPR_* 一致）：
# (源文件, x, y, w, h)
UI_SPRITES = [
    (GUI_WIDGETS, 0, 0, 182, 22),    # MCP_UI_SPR_HOTBAR：原版 9 格快捷栏底 182x22
    (GUI_WIDGETS, 0, 22, 24, 24),    # MCP_UI_SPR_HOTBAR_SEL：原版选中框 24x24
    (GUI_ICONS, 0, 0, 15, 15),       # MCP_UI_SPR_CROSSHAIR：原版十字准星 15x15
    (GUI_WIDGETS, 0, 66, 200, 20),   # MCP_UI_SPR_BUTTON：正常按钮 200x20
    (GUI_WIDGETS, 0, 86, 200, 20),   # MCP_UI_SPR_BUTTON_HOVER：悬停按钮 200x20
]


def rgba_u32_pixels(im):
    if im.mode != "RGBA":
        im = im.convert("RGBA")
    out = bytearray()
    for r, g, b, a in im.getdata():
        out += struct.pack("<I", (a << 24) | (r << 16) | (g << 8) | b)
    return out


def load_jar(client_jar, allow_download):
    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    cache = os.path.join(repo_root, ".build_tmp", "mc-" + MC_VERSION + "-client.jar")
    path = os.path.abspath(client_jar) if client_jar else cache
    if not os.path.isfile(path):
        if not allow_download or client_jar:
            raise RuntimeError(
                "官方 client.jar 不存在: %s。请用 --client-jar 指定 MC %s client.jar，"
                "或去掉 --no-download 让脚本从 Mojang 官方 CDN 下载。" % (path, MC_VERSION)
            )
        os.makedirs(os.path.dirname(cache), exist_ok=True)
        tmp = cache + ".part"
        print("[mcpack] downloading official client.jar from Mojang CDN...", file=sys.stderr)
        try:
            with urllib.request.urlopen(CLIENT_URL, timeout=60) as resp, open(tmp, "wb") as f:
                while True:
                    chunk = resp.read(1024 * 1024)
                    if not chunk:
                        break
                    f.write(chunk)
            os.replace(tmp, cache)
        finally:
            if os.path.exists(tmp):
                os.remove(tmp)
        path = cache
    with open(path, "rb") as f:
        data = f.read()
    digest = hashlib.sha1(data).hexdigest()
    if digest != CLIENT_SHA1:
        raise RuntimeError(
            "client.jar SHA-1 校验失败: %s (got %s, expect official MC %s %s)。拒绝用非官方素材生成。" %
            (path, digest, MC_VERSION, CLIENT_SHA1)
        )
    return zipfile.ZipFile(io.BytesIO(data)), digest


def main():
    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    default_out = os.path.join(repo_root, "SYSTEM", "ESP", "system", "deshab64",
                               "desktop", "textures", "MCPACK.BIN")
    ap = argparse.ArgumentParser(description="Extract vanilla MC %s textures into MCPACK.BIN" % MC_VERSION)
    ap.add_argument("output", nargs="?", default=default_out, help="输出 MCPACK.BIN 路径")
    ap.add_argument("--client-jar", help="本地官方 MC %s client.jar 路径" % MC_VERSION)
    ap.add_argument("--no-download", action="store_true", help="缓存不存在时不联网下载")
    args = ap.parse_args()

    zf, sha1 = load_jar(args.client_jar, not args.no_download)
    cache = {}

    def sheet(name):
        if name not in cache:
            cache[name] = Image.open(io.BytesIO(zf.read(name))).convert("RGBA")
        return cache[name]

    def tile_16(src_name):
        im = sheet(TEX_BLOCK + src_name)
        if im.size != (16, 16):
            raise RuntimeError("原版贴图尺寸不是 16x16: %s %s" % (src_name, im.size))
        return im.crop((0, 0, 16, 16))

    out = bytearray()
    out += rgba_u32_pixels(Image.new("RGBA", (T, T), (0, 0, 0, 255)))  # MCP_EMPTY = 0
    for name in BLOCK_TILES:
        out += rgba_u32_pixels(tile_16(name))
    for entry in LEGACY_UI_TILES:
        if isinstance(entry, str):
            im = tile_16(entry)
        else:
            name, x, y, w, h = entry
            im = sheet(name).crop((x, y, x + w, y + h))
            if im.size != (16, 16):
                raise RuntimeError("UI tile 尺寸异常: %s" % (entry,))
        out += rgba_u32_pixels(im)
    for item_name in ITEM_SPRITES:
        im = sheet(TEX_ITEM + item_name)
        if im.size != (16, 16):
            raise RuntimeError("原版物品贴图尺寸不是 16x16: %s %s" % (item_name, im.size))
        out += rgba_u32_pixels(im)
    out += rgba_u32_pixels(tile_16("crafting_table_side.png"))  # 53 MCP_CRAFTING_SIDE

    tile_count = len(BLOCK_TILES) + 1 + len(LEGACY_UI_TILES) + len(ITEM_SPRITES) + 1
    assert tile_count == 54, tile_count
    for name, x, y, w, h in UI_SPRITES:
        im = sheet(name).crop((x, y, x + w, y + h))
        if im.size != (w, h):
            raise RuntimeError("原版 UI sprite 尺寸异常: %s" % name)
        out += rgba_u32_pixels(im)

    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, "wb") as f:
        f.write(out)
    print("MCPACK.BIN: MC %s official sha1=%s, %d tiles + 5 UI sprites, %d bytes -> %s" %
          (MC_VERSION, sha1, tile_count, len(out), args.output))


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print("gen_mcpack.py ERROR: %s" % exc, file=sys.stderr)
        sys.exit(1)
