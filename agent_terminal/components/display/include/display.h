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
 * 模组 NT150XV-C16-01 是 360×360 圆形屏。屏厂官方初始化序列
 * （hardware/屏幕资料1.txt）里的地址窗口按 0~359 补齐，与此一致。
 */
#define DISPLAY_WIDTH 360
#define DISPLAY_HEIGHT 360

/** 初始化显示屏：SPI 总线、面板驱动、背光。 */
esp_err_t display_init(void);

/** 开关背光（与板载 LED 共用同一路信号）。 */
esp_err_t display_backlight_set(bool on);

/**
 * @brief 把内嵌小智图的第 y 行起、rows 行拷进调用方的缓冲（不刷屏）。
 */
esp_err_t display_copy_logo_band(int y, int rows, uint16_t *dst);

/**
 * @brief 刷一条横向分区（第 y 行起、rows 行）。
 *
 * 返回时这一笔 DMA 已经结束，调用方可以立刻复用 pixels 指向的缓冲。
 * 供 UI 用「分区合成 + 分区刷」替代常驻整帧缓冲。
 */
esp_err_t display_push_band(int y, int rows, const uint16_t *pixels);

#ifdef __cplusplus
}
#endif
