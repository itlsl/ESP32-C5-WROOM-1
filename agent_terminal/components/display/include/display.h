/**
 * @file display.h
 * @brief 显示屏接口。屏幕模组尚未到货，先固化接口，背光已可用。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 显示屏分辨率（1.5 寸 IPS，ST7789 系列的常见规格；到货后按实际屏修改）。 */
#define DISPLAY_WIDTH 240
#define DISPLAY_HEIGHT 240

/** 初始化显示屏（当前仅准备背光与复位脚，面板驱动待到货后接入）。 */
esp_err_t display_init(void);

/** 开关背光。 */
esp_err_t display_backlight_set(bool on);

/** 刷一帧 RGB565 像素数据。面板驱动未接入时返回 ESP_ERR_NOT_SUPPORTED。 */
esp_err_t display_draw(const uint16_t *pixels, size_t pixel_count);

#ifdef __cplusplus
}
#endif
