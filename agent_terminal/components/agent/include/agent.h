/**
 * @file agent.h
 * @brief 智能体会话编排：把「设备状态 + 历史 + 用户提问」交给模型，并把回答取回来。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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

/**
 * @brief 取走会话之外冒出来的任务通知（任务到点执行了、冲突了……）。
 *
 * 通知**不在** agent_poll() 的 text 里 —— 那是模型的回复，会被回退和清空，
 * 通知混进去会被抹掉。单独一个缓冲，网页每次轮询取走，取走即清空。
 *
 * @param out      输出：还没取走的通知（多条用换行隔开）
 * @param out_len  out 缓冲长度
 * @param out_seq  输出：通知序号（可传 NULL），每来一条通知加一
 */
void agent_notify_poll(char *out, size_t out_len, uint32_t *out_seq);

/**
 * @brief 检查任务栏有没有互相打架的任务，有就往通知缓冲里塞一条提醒。
 *
 * 网页每次打开/刷新时调一次（**不在轮询里调**，否则每 250 毫秒提醒一遍）。
 * 没冲突就什么都不做。
 *
 * @return 冲突对数（0 = 没冲突，没写任何东西）
 */
int agent_notify_conflicts(void);

/**
 * @brief 发起一次模型连通性测试（异步）。
 *
 * key / url / model 传 NULL = 用设备里存的；传了就临时用，**不落盘**。
 * 测试跑在会话任务里 —— httpd 任务的栈只有 6KB，在 handler 里直接发 HTTPS
 * 会爆栈（Stack protection fault，设备直接重启）。
 * 发起后用 agent_test_result() 取结果。
 */
esp_err_t agent_test_start(const char *key, const char *url, const char *model);

/**
 * @brief 取测试结果。
 *
 * @param reply 测试通过时写模型的回复
 * @param err   测试失败时写原因
 * @return ESP_OK 已有结果；ESP_ERR_NOT_FOUND 还在跑
 */
esp_err_t agent_test_result(char *reply, size_t reply_len, char *err, size_t err_len);

/** 清空会话历史（只存在内存里，重启就没了）。正在回答时不动。 */
void agent_history_clear(void);

/** 是否可以提问（API Key 配好了）。 */
bool agent_ready(void);

#ifdef __cplusplus
}
#endif
