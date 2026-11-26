/**
 * @file agent.h
 * @brief 智能体会话编排：把「设备状态 + 历史 + 用户提问」交给模型，并把回答取回来。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 一条回答的字节上限（超出部分会被截断）。 */
#define AGENT_REPLY_MAX 4096

/** 一次回答的当前进度。 */
typedef struct {
    char text[AGENT_REPLY_MAX]; /**< 已经收到的文本 */
    bool done;                  /**< 模型答完了 */
    bool error;                 /**< 出错了，text 里装的是错误说明 */
    bool active;                /**< 正在生成 */
} agent_reply_t;

/** 初始化：建会话任务与缓冲。 */
esp_err_t agent_init(void);

/**
 * @brief 提一个问题（非阻塞，模型在后台答）。
 *
 * 上一次还没答完时返回 ESP_ERR_INVALID_STATE —— 一次只问一个。
 * 没配 API Key 也返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t agent_ask(const char *text);

/** 取当前回答进度。 */
void agent_poll(agent_reply_t *out);

/** 清空会话历史（只存在内存里，重启就没了）。正在回答时不动。 */
void agent_history_clear(void);

/** 是否可以提问（API Key 配好了）。 */
bool agent_ready(void);

#ifdef __cplusplus
}
#endif
