# -*- coding: utf-8 -*-
"""gen_textures.py — 桌面纹理资产转换（PNG/webP → 裸 RGBA 字节流）

输入（SYSTEM/ESP/system/deshab64/desktop/textures/，FAT32 ESP 分区根下的路径）：
    back.webp         用户启动背景（缩放为 889×500）
    startMenuLogo.png 开始按钮/顶栏 logo（缩放为 216×210，带 alpha）

输出（同目录）：
    back.rgba         889×500×4
    startMenuLogo.rgba 216×210×4
    bootlogo.rgba     预加载资产（从仓库现有 logo C 数组提取，自动识别数组前缀）

注意：
  - 纹理位于 SYSTEM/ESP/system/...（不是旧的 SYSTEM/system/...）。
  - 历史路径 CODE/dsk/logo_data.c 在本仓库已不存在；按候选顺序找现有 logo C 文件，
    或传 --logo-c 指定。数组前缀自动匹配 <prefix>_w / <prefix>_h / <prefix>_rgba。
  - 不能用 PIL 直接 save(".rgba")——扩展名被 SgiImagePlugin 认领（512B 头）。
"""
import argparse
import os
import re
import sys

try:
    from PIL import Image
except ImportError:
    print("PIL required: pip install pillow", file=sys.stderr)
    sys.exit(1)

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
TEX_DIR = os.path.join(ROOT, "SYSTEM", "ESP", "system", "deshab64", "desktop", "textures")
LOGO_CANDIDATES = [
    os.path.join(ROOT, "CODE", "DKM", "session", "machmagic_logo_data.c"),
    os.path.join(ROOT, "CODE", "login", "ohmylogo_data.c"),
    os.path.join(ROOT, "CODE", "dsk", "logo_data.c"),
]

ASSETS = [
    ("back.webp",         "back.rgba",          889, 500),
    ("startMenuLogo.png", "startMenuLogo.rgba", 216, 210),
]


def save_raw(im, name, w, h, tex_dir):
    if im.size != (w, h):
        im = im.resize((w, h), Image.LANCZOS)
    data = im.convert("RGBA").tobytes()
    out = os.path.join(tex_dir, name)
    with open(out, "wb") as f:
        f.write(data)
    print("%s: %dx%d %d bytes" % (name, w, h, len(data)))


def extract_bootlogo(logo_c, tex_dir):
    """从 logo C 数组自动识别 <prefix>_w/h/rgba 并导出原始 RGBA 字节流。"""
    path = logo_c
    if not path:
        path = next((p for p in LOGO_CANDIDATES if os.path.isfile(p)), None)
    if not path or not os.path.isfile(path):
        print("skip bootlogo.rgba: no logo C source found (use --logo-c to specify)", file=sys.stderr)
        return False
    src = open(path, "r", encoding="utf-8", errors="replace").read()
    m = re.search(r"([A-Za-z_][A-Za-z0-9_]*)_w\s*=\s*(\d+)\s*;", src)
    if not m:
        print("logo C: no <prefix>_w declaration in %s" % path, file=sys.stderr)
        return False
    prefix = m.group(1)
    mh = re.search(r"\b" + re.escape(prefix) + r"_h\s*=\s*(\d+)\s*;", src)
    body = re.search(r"\b" + re.escape(prefix) + r"_rgba\s*\[\s*\]\s*=\s*\{(.*?)\}\s*;",
                     src, re.S)
    if not mh or not body:
        print("logo C: missing %s_h or %s_rgba" % (prefix, prefix), file=sys.stderr)
        return False
    w, h = int(m.group(2)), int(mh.group(1))
    vals = [int(v, 0) for v in re.findall(r"0x[0-9a-fA-F]+|\b\d+\b", body.group(1))]
    expect = w * h * 4
    if len(vals) < expect:
        print("logo C: %d bytes < expect %d" % (len(vals), expect), file=sys.stderr)
        return False
    out = os.path.join(tex_dir, "bootlogo.rgba")
    with open(out, "wb") as f:
        f.write(bytes(vals[:expect]))
    print("bootlogo.rgba: %dx%d %d bytes (prefix=%s, from %s)" % (w, h, expect, prefix, path))
    return True


def main():
    ap = argparse.ArgumentParser(description="Generate desktop .rgba textures into SYSTEM/ESP")
    ap.add_argument("--tex-dir", default=TEX_DIR, help="纹理目录（默认 %(default)s）")
    ap.add_argument("--logo-c", default=None, help="可选：指定包含 logo RGBA 数组的 C 文件")
    args = ap.parse_args()

    os.makedirs(args.tex_dir, exist_ok=True)
    for src_name, out_name, w, h in ASSETS:
        src = os.path.join(args.tex_dir, src_name)
        if not os.path.exists(src):
            print("skip missing:", src_name)
            continue
        save_raw(Image.open(src), out_name, w, h, args.tex_dir)
    extract_bootlogo(args.logo_c, args.tex_dir)


if __name__ == "__main__":
    main()
