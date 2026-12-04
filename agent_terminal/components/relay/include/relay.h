/**
 * @file relay.h
 * @brief 两路继电器控制（ULN2003 反相驱动，输出高电平即吸合）。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RELAY_1 = 0,
    RELAY_2 = 1,
    RELAY_COUNT,
} relay_id_t;

/**
 * @brief 初始化两路继电器，并恢复上次断电/复位前的开关状态。
 *
 * 状态存在 NVS 里，没有记录（首次烧录）时两路都断开。
 */
esp_err_t relay_init(void);

/** 设置某一路继电器通断（状态有变化才写 NVS）。 */
esp_err_t relay_set(relay_id_t id, bool on);

/**
 * @brief 两路继电器一起通断。
 *
 * 用户说「把继电器关了」没说是哪一路时，两路都动。
 */
esp_err_t relay_set_all(bool on);

/** 读取某一路继电器状态。 */
bool relay_get(relay_id_t id);

#ifdef __cplusplus
}
#endif
