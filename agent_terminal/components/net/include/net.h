/**
 * @file net.h
 * @brief 网络层：WiFi 连接管理 + 与智能体后端的传输抽象。
 *
 * 当前实现 WebSocket 方向；后期若改 MQTT，只需另实现一套传输而不动上层。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 网络状态。 */
typedef enum {
    NET_STATE_STOPPED = 0,
    NET_STATE_WIFI_CONNECTING,
    NET_STATE_WIFI_CONNECTED,
    NET_STATE_TRANSPORT_CONNECTING,
    NET_STATE_CONNECTED,
    NET_STATE_ERROR,
} net_state_t;

/** 传输层收到数据的回调。 */
typedef void (*net_rx_cb_t)(const uint8_t *data, size_t len);

/** 初始化网络栈（WiFi STA）。 */
esp_err_t net_init(void);

/** 启动连接流程：连 WiFi → 建立与后端的传输连接。 */
esp_err_t net_start(void);

/** 停止连接并关闭传输。 */
esp_err_t net_stop(void);

/** 当前网络状态。 */
net_state_t net_state(void);

/**
 * @brief 取本机在局域网里的 IP。
 *
 * @param out 输出缓冲，至少 16 字节
 * @param len 输出缓冲长度
 *
 * @return ESP_OK 成功；未联网或 net_init() 没跑过则返回错误码。
 */
esp_err_t net_get_ip(char *out, size_t len);

/** 注册后端下行数据回调。 */
void net_set_rx_callback(net_rx_cb_t cb);

/** 通过传输层发送数据。 */
esp_err_t net_send(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
