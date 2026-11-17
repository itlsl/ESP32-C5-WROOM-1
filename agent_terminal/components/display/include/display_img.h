/**
 * @file display_img.h
 * @brief 内嵌的显示图（RGB565，360×360）—— 小智 AI 官方 logo，铺满整个圆屏。
 *
 * 来源：https://xiaozhi.me/home-favicon.svg（官方矢量图），
 * 经 cairosvg 渲染成位图后裁成圆形（模组是圆形屏），再转成 RGB565。
 *
 * 360×360×2B = 259200 字节 < C5 的 SPI 单笔上限 262143，所以能**一笔发完**，
 * 零错位（分笔会在每笔边界错 1 像素，画面就偏）。代价是刷屏瞬间要 253KB SRAM，
 * 用完立刻释放，常驻堆不受影响。
 */
#pragma once

#include <stdint.h>

#define DISPLAY_IMG_WIDTH  360
#define DISPLAY_IMG_HEIGHT 360

extern const uint16_t s_display_img[DISPLAY_IMG_WIDTH * DISPLAY_IMG_HEIGHT];
