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

/** 初始化两路继电器（默认全部断开）。 */
esp_err_t relay_init(void);

/** 设置某一路继电器通断。 */
esp_err_t relay_set(relay_id_t id, bool on);

/** 读取某一路继电器状态。 */
bool relay_get(relay_id_t id);

#ifdef __cplusplus
}
#endif
