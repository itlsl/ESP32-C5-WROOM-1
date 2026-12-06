/**
 * @file app.h
 * @brief 会话状态机：把语音链路、屏幕、传感器、继电器、网络编排起来。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 会话状态。 */
typedef enum {
    APP_STATE_IDLE = 0,   /* 待机，等待唤醒 */
    APP_STATE_LISTENING,   /* 聆听中（录音上传） */
    APP_STATE_THINKING,    /* 等待智能体回复 */
    APP_STATE_EXECUTING,   /* 执行工具（开关继电器、读传感器） */
    APP_STATE_SPEAKING,    /* 播报回复 */
    APP_STATE_ERROR,
} app_state_t;

/** 初始化应用层（内部创建状态机任务）。 */
esp_err_t app_init(void);

/** 当前会话状态。 */
app_state_t app_state(void);

/**
 * @brief 迁移到指定状态。
 *
 * 触发源以后是唤醒词检测（还没接），所以现在没有内部调用者 ——
 * 状态机的迁移入口先留在这儿。
 */
void app_state_set(app_state_t state);

/** 会话状态的中文名（"待机"/"聆听"/…），用于上层的状态展示。 */
const char *app_state_name(app_state_t state);

#ifdef __cplusplus
}
#endif
