/**
 * @file ui_font.h
 * @brief UI 点阵字体：按字号单独渲染的位图（由 tools/gen_font.py 生成）。
 *
 * 字号：
 * - S12：无衬线 12px：极小字（熊耳朵里的数字）（12px）
 * - S16：无衬线 16px：标签、小字（16px）
 * - S24：无衬线 24px：日期时间（24px）
 * - S30：无衬线 30px：状态大字（30px）
 * - S48：无衬线 48px：温度大数字（48px）
 * - M16：等宽 16px：IP 地址（16px）
 *
 * 每种字号都是单独渲染的位图，**不做整数倍放大** —— 放大字形会发虚。
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 字形数量：ASCII 32~126（95 个）+ '°'（1 个）。 */
#define UI_FONT_GLYPH_COUNT 96

/** '°' 的字形索引。 */
#define UI_FONT_DEGREE_INDEX 95

/** 字体选择。 */
typedef enum {
    UI_FONT_S12 = 0, /*!< 无衬线 12px：极小字（熊耳朵里的数字） */
    UI_FONT_S16 = 1, /*!< 无衬线 16px：标签、小字 */
    UI_FONT_S24 = 2, /*!< 无衬线 24px：日期时间 */
    UI_FONT_S30 = 3, /*!< 无衬线 30px：状态大字 */
    UI_FONT_S48 = 4, /*!< 无衬线 48px：温度大数字 */
    UI_FONT_M16 = 5, /*!< 等宽 16px：IP 地址 */
} ui_font_id_t;

/**
 * @brief 单个字形。
 */
typedef struct {
    uint16_t bit_off; /*!< 位图在位图数组中的字节偏移 */
    uint8_t w;        /*!< 位图宽（像素） */
    uint8_t h;        /*!< 位图高（像素） */
    int8_t x_off;     /*!< 相对笔位的左偏移 */
    int8_t y_off;     /*!< 相对单元格顶部的上偏移 */
    uint8_t adv;      /*!< 前进宽度（像素） */
} ui_glyph_t;

/** 各字号的基线位置（相对单元格顶部）与单元格高度。 */
#define UI_FONT_S12_ASCENT 11
#define UI_FONT_S12_CELL_H 14
#define UI_FONT_S16_ASCENT 15
#define UI_FONT_S16_CELL_H 19
#define UI_FONT_S24_ASCENT 22
#define UI_FONT_S24_CELL_H 28
#define UI_FONT_S30_ASCENT 28
#define UI_FONT_S30_CELL_H 35
#define UI_FONT_S48_ASCENT 44
#define UI_FONT_S48_CELL_H 55
#define UI_FONT_M16_ASCENT 18
#define UI_FONT_M16_CELL_H 23

extern const ui_glyph_t ui_font_s12[UI_FONT_GLYPH_COUNT];
extern const uint8_t ui_font_s12_bits[];
extern const ui_glyph_t ui_font_s16[UI_FONT_GLYPH_COUNT];
extern const uint8_t ui_font_s16_bits[];
extern const ui_glyph_t ui_font_s24[UI_FONT_GLYPH_COUNT];
extern const uint8_t ui_font_s24_bits[];
extern const ui_glyph_t ui_font_s30[UI_FONT_GLYPH_COUNT];
extern const uint8_t ui_font_s30_bits[];
extern const ui_glyph_t ui_font_s48[UI_FONT_GLYPH_COUNT];
extern const uint8_t ui_font_s48_bits[];
extern const ui_glyph_t ui_font_m16[UI_FONT_GLYPH_COUNT];
extern const uint8_t ui_font_m16_bits[];

#ifdef __cplusplus
}
#endif
