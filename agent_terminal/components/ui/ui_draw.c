/**
 * @file ui_draw.c
 * @brief 圆形屏幕仪表盘的合成。
 *
 * 布局按开发者画的构图（圆形屏幕界面构图.png）：
 *
 *        ┌──────────────┐
 *        │  1  网络/IP  │
 *   ┌────┴──────┬───────┴────┐
 *   │ 2 小智logo │  3 实时温度 │
 *   ├───────────┼─────────────┤
 *   │ 4 继电器1 │  5 继电器2  │
 *   └───────────┴─────────────┘
 *
 * 风格：深色渐变底 + 两处柔光 + 细体大字 + 宽字距小标签 + 极淡分隔线，
 * 所有像素最后按圆裁剪，圆外填黑。
 */
#include "ui_draw.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "display.h"
#include "ui_font.h"

#define FB_W DISPLAY_WIDTH
#define FB_H DISPLAY_HEIGHT

/* 圆心取 179.5：360 像素的方阵内切圆，圆外一圈是黑边 */
#define FB_CX 179.5f
#define FB_CY 179.5f
#define FB_R 180.0f

/* 分区线 */
#define SEP_Y1 95  /* 上区 / 中区 */
#define SEP_Y2 270 /* 中区 / 下区 */
#define SEP_X 180 /* 左 / 右 */

/* 24 位颜色转 RGB565 */
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

/* 配色：接近 Apple 深色界面的做法 —— 底色近黑、只有一种强调色 */
#define C_BG_TOP RGB565(13, 17, 23)
#define C_BG_BOTTOM RGB565(4, 6, 10)
#define C_TEXT RGB565(245, 246, 248)
#define C_TEXT2 RGB565(142, 147, 157)
#define C_TEXT3 RGB565(84, 90, 100)
#define C_BLUE RGB565(10, 132, 255)
#define C_AMBER RGB565(255, 159, 10)
#define C_GREEN RGB565(48, 209, 88)
#define C_RED RGB565(255, 69, 58)
#define C_OFF RGB565(72, 74, 80)
#define C_TRACK RGB565(28, 33, 42)

/* 区域 1 第一行「日期 时间」：基线 y=62 —— 时间用 S24（ascent 22），字顶在 y=40，
 * 该行圆内可用 226px，这一行实占 191px；离下面 IP 行（字顶 y=76）留 14px。 */
#define UI_NET_DATE_Y 62
#define UI_NET_TRACKING 1
#define UI_NET_DATE_GAP 8

/* 区域 2 自绘 logo 的眼睛：竖椭圆，rx=7（宽）ry=15（高），
 * 左右各离圆心 17 像素、整体上移 6 像素。 */
#define UI_LOGO_EYE_RX 7
#define UI_LOGO_EYE_RY 15
#define UI_LOGO_EYE_DX 17
#define UI_LOGO_EYE_Y 160

/* IP 前状态灯的尺寸：半径 5（和继电器状态点一样大），与 IP 间距 10 像素，
 * 圆心比文字基线高 6 像素 —— 对齐等宽字体大写字母的视觉中线。 */
#define UI_NET_DOT_R 5
#define UI_NET_DOT_GAP 10
#define UI_NET_DOT_DROP 6

/* 当前合成窗口（屏幕坐标，左闭右开）。
 *
 * UI 不再持有一整帧 259KB 缓冲，而是每次只往一块 40 行的带缓冲里画。
 * 所有绘制原语都经过 fb_put / fb_blend，这两个函数负责把窗口外的像素丢掉、
 * 并把屏幕行号换算成带内行号 —— 其余绘制代码完全不用改。
 */
static int s_band_y0;
static int s_band_y1 = FB_H;

/* ---------------------------------------------------------------- 面板像素格式 */

/**
 * @brief RGB565 → 面板实际要的字节序。
 *
 * ST77916 的 MADCTL 带了 BGR 位（st77916_init.c 的 0x36 = 0xA8），面板按 BGR
 * 顺序解释像素；驱动又按 big-endian 发字节 —— 两个一叠，固件按 RGB565 发的
 * 颜色到屏幕上就错位了。
 *
 * 2026-12-04 实测对账：固件发的蓝 (10,132,255)=0x043F 屏幕上显示成绿色，
 * 发的绿 (48,209,88)=0x368B 显示成玫红 —— 都与「先换成 BGR565、再交换高低字节」
 * 的换算结果完全吻合（0x043F→0x3F04→(32,224,56)；0x368B→0x8B36→(176,100,136)）。
 *
 * 所以绘制层内部一律保持 RGB565 语义，只在进出带缓冲时转换。
 */
static inline uint16_t to_panel(uint16_t rgb)
{
    uint16_t bgr = (uint16_t)(((rgb & 0x001F) << 11) | (rgb & 0x07E0) | ((rgb >> 11) & 0x001F));
    return (uint16_t)((bgr << 8) | (bgr >> 8));
}

/** 面板字节序 → RGB565（to_panel 的逆）。 */
static inline uint16_t from_panel(uint16_t px)
{
    uint16_t bgr = (uint16_t)((px << 8) | (px >> 8));
    return (uint16_t)(((bgr & 0x001F) << 11) | (bgr & 0x07E0) | ((bgr >> 11) & 0x001F));
}

/* ---------------------------------------------------------------- 混色 */

static inline uint8_t r5(uint16_t c) { return (uint8_t)((c >> 11) & 0x1F); }
static inline uint8_t g6(uint16_t c) { return (uint8_t)((c >> 5) & 0x3F); }
static inline uint8_t b5(uint16_t c) { return (uint8_t)(c & 0x1F); }

/**
 * @brief 8 位通道混色（a=255 全取 src，a=0 全留 dst）。
 *
 * 用 (v + 128 + (v >> 8)) >> 8 代替除 255 —— C5 没有 FPU，
 * 逐像素的除法/浮点在这里非常慢，这一层每帧要跑几十万次。
 */
static inline uint8_t mix8(uint8_t dst, uint8_t src, uint32_t a)
{
    uint32_t v = (uint32_t)src * a + (uint32_t)dst * (255 - a);
    return (uint8_t)((v + 128 + (v >> 8)) >> 8);
}

/**
 * @brief 把 src 按 alpha（0~255）混到 fb 的一个像素上。
 *
 * RGB565 没有 alpha 通道，只能在 8 位空间里混：拆成 5/6/5 位再插值。
 */
static void fb_blend(uint16_t *fb, int x, int y, uint16_t src, uint8_t alpha)
{
    if (alpha == 0 || x < 0 || x >= FB_W || y < s_band_y0 || y >= s_band_y1) {
        return;
    }
    uint16_t *p = &fb[(y - s_band_y0) * FB_W + x];
    if (alpha >= 255) {
        *p = to_panel(src);
        return;
    }
    uint16_t dst = from_panel(*p);
    uint8_t nr = mix8((uint8_t)(r5(dst) * 8), (uint8_t)(r5(src) * 8), alpha);
    uint8_t ng = mix8((uint8_t)(g6(dst) * 4), (uint8_t)(g6(src) * 4), alpha);
    uint8_t nb = mix8((uint8_t)(b5(dst) * 8), (uint8_t)(b5(src) * 8), alpha);
    *p = to_panel(RGB565(nr >> 3, ng >> 2, nb >> 3));
}

/** 两个 RGB565 之间线性插值。 */
static uint16_t color_mix(uint16_t a, uint16_t b, uint32_t t)
{
    uint8_t nr = mix8((uint8_t)(r5(a) * 8), (uint8_t)(r5(b) * 8), t);
    uint8_t ng = mix8((uint8_t)(g6(a) * 4), (uint8_t)(g6(b) * 4), t);
    uint8_t nb = mix8((uint8_t)(b5(a) * 8), (uint8_t)(b5(b) * 8), t);
    return RGB565(nr >> 3, ng >> 2, nb >> 3);
}

static inline void fb_put(uint16_t *fb, int x, int y, uint16_t c)
{
    if (x >= 0 && x < FB_W && y >= s_band_y0 && y < s_band_y1) {
        fb[(y - s_band_y0) * FB_W + x] = to_panel(c);
    }
}

/* ---------------------------------------------------------------- 形状 */

/** 圆在第 y 行的半弦长（水平方向从圆心算起的最大距离）。 */
static int chord_half(int y)
{
    float dy = (float)y - FB_CY;
    float d = FB_R * FB_R - dy * dy;
    if (d <= 0.0f) {
        return 0;
    }
    return (int)sqrtf(d);
}

/** 整数平方根（牛顿迭代，够用即可）。 */
static int isqrt(int v)
{
    if (v <= 0) {
        return 0;
    }
    int r = v;
    int x = (r + 1) / 2;
    while (x < r) {
        r = x;
        x = (r + v / r) / 2;
    }
    return r;
}

/**
 * @brief 圆角矩形（带抗锯齿边缘）。
 *
 * 用有符号距离算覆盖率：像素到圆角边界的距离 < 0.5 的部分算实。
 */
static void fb_round_rect(uint16_t *fb, int x0, int y0, int w, int h, int r, uint16_t color, uint8_t alpha)
{
    int x1 = x0 + w - 1;
    int y1 = y0 + h - 1;
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            int dx = 0;
            int dy = 0;
            if (x < x0 + r) {
                dx = x0 + r - x;
            } else if (x > x1 - r) {
                dx = x - (x1 - r);
            }
            if (y < y0 + r) {
                dy = y0 + r - y;
            } else if (y > y1 - r) {
                dy = y - (y1 - r);
            }
            int d2 = dx * dx + dy * dy;
            int rr = r * r;
            if (d2 >= rr) {
                /* 角外：按到圆心的距离做一次简单过渡 */
                int dist = isqrt(d2) - r;
                if (dist >= 1) {
                    continue;
                }
            }
            fb_blend(fb, x, y, color, alpha);
        }
    }
}

/**
 * @brief 柔光：在 (cx,cy) 周围画一团半径平方衰减的光。
 */
/**
 * @brief 柔光：在 (cx,cy) 周围画一团半径平方衰减的光。
 *
 * ★ 每一行只算圆与该行的交点，**不遍历整块方形** —— 原来是对 (2r)² 个像素
 * 逐个判 d² < r² 再算除法，窗口外的算完就丢。改成逐行求半弦长后，
 * 半径 108 的柔光从 46656 次迭代降到 3.6 万次、且没有一次是浪费的。
 *
 * ★ **只遍历本带覆盖的行**：分区刷屏时每带都要调一遍柔光，不裁的话
 * 36 带就是 36 遍整屏柔光。眨眼只刷 4 带，裁完开销直接降到 1/9。
 */
static void fb_glow(uint16_t *fb, int cx, int cy, int r, uint16_t color, uint8_t peak)
{
    int r2 = r * r;
    uint32_t r4 = (uint32_t)r2 * r2;

    int y_lo = (cy - r > s_band_y0) ? cy - r : s_band_y0;
    int y_hi = (cy + r < s_band_y1 - 1) ? cy + r : s_band_y1 - 1;

    for (int y = y_lo; y <= y_hi; y++) {
        int dy = y - cy;
        int d = r2 - dy * dy;
        if (d < 0) {
            continue;
        }
        int half = isqrt(d);
        for (int x = cx - half; x <= cx + half; x++) {
            int dx = x - cx;
            /* 衰减 = (1 - d²/r²)² = (r² - d²)² / r⁴ */
            uint32_t t = (uint32_t)(r2 - (dx * dx + dy * dy));
            fb_blend(fb, x, y, color, (uint8_t)(peak * ((t * t) / r4)));
        }
    }
}

/**
 * @brief 圆环（用于 logo 描边与屏幕内缘）。
 *
 * 逐行求圆与该行的交点（经典描边圆）：每行只算一次平方根，
 * 比逐像素算距离快两个数量级 —— C5 没有 FPU，浮点很贵。
 * 同样只遍历本带覆盖的行（见 fb_glow 的说明）。
 */
static void fb_ring(uint16_t *fb, float cx, float cy, float r, uint16_t color, uint8_t alpha, float thick)
{
    int r2 = (int)(r * r);
    int t = (int)thick;

    int y_lo = (int)(cy - r - thick);
    int y_hi = (int)(cy + r + thick);
    if (y_lo < s_band_y0) {
        y_lo = s_band_y0;
    }
    if (y_hi > s_band_y1 - 1) {
        y_hi = s_band_y1 - 1;
    }

    for (int y = y_lo; y <= y_hi; y++) {
        int dy = (int)((float)y - cy);
        int d = r2 - dy * dy;
        if (d < 0) {
            continue;
        }
        int dx = isqrt(d);
        for (int k = -t; k <= t; k++) {
            fb_blend(fb, (int)cx - dx + k, y, color, alpha);
            fb_blend(fb, (int)cx + dx + k, y, color, alpha);
        }
    }
}

/* ---------------------------------------------------------------- 文字 */

static const ui_glyph_t *font_glyphs(ui_font_id_t font)
{
    switch (font) {
    case UI_FONT_S24:
        return ui_font_s24;
    case UI_FONT_S30:
        return ui_font_s30;
    case UI_FONT_S48:
        return ui_font_s48;
    case UI_FONT_M16:
        return ui_font_m16;
    default:
        return ui_font_s16;
    }
}

static const uint8_t *font_bits(ui_font_id_t font)
{
    switch (font) {
    case UI_FONT_S24:
        return ui_font_s24_bits;
    case UI_FONT_S30:
        return ui_font_s30_bits;
    case UI_FONT_S48:
        return ui_font_s48_bits;
    case UI_FONT_M16:
        return ui_font_m16_bits;
    default:
        return ui_font_s16_bits;
    }
}

static int font_ascent(ui_font_id_t font)
{
    switch (font) {
    case UI_FONT_S24:
        return UI_FONT_S24_ASCENT;
    case UI_FONT_S30:
        return UI_FONT_S30_ASCENT;
    case UI_FONT_S48:
        return UI_FONT_S48_ASCENT;
    case UI_FONT_M16:
        return UI_FONT_M16_ASCENT;
    default:
        return UI_FONT_S16_ASCENT;
    }
}

static int glyph_index(unsigned char ch)
{
    if (ch >= 32 && ch <= 126) {
        return ch - 32;
    }
    if (ch == 0xB0) { /* '°' */
        return UI_FONT_DEGREE_INDEX;
    }
    return -1;
}

/** 文本的像素宽度（tracking 是每个字符之间额外加的像素）。 */
static int text_width(ui_font_id_t font, const char *s, int tracking)
{
    int w = 0;
    int n = 0;
    for (; *s; s++) {
        int idx = glyph_index((unsigned char)*s);
        if (idx < 0) {
            w += 4;
        } else {
            w += font_glyphs(font)[idx].adv;
        }
        n++;
    }
    if (n > 1) {
        w += tracking * (n - 1);
    }
    return w;
}

/**
 * @brief 画一行文字。
 *
 * @param baseline 文字基线的 y 坐标（数字/字母就坐在这条线上）
 * @param tracking 字符之间的额外间距（像素）
 */
static void fb_text(uint16_t *fb, ui_font_id_t font, int x, int baseline, const char *s, uint16_t color,
                    int tracking)
{
    const ui_glyph_t *glyphs = font_glyphs(font);
    const uint8_t *bits = font_bits(font);
    int top = baseline - font_ascent(font);
    int pen = x;

    for (; *s; s++) {
        int idx = glyph_index((unsigned char)*s);
        if (idx < 0) {
            pen += 4;
            continue;
        }
        const ui_glyph_t *g = &glyphs[idx];
        int row_bytes = (g->w + 7) / 8;
        for (int row = 0; row < g->h; row++) {
            const uint8_t *row_bits = &bits[g->bit_off + row * row_bytes];
            for (int col = 0; col < g->w; col++) {
                if (!(row_bits[col >> 3] & (0x80 >> (col & 7)))) {
                    continue;
                }
                fb_put(fb, pen + g->x_off + col, top + g->y_off + row, color);
            }
        }
        pen += g->adv + tracking;
    }
}

/** 以 cx 为中心画一行文字。 */
static void fb_text_center(uint16_t *fb, ui_font_id_t font, int cx, int baseline, const char *s, uint16_t color,
                           int tracking)
{
    fb_text(fb, font, cx - text_width(font, s, tracking) / 2, baseline, s, color, tracking);
}

/* ---------------------------------------------------------------- 分区 */

/** 实心圆点（状态指示灯用）。 */
static void fb_dot(uint16_t *fb, int cx, int cy, int r, uint16_t color)
{
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy <= r * r) {
                fb_put(fb, cx + dx, cy + dy, color);
            }
        }
    }
}

/**
 * @brief 实心椭圆（rx < ry 就是竖着的）。
 *
 * 判定 (dx/rx)² + (dy/ry)² ≤ 1，两边同乘 rx²·ry² 免掉除法 ——
 * C5 没有 FPU，这里一圈圈跑像素，除法能省就省。
 */
static void fb_ellipse(uint16_t *fb, int cx, int cy, int rx, int ry, uint16_t color)
{
    int rxx = rx * rx;
    int ryy = ry * ry;
    int limit = rxx * ryy;
    for (int dy = -ry; dy <= ry; dy++) {
        for (int dx = -rx; dx <= rx; dx++) {
            if (dx * dx * ryy + dy * dy * rxx <= limit) {
                fb_put(fb, cx + dx, cy + dy, color);
            }
        }
    }
}

static void draw_network(uint16_t *fb, const ui_state_t *st)
{
    /* 区域 1 两行：「年月日 时分秒」挤成一行 → 状态灯 + IP。
       同一行里日期用 S16 暗灰、时间用 S24 亮白 —— 字号与颜色一起分主次。 */
    int date_w = text_width(UI_FONT_S16, st->date_text, UI_NET_TRACKING);
    int time_w = text_width(UI_FONT_S24, st->time_text, 0);
    int x0 = 180 - (date_w + UI_NET_DATE_GAP + time_w) / 2;
    fb_text(fb, UI_FONT_S16, x0, UI_NET_DATE_Y, st->date_text, C_TEXT2, UI_NET_TRACKING);
    fb_text(fb, UI_FONT_S24, x0 + date_w + UI_NET_DATE_GAP, UI_NET_DATE_Y, st->time_text, C_TEXT, 0);

    /* IP 前面挂一个状态灯：绿 = 连上外网，红 = 没连上。
       两者合成一组后整体居中，而不是 IP 自己居中。 */
    const char *ip = st->has_ip ? st->ip : "--.--.--.--";
    int ip_w = text_width(UI_FONT_M16, ip, 1);
    int total = UI_NET_DOT_R * 2 + UI_NET_DOT_GAP + ip_w;
    int x1 = 180 - total / 2;

    int dot_cx = x1 + UI_NET_DOT_R;
    int dot_cy = 94 - UI_NET_DOT_DROP; /* 圆点对齐大写字母的视觉中线 */
    if (st->wifi_connected) {
        fb_glow(fb, dot_cx, dot_cy, 13, C_GREEN, 90);
    }
    fb_dot(fb, dot_cx, dot_cy, UI_NET_DOT_R, st->wifi_connected ? C_GREEN : C_RED);

    fb_text(fb, UI_FONT_M16, x1 + UI_NET_DOT_R * 2 + UI_NET_DOT_GAP, 94, ip, st->has_ip ? C_BLUE : C_TEXT3, 1);
}

/**
 * @brief 区域 2：自绘的小机器人脸 —— 蓝色圆环 + 两只竖椭圆眼睛。
 *
 * 圆心 (90,166)、半径 52；眼睛竖着（rx=7, ry=15），左右各偏 17 像素，
 * 稍微上移 6 像素，让脸看起来有点「抬头」。
 *
 * 眼睛高度由 `st->eye_ry` 决定 —— UI 任务眨眼时把它逐帧改小，
 * 画出来的就是「睁 → 闭 → 睁」。
 *
 * **眼睛颜色跟着任务栏的状态走**（`st->eye_color`）：
 *   - 白：任务栏里没有任务（闲着）
 *   - 绿：有任务，而且没有互相打架的
 *   - 红：有任务，而且有两条在抢同一个硬件、还要相反的值
 */
static void draw_logo(uint16_t *fb, const ui_state_t *st)
{
    int ry = (st->eye_ry > 0) ? st->eye_ry : UI_LOGO_EYE_RY;
    uint16_t eye = C_TEXT; /* 白：没有任务 */
    if (st->eye_color == UI_EYE_GREEN) {
        eye = C_GREEN;
    } else if (st->eye_color == UI_EYE_RED) {
        eye = C_RED;
    }

    fb_glow(fb, 90, 166, 108, C_BLUE, 30);
    fb_ring(fb, 90.0f, 166.0f, 52.0f, C_BLUE, 255, 1.6f);
    fb_ellipse(fb, 90 - UI_LOGO_EYE_DX, UI_LOGO_EYE_Y, UI_LOGO_EYE_RX, ry, eye);
    fb_ellipse(fb, 90 + UI_LOGO_EYE_DX, UI_LOGO_EYE_Y, UI_LOGO_EYE_RX, ry, eye);
    /* logo 下面显示当前模型的品牌名（MiniMax / DeepSeek / GLM / Kimi …） */
    fb_text_center(fb, UI_FONT_S16, 90, 249, st->brand, C_TEXT2, 3);
}

static void draw_temperature(uint16_t *fb, const ui_state_t *st)
{
    fb_glow(fb, 270, 152, 92, C_AMBER, 26);

    fb_text_center(fb, UI_FONT_S16, 270, 119, "TEMP", C_TEXT2, 2);

    char num[16];
    if (st->temp_valid) {
        snprintf(num, sizeof(num), "%.1f", (double)st->temperature);
    } else {
        snprintf(num, sizeof(num), "--");
    }

    /* 大号数字居中，单位用小字贴着同一条基线（没有读数就不画单位） */
    int num_w = text_width(UI_FONT_S48, num, 0);
    int unit_w = st->temp_valid ? text_width(UI_FONT_S16, "\xB0" "C", 0) : 0;
    int x0 = 270 - (num_w + 6 + unit_w) / 2;

    fb_text(fb, UI_FONT_S48, x0, 180, num, C_TEXT, 0);
    if (st->temp_valid) {
        fb_text(fb, UI_FONT_S16, x0 + num_w + 6, 180, "\xB0" "C", C_AMBER, 0);
    }

    /* 量程条：0~50℃ 映射到 130 像素 */
    const int bar_x = 205;
    const int bar_w = 130;
    fb_round_rect(fb, bar_x, 212, bar_w, 5, 2, C_TRACK, 255);
    float ratio = st->temp_valid ? (st->temperature - 0.0f) / 50.0f : 0.0f;
    if (ratio < 0.0f) {
        ratio = 0.0f;
    }
    if (ratio > 1.0f) {
        ratio = 1.0f;
    }
    int fill_w = (int)(bar_w * ratio);
    if (fill_w > 0) {
        fb_round_rect(fb, bar_x, 212, fill_w, 5, 2, C_AMBER, 255);
    }
}

static void draw_relay(uint16_t *fb, int cx, int index, bool on)
{
    char label[10];
    snprintf(label, sizeof(label), "RELAY %d", index);
    fb_text_center(fb, UI_FONT_S16, cx, 281, label, C_TEXT2, 3);

    const char *state = on ? "ON" : "OFF";
    int w = text_width(UI_FONT_S30, state, 0);
    int tx = cx - w / 2;

    /* 状态点 + 文字 */
    int dot_x = tx - 16;
    int dot_y = 306;
    if (on) {
        fb_glow(fb, dot_x, dot_y, 13, C_GREEN, 90);
    }
    for (int dy = -5; dy <= 5; dy++) {
        for (int dx = -5; dx <= 5; dx++) {
            if (dx * dx + dy * dy <= 25) {
                fb_put(fb, dot_x + dx, dot_y + dy, on ? C_GREEN : C_OFF);
            }
        }
    }
    fb_text(fb, UI_FONT_S30, tx, 316, state, on ? C_GREEN : C_OFF, 0);
}

void ui_draw_dashboard_band(uint16_t *fb, const ui_state_t *st, int y0, int rows)
{
    s_band_y0 = y0;
    s_band_y1 = y0 + rows;

    /* 底色：上深下更深的竖向渐变（只填本带） */
    for (int y = s_band_y0; y < s_band_y1; y++) {
        uint16_t c = color_mix(C_BG_TOP, C_BG_BOTTOM, (uint32_t)(y * 255 / (FB_H - 1)));
        uint16_t panel_c = to_panel(c);
        uint16_t *row = &fb[(y - s_band_y0) * FB_W];
        for (int x = 0; x < FB_W; x++) {
            row[x] = panel_c;
        }
    }

    /* 分区线：极淡的白，只留一点点结构感 */
    for (int y = SEP_Y1; y <= SEP_Y1; y++) {
        int half = chord_half(y);
        for (int x = 180 - half; x <= 180 + half; x++) {
            fb_blend(fb, x, y, 0xFFFF, 22);
        }
    }
    for (int y = SEP_Y2; y <= SEP_Y2; y++) {
        int half = chord_half(y);
        for (int x = 180 - half; x <= 180 + half; x++) {
            fb_blend(fb, x, y, 0xFFFF, 22);
        }
    }
    for (int y = SEP_Y1; y < FB_H; y++) {
        fb_blend(fb, SEP_X, y, 0xFFFF, 22);
    }

    draw_network(fb, st);
    draw_logo(fb, st);
    draw_temperature(fb, st);
    draw_relay(fb, 112, 1, st->relay_on[0]);
    draw_relay(fb, 248, 2, st->relay_on[1]);

    /* 屏幕内缘的一圈细环，像设备边框 */
    fb_ring(fb, FB_CX, FB_CY, 178.0f, 0xFFFF, 26, 1.6f);

    /* 圆外填黑（只填本带） */
    for (int y = s_band_y0; y < s_band_y1; y++) {
        int half = chord_half(y);
        int x0 = 180 - half;
        int x1 = 180 + half;
        uint16_t *row = &fb[(y - s_band_y0) * FB_W];
        for (int x = 0; x < x0; x++) {
            row[x] = 0;
        }
        for (int x = x1 + 1; x < FB_W; x++) {
            row[x] = 0;
        }
    }
}
