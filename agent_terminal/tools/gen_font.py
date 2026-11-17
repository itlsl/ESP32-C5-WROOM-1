#!/usr/bin/env python3
"""生成 UI 点阵字体（components/ui/ui_font.c 与 include/ui_font.h）。

两套字：
- SANS：Liberation Sans（Helvetica 系，做标签/状态文字，干净接近 SF Pro 的观感）
- MONO：Noto Sans Mono（做 IP 与温度数字，等宽，像仪器读数）

渲染 ASCII 32~126 加 '°'，1bit/像素打包。字形带 x_off/y_off/advance，
绘制时按整数倍放大，标签还可以额外加字距（tracking）。

用法：python3 tools/gen_font.py
"""
import os

from PIL import Image, ImageDraw, ImageFont

OUT_DIR = os.path.join(os.path.dirname(__file__), "..", "components", "ui")
SIZE = 16
CHARS = [chr(c) for c in range(32, 127)] + ["°"]  # ° 放在索引 95

FONTS = {
    "sans": "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "mono": "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",
}


def build(path):
    """渲染一套字体，返回 (字形表, 位图, 单元格高, 基线行)。"""
    font = ImageFont.truetype(path, SIZE)
    ascent, descent = font.getmetrics()
    cell_h = ascent + descent

    glyphs = []
    bits = bytearray()

    for ch in CHARS:
        img = Image.new("L", (64, cell_h + 8), 0)
        ImageDraw.Draw(img).text((0, ascent), ch, font=font, fill=255, anchor="ls")
        bbox = img.getbbox()
        adv = int(round(font.getlength(ch)))

        if bbox is None:  # 空格
            glyphs.append((0, 0, 0, 0, 0, adv, len(bits)))
            continue

        x0, y0, x1, y1 = bbox
        w, h = x1 - x0, y1 - y0
        row_bytes = (w + 7) // 8
        start = len(bits)
        for row in range(h):
            for byte in range(row_bytes):
                val = 0
                for bit in range(8):
                    px = x0 + byte * 8 + bit
                    if px < x1 and img.getpixel((px, y0 + row)) > 110:
                        val |= 0x80 >> bit
                bits.append(val)
        glyphs.append((w, h, x0, y0, row_bytes, adv, start))

    return glyphs, bits, cell_h, ascent


def main():
    os.makedirs(OUT_DIR, exist_ok=True)

    c_lines = [
        "/**",
        " * @file ui_font.c",
        " * @brief UI 点阵字体（由 tools/gen_font.py 生成，勿手改）。",
        " *",
        " * SANS：Liberation Sans Regular（标签/状态）",
        " * MONO：Noto Sans Mono Regular（IP/温度数字）",
        " * 字符集 ASCII 32~126 + '°'，1bit/像素打包。",
        " */",
        '#include "ui_font.h"',
        "",
    ]
    header = [
        "/**",
        " * @file ui_font.h",
        " * @brief UI 点阵字体：两套字形表 + 位图（由 tools/gen_font.py 生成）。",
        " */",
        "#pragma once",
        "",
        "#include <stdint.h>",
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "",
        "/** 字形数量：ASCII 32~126（95 个）+ '°'（1 个）。 */",
        "#define UI_FONT_GLYPH_COUNT 96",
        "",
        "/** '°' 的字形索引。 */",
        "#define UI_FONT_DEGREE_INDEX 95",
        "",
        "/** 字体选择。 */",
        "typedef enum {",
        "    UI_FONT_SANS = 0, /*!< 无衬线：标签、状态文字 */",
        "    UI_FONT_MONO = 1, /*!< 等宽：IP、温度数字 */",
        "} ui_font_id_t;",
        "",
        "/**",
        " * @brief 单个字形。",
        " */",
        "typedef struct {",
        "    uint16_t bit_off; /*!< 位图在位图数组中的字节偏移 */",
        "    uint8_t w;        /*!< 位图宽（像素） */",
        "    uint8_t h;        /*!< 位图高（像素） */",
        "    int8_t x_off;     /*!< 相对笔位的左偏移 */",
        "    int8_t y_off;     /*!< 相对单元格顶部的上偏移 */",
        "    uint8_t adv;      /*!< 前进宽度（像素） */",
        "} ui_glyph_t;",
        "",
    ]

    for name, path in FONTS.items():
        glyphs, bits, cell_h, baseline = build(path)
        header += [
            "/** %s 字体的单元格高度与基线行。 */" % name.upper(),
            "#define UI_FONT_%s_CELL_H %d" % (name.upper(), cell_h),
            "#define UI_FONT_%s_BASELINE %d" % (name.upper(), baseline),
            "",
        ]
        c_lines.append("const ui_glyph_t ui_font_%s[UI_FONT_GLYPH_COUNT] = {" % name)
        for i, (w, h, xo, yo, rb, adv, off) in enumerate(glyphs):
            ch = CHARS[i]
            disp = ch if ch != " " else "SP"
            c_lines.append(
                "    {0x%04X, %2d, %2d, %3d, %3d, %2d}, /* %3d '%s' */"
                % (off, w, h, xo, yo, adv, i, disp)
            )
        c_lines.append("};")
        c_lines.append("")
        c_lines.append("const uint8_t ui_font_%s_bits[] = {" % name)
        for i in range(0, len(bits), 16):
            chunk = bits[i : i + 16]
            c_lines.append("    " + " ".join("0x%02X," % b for b in chunk))
        c_lines.append("};")
        c_lines.append("")
        print("%s: %d glyphs, %d bytes bitmap, cell_h=%d baseline=%d" % (name, len(glyphs), len(bits), cell_h, baseline))

    header += [
        "extern const ui_glyph_t ui_font_sans[UI_FONT_GLYPH_COUNT];",
        "extern const uint8_t ui_font_sans_bits[];",
        "extern const ui_glyph_t ui_font_mono[UI_FONT_GLYPH_COUNT];",
        "extern const uint8_t ui_font_mono_bits[];",
        "",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
    ]

    with open(os.path.join(OUT_DIR, "ui_font.c"), "w", encoding="utf-8") as f:
        f.write("\n".join(c_lines))
    with open(os.path.join(OUT_DIR, "include", "ui_font.h"), "w", encoding="utf-8") as f:
        f.write("\n".join(header))
    print("wrote", OUT_DIR)


if __name__ == "__main__":
    main()
