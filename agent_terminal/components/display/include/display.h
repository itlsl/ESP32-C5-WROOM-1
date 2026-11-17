/**
 * @file display.h
 * @brief 显示屏接口。ST77916 面板（360×360，QSPI 接口）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 显示屏分辨率（ST77916，360×360）。 */
#define DISPLAY_WIDTH 360
#define DISPLAY_HEIGHT 360

/** 初始化显示屏：SPI 总线、面板驱动、背光。 */
esp_err_t display_init(void);

/** 开关背光（与板载 LED 共用同一路信号）。 */
esp_err_t display_backlight_set(bool on);

/**
 * @brief 用纯色填充一个矩形区域。
 *
 * @param x,y 左上角坐标
 * @param w,h 宽高（像素）
 * @param color RGB565 颜色值
 */
esp_err_t display_fill_rect(int x, int y, int w, int h, uint16_t color);

/** 用纯色填充整屏。 */
esp_err_t display_fill_screen(uint16_t color);

/**
 * @brief 把一段像素数据画到屏幕上。
 *
 * @param x,y 左上角坐标
 * @param w,h 宽高（像素）
 * @param pixels 紧凑排列的 RGB565 像素，共 w×h 个
 */
esp_err_t display_draw_area(int x, int y, int w, int h, const uint16_t *pixels);

/** 刷一张自检测试图（色条 + 棋盘格 + 灰阶），用于点亮验证。 */
esp_err_t display_draw_test_pattern(void);

/** 临时排查用：轮流尝试各种接口接法（QSPI 排列 / 4 线 SPI），每种保持几秒并刷测试图。 */
void display_start_interface_sweep(void);

#ifdef __cplusplus
}
#endif
