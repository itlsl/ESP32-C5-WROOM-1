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
 * 轮播节奏：
 * - 终端仪表盘页显示 10 秒，其中温度每 3 秒刷新一次
 * - 小智全屏页显示 3 秒
 * - 两页循环
 */
esp_err_t ui_start(void);

#ifdef __cplusplus
}
#endif
