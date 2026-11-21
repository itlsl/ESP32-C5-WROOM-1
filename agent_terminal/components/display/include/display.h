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

/** 把内嵌的显示图（RGB565 360×360）刷到屏幕上。 */
esp_err_t display_draw_image(void);

/**
 * @brief 把调用方合成好的一整帧刷到屏幕上。
 *
 * @param frame 360×360 RGB565 紧凑排列的像素，必须放在内部 SRAM。
 *
 * 整帧 259200 字节 < C5 的 SPI 单笔上限，所以一笔发完、无笔边界错位。
 * 缓冲由调用方分配与释放。
 */
esp_err_t display_push_frame(const uint16_t *frame);

/**
 * @brief 把内嵌的小智图拷进调用方的缓冲（不刷屏）。
 *
 * @param dst 目标缓冲，至少 360×360 个 uint16_t
 */
esp_err_t display_copy_logo(uint16_t *dst);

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
