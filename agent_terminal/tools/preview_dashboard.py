#!/usr/bin/env python3
"""按 ui_draw.c 的同一套坐标把仪表盘渲染成 PNG，用来自查排版。

和固件用的是同一份字体、同一套数值与同一套配色，
所以图上的位置、裁切、文字大小与屏上应当一致（只差面板本身的色偏）。

用法：python3 tools/preview_dashboard.py [输出png]
"""
import math
import os
import re
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.join(os.path.dirname(__file__), "..")
SANS_PATH = "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"
MONO_PATH = "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf"
# 字号与固件一致：S16 / S24 / S30 / S48 / M16
FONTS = {
    "S16": (SANS_PATH, 16),
    "S24": (SANS_PATH, 24),
    "S30": (SANS_PATH, 30),
    "S48": (SANS_PATH, 48),
    "M16": (MONO_PATH, 16),
}
W = H = 360

SEP_Y1, SEP_Y2, SEP_X = 95, 270, 180

BG_TOP = (13, 17, 23)
BG_BOTTOM = (4, 6, 10)
TEXT = (245, 246, 248)
TEXT2 = (142, 147, 157)
TEXT3 = (84, 90, 100)
BLUE = (10, 132, 255)
AMBER = (255, 159, 10)
GREEN = (48, 209, 88)
RED = (255, 69, 58)
OFF = (72, 74, 80)
TRACK = (28, 33, 42)

fonts = {}
metrics = {}


def get_font(fid):
    if fid not in fonts:
        path, size = FONTS[fid]
        fonts[fid] = ImageFont.truetype(path, size)
    return fonts[fid]


def glyph_info(fid, ch):
    """(x_off, y_off, adv)，与 tools/gen_font.py 同一套算法。"""
    key = (fid, ch)
    if key in metrics:
        return metrics[key]
    path, size = FONTS[fid]
    font = ImageFont.truetype(path, size)
    ascent, descent = font.getmetrics()
    img = Image.new("L", (64, ascent + descent + 8), 0)
    ImageDraw.Draw(img).text((0, ascent), ch, font=font, fill=255, anchor="ls")
    bbox = img.getbbox()
    adv = int(round(font.getlength(ch)))
    if bbox is None:
        info = (0, 0, adv)
    else:
        x0, y0, x1, y1 = bbox
        info = (x0, y0, adv)
    metrics[key] = info
    return info


def text_width(fid, s, tracking=0):
    w = 0
    for ch in s:
        w += glyph_info(fid, ch)[2]
    if len(s) > 1:
        w += tracking * (len(s) - 1)
    return w


def draw_text(layer, fid, x, baseline, s, color, tracking=0):
    """baseline 是文字基线的 y 坐标。"""
    font = get_font(fid)
    pen = x
    for ch in s:
        xo, yo, adv = glyph_info(fid, ch)
        ImageDraw.Draw(layer).text((pen + xo, baseline), ch, font=font, fill=color, anchor="ls")
        pen += adv + tracking
    return pen


def draw_text_center(layer, fid, cx, baseline, s, color, tracking=0):
    draw_text(layer, fid, cx - text_width(fid, s, tracking) // 2, baseline, s, color, tracking)


def glow(base, cx, cy, r, color, peak):
    """柔光：平方衰减的径向加光。"""
    layer = Image.new("RGBA", base.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    steps = 64
    for i in range(steps, 0, -1):
        t = i / steps
        a = int(peak * (1 - t) ** 2)
        rr = r * t
        d.ellipse([cx - rr, cy - rr, cx + rr, cy + rr], fill=color + (a,))
    return Image.alpha_composite(base.convert("RGBA"), layer)


def ring(base, cx, cy, r, color, alpha, thick):
    layer = Image.new("RGBA", base.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    d.ellipse([cx - r - thick / 2, cy - r - thick / 2, cx + r + thick / 2, cy + r + thick / 2],
              outline=color + (alpha,), width=max(1, int(thick)))
    return Image.alpha_composite(base.convert("RGBA"), layer)


def round_rect(base, x, y, w, h, r, color):
    layer = Image.new("RGBA", base.size, (0, 0, 0, 0))
    ImageDraw.Draw(layer).rounded_rectangle([x, y, x + w - 1, y + h - 1], radius=r, fill=color + (255,))
    return Image.alpha_composite(base.convert("RGBA"), layer)


def load_logo():
    src = os.path.join(ROOT, "components", "display", "display_img.c")
    vals = [int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{4})", open(src).read())]
    arr = np.array(vals, dtype=np.uint16)
    r = ((arr >> 11) & 0x1F) << 3
    g = ((arr >> 5) & 0x3F) << 2
    b = (arr & 0x1F) << 3
    rgb = np.stack([r, g, b], axis=1).reshape(H, W, 3)
    return Image.fromarray(rgb.astype(np.uint8))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "/tmp/dash_preview.png"
    temp = float(os.environ.get("TEMP", "24.6"))
    relay1 = os.environ.get("RELAY1", "0") == "1"
    relay2 = os.environ.get("RELAY2", "1") == "1"
    ip = os.environ.get("IP", "--.--.--.--")

    # 竖向渐变底
    img = Image.new("RGB", (W, H))
    for y in range(H):
        t = y / (H - 1)
        c = tuple(int(BG_TOP[i] * (1 - t) + BG_BOTTOM[i] * t) for i in range(3))
        ImageDraw.Draw(img).line([(0, y), (W, y)], fill=c)
    img = img.convert("RGBA")

    # 分区线（极淡白）
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for y in (SEP_Y1, SEP_Y2):
        half = int(math.sqrt(max(0, 180 * 180 - (y - 179.5) ** 2)))
        d.line([(180 - half, y), (180 + half, y)], fill=(255, 255, 255, 22))
    d.line([(SEP_X, SEP_Y1), (SEP_X, H - 1)], fill=(255, 255, 255, 22))
    img = Image.alpha_composite(img, layer)

    # 区域 1：「日期 时间」一行 → 状态灯 + IP
    date = os.environ.get("DATE", "2026-12-04")
    time = os.environ.get("TIME", "14:20:34")
    online = os.environ.get("ONLINE", "1") == "1"
    brand = os.environ.get("BRAND", "MiniMax")

    DATE_Y, TRACKING, DATE_GAP = 62, 1, 8
    date_w = text_width("S16", date, TRACKING)
    time_w = text_width("S24", time, 0)
    dx = 180 - (date_w + DATE_GAP + time_w) // 2
    draw_text(img, "S16", dx, DATE_Y, date, TEXT2, TRACKING)
    draw_text(img, "S24", dx + date_w + DATE_GAP, DATE_Y, time, TEXT, 0)

    DOT_R, DOT_GAP, DOT_DROP = 5, 10, 6
    ip_w = text_width("M16", ip, 1)
    x0 = 180 - (DOT_R * 2 + DOT_GAP + ip_w) // 2
    dot_cx, dot_cy = x0 + DOT_R, 94 - DOT_DROP
    if online:
        img = glow(img, dot_cx, dot_cy, 13, GREEN, 90)
    ImageDraw.Draw(img).ellipse([dot_cx - DOT_R, dot_cy - DOT_R, dot_cx + DOT_R, dot_cy + DOT_R],
                                fill=GREEN if online else RED)
    draw_text(img, "M16", x0 + DOT_R * 2 + DOT_GAP, 94, ip, TEXT3 if ip.startswith("--") else BLUE, 1)

    # 区域 2：logo
    img = glow(img, 90, 166, 108, BLUE, 30)
    logo = load_logo().resize((108, 108), Image.LANCZOS)
    mask = Image.new("L", (108, 108), 0)
    ImageDraw.Draw(mask).ellipse([0, 0, 107, 107], fill=255)
    disc = Image.new("RGBA", (108, 108), (0, 0, 0, 0))
    disc.paste(logo, (0, 0), mask)
    disc.putalpha(Image.eval(disc.getchannel("A"), lambda a: a))
    img.alpha_composite(disc, (90 - 54, 166 - 54))
    img = ring(img, 90, 166, 57, BLUE, 120, 1.6)
    draw_text_center(img, "S16", 90, 249, brand, TEXT2, 3)

    # 区域 3：温度
    img = glow(img, 270, 152, 92, AMBER, 26)
    draw_text_center(img, "S16", 270, 119, "TEMP", TEXT2, 2)
    num = "%.1f" % temp
    num_w = text_width("S48", num)
    unit_w = text_width("S16", "°C")
    x0 = 270 - (num_w + 6 + unit_w) // 2
    draw_text(img, "S48", x0, 180, num, TEXT)
    draw_text(img, "S16", x0 + num_w + 6, 180, "°C", AMBER)
    img = round_rect(img, 205, 212, 130, 5, 2, TRACK)
    fill_w = int(130 * min(max(temp / 50.0, 0), 1))
    if fill_w > 0:
        img = round_rect(img, 205, 212, fill_w, 5, 2, AMBER)

    # 区域 4/5：继电器
    for cx, idx, on in ((112, 1, relay1), (248, 2, relay2)):
        draw_text_center(img, "S16", cx, 281, "RELAY %d" % idx, TEXT2, 3)
        state = "ON" if on else "OFF"
        w = text_width("S30", state)
        tx = cx - w // 2
        dot_x, dot_y = tx - 16, 306
        if on:
            img = glow(img, dot_x, dot_y, 13, GREEN, 90)
        ImageDraw.Draw(img).ellipse([dot_x - 5, dot_y - 5, dot_x + 5, dot_y + 5],
                                    fill=GREEN if on else OFF)
        draw_text(img, "S30", tx, 316, state, GREEN if on else OFF)

    # 屏幕内缘细环
    img = ring(img, 179.5, 179.5, 178, (255, 255, 255), 26, 1.6)

    # 圆外填黑
    d = ImageDraw.Draw(img)
    for y in range(H):
        half = int(math.sqrt(max(0, 180 * 180 - (y - 179.5) ** 2)))
        d.line([(0, y), (179 - half, y)], fill=(0, 0, 0, 255))
        d.line([(180 + half, y), (W - 1, y)], fill=(0, 0, 0, 255))

    img.convert("RGB").save(out)
    print("wrote", out)


if __name__ == "__main__":
    main()
