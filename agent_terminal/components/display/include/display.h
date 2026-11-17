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

/**
 * 显示屏分辨率。
 *
 * 模组规格书写的是 360×360，但驱动 IC 是 ST77916，其显存行宽只有 320 —— 按 360 宽写
 * 显存时列地址越界回绕，每一行都会向右错位固定距离，画面被斜切成一条斜带
 * （照片上表现为红蓝斜条 + 棋盘格整体歪斜）。所以实际按 320×320 画。
 */
#define DISPLAY_WIDTH 320
#define DISPLAY_HEIGHT 320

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

/**
 * @brief 临时排查用：周期性重测各信号线对地 / 线间是否短路。
 *
 * 每几秒跑一轮，配合硬件操作（按压 FPC 座、插拔排线）实时观察读数变化。
 */
esp_err_t display_start_pin_diag(void);

/**
 * @brief 临时排查用：轮流试 8 种 MADCTL 方向组合，每种停 4 秒并刷定位图。
 *
 * 配合录像使用，用来判断画面有没有旋转、镜像、偏移。
 */
esp_err_t display_start_orientation_scan(void);

#ifdef __cplusplus
}
#endif
