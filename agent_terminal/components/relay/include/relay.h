/**
 * @file relay.h
 * @brief 两路继电器控制（ULN2003 反相驱动，输出高电平即吸合）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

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

/**
 * @brief 每秒调一次：检查有没有继电器吸合太久，到点强制断开。
 *
 * 为什么不用 esp_timer：定时器回调里不能安全地写 NVS
 * （nvs_commit 可能要擦页，会把 esp_timer 任务堵住几毫秒到几十毫秒）。
 * 而吸合超时**一定要**落盘 —— 不落盘的话重启后继电器又吸回去，
 * 下次再吸、再超时、再重启，成了死循环。
 *
 * 所以超时判定挪到调度线程里做：它本来就是每秒跑一次，1 秒的分辨率
 * 对「吸合 10 分钟」这种上限完全够用，而且这里是普通任务上下文，
 * 写 NVS 没有禁忌。
 *
 * @return 被强制断开的继电器位图（bit0 = 继电器1，bit1 = 继电器2）；没有就返回 0
 */
uint8_t relay_tick(void);

#ifdef __cplusplus
}
#endif
