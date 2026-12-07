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
#include <stdint.h>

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

/**
 * @brief 取当前保存的 WiFi 凭据。
 *
 * 给 web 用：用户在网络配置页点已连接的网络时，要能回填之前填过的密码
 * （点「显示」就能看见），免得重新输一遍。
 *
 * @param ssid      SSID 缓冲，可为 NULL
 * @param ssid_len  SSID 缓冲长度
 * @param pass      密码缓冲，可为 NULL
 * @param pass_len  密码缓冲长度
 * @return ESP_ERR_INVALID_STATE 还没保存过凭据
 */
esp_err_t net_get_credentials(char *ssid, size_t ssid_len, char *pass, size_t pass_len);

/**
 * @brief 断开外部 WiFi 并清除已保存的凭据。
 *
 * 断开后不再自动重连（凭据也没了），设备保持离线，
 * 直到用户在控制台或配网页重新选网。
 *
 * HTTP 响应还没发完就断 STA 的话浏览器的连接会跟着断，
 * 所以真正断开延后 500ms 执行。
 */
esp_err_t net_disconnect(void);

/**
 * @brief 彻底清掉已保存的 WiFi 凭据，回到「从未配过网」的状态。
 *
 * 与 net_disconnect() 的区别：那个是「用户主动断开」，会打上「不要自动连」
 * 的标记；这个是恢复出厂，标记也一并清掉 —— 重启后设备回到用默认凭据
 * 自动连接的状态。
 */
esp_err_t net_clear_credentials(void);

/**
 * @brief 配网热点当前是否开启。
 *
 * 连上外网后热点会自动关掉（手机列表里少一个），外网一断又自动开回来。
 */
bool net_ap_enabled(void);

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
 * @brief 取当前该访问设备的地址。
 *
 * 连上外网给 STA 的局域网 IP；还没连上就给配网热点的固定 IP ——
 * 屏幕显示的也是这个地址，用户照着连热点、开浏览器就能配网。
 *
 * @param out 输出缓冲，至少 16 字节
 * @param len 输出缓冲长度
 */
esp_err_t net_get_access_ip(char *out, size_t len);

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

/* ------------------------------------------------------------ 时间 */

/**
 * @brief 是否已经知道时间。
 *
 * 两条途径：连上外网后由 HTTP 校时得到；或者上电时用 RTC 快照把上次校时的
 * 时间接回来（复位不清 RTC，只有掉电才丢）。两条都没成时设备不知道现在几点，
 * 「每天 22 点关灯」这类定时任务就建不了 —— 算不出到期时刻。
 */
bool net_time_valid(void);

/**
 * @brief 当前墙上时间（epoch 秒）。
 *
 * @return 没校过时返回 -1
 */
int64_t net_time_now(void);

/** 注册后端下行数据回调。 */
void net_set_rx_callback(net_rx_cb_t cb);

/** 通过传输层发送数据（尚未接入）。 */
esp_err_t net_send(const uint8_t *data, size_t len);

/* ------------------------------------------------------------ 附近热点扫描 */

/** 一次扫描最多保留的热点数。 */
#define NET_SCAN_MAX 10

/** 一个附近热点的信息。 */
typedef struct {
    char ssid[33]; /*!< 热点名，空串表示隐藏 SSID */
    int rssi;      /*!< 信号强度 dBm */
    bool locked;   /*!< 是否有密码 */
} net_ap_t;

/**
 * @brief 触发一次附近热点扫描（异步）。
 *
 * 扫描要占用射频，SoftAP 这几秒发不出信标，手机可能当场掉线，
 * 所以只在用户真的要用列表时才触发，别在进页面时自动扫。
 *
 * @return ESP_OK 已发起；ESP_ERR_INVALID_STATE 上一轮还在扫
 */
esp_err_t net_scan_start(void);

/**
 * @brief 取最近一次扫描的结果。
 *
 * @param out     输出数组
 * @param max     数组长度
 * @param scanning 输出：true 表示扫描还在进行
 * @return 实际写入的热点数
 */
int net_scan_get(net_ap_t *out, int max, bool *scanning);

#ifdef __cplusplus
}
#endif
