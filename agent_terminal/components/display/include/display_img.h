/**
 * @file display_img.h
 * @brief 内嵌的显示图（RGB565，360×360）—— 小智 AI 官方 logo。
 *
 * 来源：https://xiaozhi.me/home-favicon.svg（官方矢量图），
 * 经 cairosvg 渲染成位图后裁成圆形（模组是圆形屏），再转成 RGB565。
 */
#pragma once

#include <stdint.h>

#define DISPLAY_IMG_WIDTH  360
#define DISPLAY_IMG_HEIGHT 360

extern const uint16_t s_display_img[DISPLAY_IMG_WIDTH * DISPLAY_IMG_HEIGHT];
