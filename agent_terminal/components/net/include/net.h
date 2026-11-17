/**
 * @file net.h
 * @brief 网络层：WiFi APSTA（配网热点 + 手机热点连接）+ 凭据管理 + 传输抽象。
 *
 * 启动后同时开两路：
 * - AP：固定 IP 10.10.10.10，供手机连接后打开配网页面；
 * - STA：用 NVS 里保存的凭据（首次用 Kconfig 默认值）连接 SELSL 等外部热点。
 *
 * 后期若接入 WebSocket/MQTT，只需另实现一套传输而不动上层。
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

/**
 * @brief 初始化网络栈：NVS、lwIP、WiFi（APSTA）、AP 固定 IP、captive DNS。
 *
 * 只做初始化与热点启动，不主动连外部 WiFi；连接由 net_start() 发起。
 */
esp_err_t net_init(void);

/** 用当前凭据连接外部 WiFi（NVS 优先，NVS 为空时用 Kconfig 默认值）。 */
esp_err_t net_start(void);

/** 断开外部 WiFi（配网热点保持）。 */
esp_err_t net_stop(void);

/** 当前网络状态。 */
net_state_t net_state(void);

/** 是否已拿到 STA 的 IP。 */
bool net_sta_connected(void);

/**
 * @brief 取 STA 在局域网里的 IP。
 *
 * @param out 输出缓冲，至少 16 字节
 * @param len 输出缓冲长度
 */
esp_err_t net_get_ip(char *out, size_t len);

/**
 * @brief 取配网热点的固定 IP（默认 10.10.10.10）。
 */
esp_err_t net_get_ap_ip(char *out, size_t len);

/**
 * @brief 取当前 STA 连接的 AP 信息。
 *
 * @param ssid 输出 SSID 缓冲，可为 NULL
 * @param len  SSID 缓冲长度
 * @param rssi 输出信号强度，可为 NULL
 */
esp_err_t net_get_sta_info(char *ssid, size_t len, int *rssi);

/**
 * @brief 提交新的配网凭据：先试连，拿到 IP 后才写进 NVS。
 *
 * 20 秒内没连上用 NVS 里的旧凭据回滚。由 web 的 POST /wifi 调用。
 */
esp_err_t net_submit_credentials(const char *ssid, const char *password);

/** 注册后端下行数据回调。 */
void net_set_rx_callback(net_rx_cb_t cb);

/** 通过传输层发送数据（尚未接入）。 */
esp_err_t net_send(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
