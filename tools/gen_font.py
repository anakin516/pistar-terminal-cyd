#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""
Pi-Star OS 仪表盘 - 中文点阵字库生成器
---------------------------------------------------------------
自动扫描 src/ 与 include/ 下所有 .cpp/.h 中实际用到的汉字与全角标点，
用 Windows 微软雅黑 (msyh.ttc) 渲染成 8bpp 抗锯齿灰度点阵，输出到 src/fonts/。

用法:
    python tools/gen_font.py                 # 生成全部字号
    python tools/gen_font.py --sizes 12 16 20

依赖: pillow
---------------------------------------------------------------

抗锯齿说明 (V0.6.2)
---------------------------------------------------------------
早期版本用 4bpp (16 级 alpha) + 对比度硬化曲线 (gamma 0.72, floor/ceil 截断),
在 2.8 寸 240x320 小屏上表现为: 文字边缘出现成片的灰色像素点、12px 汉字糊成一团。
原因是硬化把中间覆盖率非线性推高到接近不透明, 抗锯齿从"渐变"退化成"离散点",
叠加 16 级量化后台阶感肉眼可见。

现在改为:
  * 8bpp (256 级 alpha), 覆盖率原样保留, 不做任何截断与 gamma 变换
  * 字体由粗体 (msyhbd) 换成常规体 (msyh), 小字号下笔画不再粘连
常规体与粗体的 ASCII 大写墨迹上下沿完全一致, 因此布局的垂直居中常量无需调整。
"""
import argparse
import os
import sys
from collections import OrderedDict

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    print("[错误] 需要 Pillow: python -m pip install pillow")
    sys.exit(1)

# ---------------------------------------------------------------- 配置
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC_DIRS = [os.path.join(ROOT, "src"), os.path.join(ROOT, "include")]
OUT_DIR = os.path.join(ROOT, "src", "fonts")
FONT_PATH = r"C:\Windows\Fonts\msyh.ttc"
FONT_INDEX = 0
ASCII_RANGE = range(0x20, 0x7F)

# 界面里可能用到、但源码中不一定出现的补充字符 (例如界面固定文案)
EXTRA = (
    "0123456789"
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "abcdefghijklmnopqrstuvwxyz"
    "·—…、。，；：？！“”‘’（）《》【】"
    "±°%‰→←↑↓√×÷"
    "兆赫瓦分贝毫秒时秒分安培欧姆"
)


def collect_chars():
    """扫描源码收集用到的非 ASCII 字符"""
    chars = OrderedDict()
    for d in SRC_DIRS:
        if not os.path.isdir(d):
            continue
        for dirpath, _dirs, files in os.walk(d):
            for fn in files:
                if not fn.endswith((".cpp", ".h", ".hpp", ".c")):
                    continue
                path = os.path.join(dirpath, fn)
                try:
                    with open(path, "r", encoding="utf-8") as fp:
                        text = fp.read()
                except UnicodeDecodeError:
                    continue
                for ch in text:
                    # 所有非 ASCII 字符都要收录: °(00B0) ·(00B7) ±(00B1) ×(00D7) 等码点 < 0x2000,
                    # 之前只收 > 0x2000 导致 "50.5°C" / "A · B" 缺字、间距错位
                    if ord(ch) >= 0x80 and ch not in chars:
                        chars[ch] = True
    for ch in EXTRA:
        if ord(ch) >= 0x80 and ch not in chars:
            chars[ch] = True
    out = sorted(chars.keys())
    print("[扫描] 源码中使用到的汉字/全角符号: %d 个" % len(out))
    return out


def render_glyph(font, ch):
    """返回 (bitmap_bytes, w, h, xoff, yoff, adv)

    位图为 8bpp 灰度 (alpha 0..255), 每像素 1 字节, 行内无填充。
    覆盖率由 FreeType 抗锯齿直接给出, 不做截断/gamma 变换,
    配合 UI 侧的 alpha 混合即可得到平滑的文字边缘。
    """
    try:
        bbox = font.getbbox(ch)
        adv = int(round(font.getlength(ch)))
    except Exception:
        return None
    x0, y0, x1, y1 = bbox
    w = x1 - x0
    h = y1 - y0
    if w <= 0 or h <= 0:
        # 空格等无像素字符
        return (b"", 0, 0, x0, y0, adv)
    img = Image.new("L", (w, h), 0)
    draw = ImageDraw.Draw(img)
    # 用灰度渲染得到抗锯齿覆盖率
    draw.text((-x0, -y0), ch, font=font, fill=255)
    return (img.tobytes(), w, h, x0, y0, adv)


def build(size, chars, ascii_only=False):
    font = ImageFont.truetype(FONT_PATH, size, index=FONT_INDEX)
    glyphs = []
    blob = bytearray()
    cps = list(ASCII_RANGE) if ascii_only else (list(ASCII_RANGE) + [ord(c) for c in chars])
    for cp in cps:
        ch = chr(cp)
        r = render_glyph(font, ch)
        if r is None:
            continue
        bits, w, h, x0, y0, adv = r
        off = len(blob)
        blob += bits
        glyphs.append((cp, off, len(bits), w, h, x0, y0, adv))
    return glyphs, bytes(blob)


def write_font(size, glyphs, blob):
    os.makedirs(OUT_DIR, exist_ok=True)
    hdr = os.path.join(OUT_DIR, "font%d.h" % size)
    src = os.path.join(OUT_DIR, "font%d.c" % size)

    # 字形结构体 (所有字号共用)。注意: 4bpp 点阵区超过 64KB, 偏移必须用 32 位,
    # 之前用 uint16_t 导致偏移回绕, 屏幕文字全部错乱。
    common = os.path.join(OUT_DIR, "ui_glyph.h")
    with open(common, "w", encoding="utf-8") as fp:
            fp.write("/* 自动生成, 请勿手工修改 —— 由 tools/gen_font.py 生成 */\n")
            fp.write("#pragma once\n#include <stdint.h>\n\n")
            fp.write("typedef struct {\n"
                     "    uint16_t cp;      /* Unicode 码点 */\n"
                     "    uint32_t off;     /* 点阵在位图区中的偏移 (位图区超过 64KB) */\n"
                     "    uint16_t len;     /* 点阵字节长度 */\n"
                     "    uint8_t  w;       /* 点阵宽 */\n"
                     "    uint8_t  h;       /* 点阵高 */\n"
                     "    int8_t   xoff;    /* 相对绘制原点的 X 偏移 */\n"
                     "    int8_t   yoff;    /* 相对行顶的 Y 偏移 */\n"
                     "    uint8_t  adv;     /* 前进宽度 */\n"
                     "} ui_glyph_t;\n")

    with open(hdr, "w", encoding="utf-8") as fp:
        fp.write("/* 自动生成, 请勿手工修改 —— 由 tools/gen_font.py 生成 */\n")
        fp.write("#pragma once\n#include <stdint.h>\n#include \"ui_glyph.h\"\n\n")
        fp.write("#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n")
        fp.write("extern const ui_glyph_t ui_font%d_glyphs[];\n" % size)
        fp.write("extern const uint8_t  ui_font%d_bits[];\n" % size)
        fp.write("extern const uint16_t ui_font%d_glyph_count;\n\n" % size)
        fp.write("#ifdef __cplusplus\n}\n#endif\n")

    with open(src, "w", encoding="utf-8") as fp:
        fp.write("/* 自动生成, 请勿手工修改 —— 由 tools/gen_font.py 生成 */\n")
        fp.write('#include "font%d.h"\n\n' % size)
        fp.write("const uint8_t ui_font%d_bits[] = {\n" % size)
        for i in range(0, len(blob), 16):
            chunk = blob[i:i + 16]
            fp.write("    " + ", ".join("0x%02X" % b for b in chunk) + ",\n")
        if not blob:
            fp.write("    0x00,\n")
        fp.write("};\n\n")
        fp.write("const ui_glyph_t ui_font%d_glyphs[] = {\n" % size)
        for (cp, off, ln, w, h, x0, y0, adv) in glyphs:
            fp.write("    {0x%04X, %d, %d, %d, %d, %d, %d, %d},\n"
                     % (cp, off, ln, w, h, x0, y0, adv))
        fp.write("};\n\n")
        fp.write("const uint16_t ui_font%d_glyph_count = %d;\n" % (size, len(glyphs)))
    total = len(blob) + len(glyphs) * 16
    print("[输出] %s  字形 %d  点阵 %d 字节  合计约 %d 字节"
          % (os.path.basename(src), len(glyphs), len(blob), total))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sizes", nargs="*", type=int, default=[12, 16, 20, 28])
    args = ap.parse_args()

    if not os.path.exists(FONT_PATH):
        print("[错误] 找不到字体: %s" % FONT_PATH)
        sys.exit(1)

    chars = collect_chars()
    for size in args.sizes:
        # 28px 仅用于大号数字时钟 (纯 ASCII), 只生成 ASCII,
        # 控制 Flash 占用与编译时间。中文标题请用 20px (FONT_TITLE)。
        glyphs, blob = build(size, chars, ascii_only=(size >= 28))
        write_font(size, glyphs, blob)


if __name__ == "__main__":
    main()
