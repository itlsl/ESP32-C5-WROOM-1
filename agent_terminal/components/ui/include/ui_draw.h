/**
 * @file ui_draw.h
 * @brief 圆形屏幕仪表盘的合成（纯绘制，不碰硬件、不取状态）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 仪表盘要显示的一屏状态。
 */
typedef struct {
    bool wifi_connected;  /*!< WiFi 是否已连上 */
    bool has_ip;          /*!< 是否拿到了 IP */
    char ip[16];          /*!< 本地 IP 文本，没拿到时是 "--.--.--.--" */
    float temperature;    /*!< 温度（摄氏度） */
    bool relay_on[2];     /*!< 两路继电器通断 */
} ui_state_t;

/**
 * @brief 把仪表盘合成进一块 360×360 的 RGB565 帧缓冲。
 *
 * @param fb 帧缓冲，长度 360×360
 * @param st 要显示的状态
 */
void ui_draw_dashboard(uint16_t *fb, const ui_state_t *st);

#ifdef __cplusplus
}
#endif
