/**
 * @file ui.h
 * @brief 终端 UI：圆形屏幕上的 5 分区仪表盘，与小智页轮播。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动 UI 任务（内部建 FreeRTOS 任务，屏幕从此由 UI 独占）。
 *
 * 节奏：
 * - 仪表盘**常驻**，整帧每秒重画一次（秒数要连续走）
 * - 眨眼插播在两次整帧之间，只重画眼睛那几带
 * - 2026-12-04 起去掉了整屏小智页轮播，logo 缩小后固定在仪表盘的左上区
 */
esp_err_t ui_start(void);

#ifdef __cplusplus
}
#endif
