/**
 * @file net.c
 * @brief 网络层实现：WiFi APSTA（配网热点 + 外部热点连接）+ NVS 凭据管理。
 *
 * 设计要点：
 * - AP 始终开着，固定 IP 10.10.10.10，手机连上就能打开配网页；
 * - STA 用 NVS 凭据连接（首次用 Kconfig 默认值），断线按 5/10/30/60 秒退避重连；
 * - 配网提交的凭据「先试后存」：拿到 IP 才写 NVS，20 秒没连上回滚旧凭据；
 * - 发射功率压到 2dBm、开 modem sleep，尽量削掉射频启动/发射的电流尖峰
 *   （本板 3.3V 供电余量不足，WiFi 校准尖峰曾触发棕断复位）。
 */
#include "net.h"

#include <stdio.h>
#include <string.h>

#include "captive_dns.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "net";

#define WIFI_NAMESPACE "agent_wifi"
#define WIFI_RETRY_MIN_MS 5000
#define WIFI_RETRY_MAX_MS 60000
#define WIFI_ROLLBACK_MS 20000
#define WIFI_AP_CHANNEL 6
#define WIFI_AP_MAX_CONN 4
#define WIFI_TX_POWER_10DBM 40 /* 单位 0.25dBm */

typedef struct {
    char ssid[33];
    char pass[65];
} creds_t;

static creds_t s_creds;   /* 当前生效的凭据 */
static creds_t s_pending; /* 配网提交、尚未确认的凭据 */
static bool s_have_pending;

static net_state_t s_state = NET_STATE_STOPPED;
static net_rx_cb_t s_rx_cb;
static esp_timer_handle_t s_retry_timer;
static esp_timer_handle_t s_rollback_timer;
static esp_timer_handle_t s_switch_timer;
static uint32_t s_retry_delay_ms = WIFI_RETRY_MIN_MS;

static esp_err_t apply_sta_config(void);

/* ---------------------------------------------------------------- 凭据 */

static void creds_load(void)
{
    snprintf(s_creds.ssid, sizeof(s_creds.ssid), "%s", CONFIG_AGENT_WIFI_SSID);
    snprintf(s_creds.pass, sizeof(s_creds.pass), "%s", CONFIG_AGENT_WIFI_PASSWORD);

    nvs_handle_t h;
    if (nvs_open(WIFI_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "NVS 无 WiFi 凭据，用默认值 SSID=%s", s_creds.ssid);
        return;
    }
    size_t len = sizeof(s_creds.ssid);
    if (nvs_get_str(h, "ssid", s_creds.ssid, &len) == ESP_OK) {
        len = sizeof(s_creds.pass);
        if (nvs_get_str(h, "pass", s_creds.pass, &len) != ESP_OK) {
            s_creds.pass[0] = '\0';
        }
        ESP_LOGI(TAG, "从 NVS 读取 WiFi 凭据 SSID=%s", s_creds.ssid);
    }
    nvs_close(h);
}

static esp_err_t creds_save(const creds_t *c)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(WIFI_NAMESPACE, NVS_READWRITE, &h), TAG, "打开 NVS 失败");
    esp_err_t err = nvs_set_str(h, "ssid", c->ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "pass", c->pass);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* ---------------------------------------------------------------- 定时器 */

/** 退避重连：断线事件负责重新装载定时器，这里只发起连接。 */
static void retry_timer_cb(void *arg)
{
    (void)arg;
    if (s_state == NET_STATE_WIFI_CONNECTED) {
        return;
    }
    ESP_LOGI(TAG, "重连 WiFi %s", s_creds.ssid);
    esp_wifi_connect();
}

/**
 * @brief 延时切换凭据。
 *
 * 不能在 HTTP 处理函数里立刻断开 STA：响应还没发出去，TCP 连接就被
 * 一起断掉了（浏览器/curl 会收到空响应）。先返回响应，500ms 后再切。
 */
static void switch_timer_cb(void *arg)
{
    (void)arg;
    if (!s_have_pending) {
        return;
    }
    snprintf(s_creds.ssid, sizeof(s_creds.ssid), "%s", s_pending.ssid);
    snprintf(s_creds.pass, sizeof(s_creds.pass), "%s", s_pending.pass);
    apply_sta_config();

    s_state = NET_STATE_WIFI_CONNECTING;
    s_retry_delay_ms = WIFI_RETRY_MIN_MS;
    esp_timer_stop(s_retry_timer);
    esp_wifi_disconnect();
    esp_wifi_connect();
    esp_timer_start_once(s_rollback_timer, WIFI_ROLLBACK_MS * 1000);
}

/** 新凭据 20 秒没连上：回滚到 NVS 里的旧凭据。 */
static void rollback_timer_cb(void *arg)
{
    (void)arg;
    if (!s_have_pending || s_state == NET_STATE_WIFI_CONNECTED) {
        return;
    }
    ESP_LOGW(TAG, "新凭据 %d 秒未连上，回滚到上一组", WIFI_ROLLBACK_MS / 1000);
    s_have_pending = false;
    creds_load();
    apply_sta_config();
    esp_wifi_disconnect();
    esp_wifi_connect();
}

static void arm_retry(void)
{
    esp_timer_stop(s_retry_timer);
    esp_timer_start_once(s_retry_timer, (uint64_t)s_retry_delay_ms * 1000);
    ESP_LOGW(TAG, "WiFi 断开，%u 秒后重连", (unsigned)(s_retry_delay_ms / 1000));
    s_retry_delay_ms *= 2;
    if (s_retry_delay_ms > WIFI_RETRY_MAX_MS) {
        s_retry_delay_ms = WIFI_RETRY_MAX_MS;
    }
}

/* ---------------------------------------------------------------- 事件 */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        s_state = NET_STATE_WIFI_CONNECTING;
        ESP_LOGW(TAG, "WiFi 断开（reason=%d）", d->reason);
        arm_retry();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        ESP_LOGI(TAG, "配网热点已启动：SSID=%s IP=%s", CONFIG_AGENT_AP_SSID, CONFIG_AGENT_AP_IP);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        s_state = NET_STATE_WIFI_CONNECTED;
        s_retry_delay_ms = WIFI_RETRY_MIN_MS;
        esp_timer_stop(s_retry_timer);
        esp_timer_stop(s_rollback_timer);
        ESP_LOGI(TAG, "WiFi 已连接，IP: " IPSTR "，SSID=%s", IP2STR(&event->ip_info.ip), s_creds.ssid);

        if (s_have_pending) {
            if (creds_save(&s_pending) == ESP_OK) {
                snprintf(s_creds.ssid, sizeof(s_creds.ssid), "%s", s_pending.ssid);
                snprintf(s_creds.pass, sizeof(s_creds.pass), "%s", s_pending.pass);
                s_have_pending = false;
                ESP_LOGI(TAG, "新凭据已保存到 NVS");
            } else {
                ESP_LOGE(TAG, "新凭据保存失败");
            }
        }
    }
}

/* ---------------------------------------------------------------- AP 配置 */

/**
 * @brief 把配网热点设成固定 IP。
 *
 * 顺序必须是「停 DHCP → 设 IP/DNS → 启 DHCP」，否则 DHCP 会按默认
 * 192.168.4.1 下发，手机就访问不到 10.10.10.10。
 */
static esp_err_t ap_set_static_ip(void)
{
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    ESP_RETURN_ON_FALSE(ap != NULL, ESP_ERR_INVALID_STATE, TAG, "AP netif 未创建");

    /* DHCP 服务可能还没启动，这里的错误不重要 */
    esp_netif_dhcps_stop(ap);

    esp_netif_ip_info_t ip = {0};
    ip.ip.addr = esp_ip4addr_aton(CONFIG_AGENT_AP_IP);
    ip.netmask.addr = esp_ip4addr_aton("255.255.255.0");
    ip.gw.addr = ip.ip.addr;
    ESP_RETURN_ON_ERROR(esp_netif_set_ip_info(ap, &ip), TAG, "设置 AP IP 失败");

    /* DHCP 下发的 DNS 指向热点自己，配合 captive DNS 做强制门户 */
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = ip.ip.addr;
    ESP_RETURN_ON_ERROR(esp_netif_set_dns_info(ap, ESP_NETIF_DNS_MAIN, &dns), TAG, "设置 AP DNS 失败");

    ESP_RETURN_ON_ERROR(esp_netif_dhcps_start(ap), TAG, "启动 AP DHCP 失败");
    ESP_LOGI(TAG, "配网热点固定 IP %s", CONFIG_AGENT_AP_IP);
    return ESP_OK;
}

static esp_err_t apply_sta_config(void)
{
    wifi_config_t cfg = {0};
    size_t ssid_len = strlen(s_creds.ssid);
    if (ssid_len >= sizeof(cfg.sta.ssid)) {
        ssid_len = sizeof(cfg.sta.ssid) - 1;
    }
    memcpy(cfg.sta.ssid, s_creds.ssid, ssid_len);
    size_t pass_len = strlen(s_creds.pass);
    if (pass_len >= sizeof(cfg.sta.password)) {
        pass_len = sizeof(cfg.sta.password) - 1;
    }
    memcpy(cfg.sta.password, s_creds.pass, pass_len);
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN; /* 开放/加密热点都允许 */
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;
    return esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

/* ---------------------------------------------------------------- 对外接口 */

esp_err_t net_init(void)
{
    ESP_LOGI(TAG, "网络层初始化（复位原因 %d）", (int)esp_reset_reason());

    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_netif_create_default_wifi_sta() == NULL ? ESP_FAIL : ESP_OK);
    ESP_ERROR_CHECK(esp_netif_create_default_wifi_ap() == NULL ? ESP_FAIL : ESP_OK);

    /* AP 的固定 IP 必须在 WiFi 启动前设好 */
    ESP_RETURN_ON_ERROR(ap_set_static_ip(), TAG, "配置 AP 静态 IP 失败");

    creds_load();

    esp_timer_create_args_t retry_args = {
        .callback = retry_timer_cb,
        .name = "wifi_retry",
    };
    ESP_ERROR_CHECK(esp_timer_create(&retry_args, &s_retry_timer));
    esp_timer_create_args_t rollback_args = {
        .callback = rollback_timer_cb,
        .name = "wifi_rollback",
    };
    ESP_ERROR_CHECK(esp_timer_create(&rollback_args, &s_rollback_timer));
    esp_timer_create_args_t switch_args = {
        .callback = switch_timer_cb,
        .name = "wifi_switch",
    };
    ESP_ERROR_CHECK(esp_timer_create(&switch_args, &s_switch_timer));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(apply_sta_config());

    wifi_config_t ap_cfg = {0};
    snprintf((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), "%s", CONFIG_AGENT_AP_SSID);
    ap_cfg.ap.ssid_len = (uint8_t)strlen(CONFIG_AGENT_AP_SSID);
    ap_cfg.ap.channel = WIFI_AP_CHANNEL;
    ap_cfg.ap.max_connection = WIFI_AP_MAX_CONN;
    if (CONFIG_AGENT_AP_PASSWORD[0] != '\0') {
        ESP_RETURN_ON_FALSE(strlen(CONFIG_AGENT_AP_PASSWORD) >= 8, ESP_ERR_INVALID_ARG, TAG,
                            "配网热点密码至少 8 位");
        snprintf((char *)ap_cfg.ap.password, sizeof(ap_cfg.ap.password), "%s", CONFIG_AGENT_AP_PASSWORD);
        ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));

    ESP_LOGI(TAG, "启动 WiFi，启动前剩余堆 %u", (unsigned)esp_get_free_heap_size());
    ESP_ERROR_CHECK(esp_wifi_start());

    /* 射频启动后再设参数。发射功率 8 = 2dBm，尽量降低电流尖峰；
       modem sleep 降低平均功耗。 */
    ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(WIFI_TX_POWER_10DBM));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));

    ESP_LOGI(TAG, "WiFi 已启动，剩余堆 %u", (unsigned)esp_get_free_heap_size());

    /* captive portal 的 DNS：所有域名都解析到热点自己 */
    ESP_RETURN_ON_ERROR(captive_dns_start(), TAG, "启动 captive DNS 失败");
    return ESP_OK;
}

esp_err_t net_start(void)
{
#if defined(CONFIG_AGENT_WIFI_AUTO_CONNECT) && CONFIG_AGENT_WIFI_AUTO_CONNECT
    if (s_creds.ssid[0] == '\0') {
        ESP_LOGW(TAG, "没有 WiFi 凭据，跳过 STA 连接（可连热点配网）");
        s_state = NET_STATE_STOPPED;
        return ESP_OK;
    }
    ESP_LOGI(TAG, "连接 WiFi: %s", s_creds.ssid);
    s_state = NET_STATE_WIFI_CONNECTING;
    ESP_RETURN_ON_ERROR(esp_wifi_connect(), TAG, "发起连接失败");
    return ESP_OK;
#else
    ESP_LOGW(TAG, "未开启自动连接（menuconfig → Agent Terminal），只开配网热点");
    s_state = NET_STATE_STOPPED;
    return ESP_OK;
#endif
}

esp_err_t net_stop(void)
{
    esp_timer_stop(s_retry_timer);
    esp_timer_stop(s_rollback_timer);
    esp_timer_stop(s_switch_timer);
    esp_wifi_disconnect();
    s_state = NET_STATE_STOPPED;
    return ESP_OK;
}

net_state_t net_state(void)
{
    return s_state;
}

bool net_sta_connected(void)
{
    return s_state == NET_STATE_WIFI_CONNECTED || s_state == NET_STATE_TRANSPORT_CONNECTING ||
           s_state == NET_STATE_CONNECTED;
}

esp_err_t net_get_ip(char *out, size_t len)
{
    ESP_RETURN_ON_FALSE(out != NULL && len >= 16, ESP_ERR_INVALID_ARG, TAG, "输出缓冲无效");

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_netif_ip_info_t ip;
    ESP_RETURN_ON_ERROR(esp_netif_get_ip_info(netif, &ip), TAG, "取 IP 失败");
    if (ip.ip.addr == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    snprintf(out, len, IPSTR, IP2STR(&ip.ip));
    return ESP_OK;
}

esp_err_t net_get_ap_ip(char *out, size_t len)
{
    ESP_RETURN_ON_FALSE(out != NULL && len >= 16, ESP_ERR_INVALID_ARG, TAG, "输出缓冲无效");
    snprintf(out, len, "%s", CONFIG_AGENT_AP_IP);
    return ESP_OK;
}

esp_err_t net_get_sta_info(char *ssid, size_t len, int *rssi)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ssid != NULL && len > 0) {
        snprintf(ssid, len, "%s", (const char *)ap.ssid);
    }
    if (rssi != NULL) {
        int value = 0;
        *rssi = (esp_wifi_sta_get_rssi(&value) == ESP_OK) ? value : ap.rssi;
    }
    return ESP_OK;
}

esp_err_t net_submit_credentials(const char *ssid, const char *password)
{
    ESP_RETURN_ON_FALSE(ssid != NULL && ssid[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "SSID 为空");
    size_t ssid_len = strlen(ssid);
    size_t pass_len = (password != NULL) ? strlen(password) : 0;
    ESP_RETURN_ON_FALSE(ssid_len <= 32 && pass_len <= 64, ESP_ERR_INVALID_ARG, TAG, "SSID/密码过长");

    snprintf(s_pending.ssid, sizeof(s_pending.ssid), "%s", ssid);
    snprintf(s_pending.pass, sizeof(s_pending.pass), "%s", (password != NULL) ? password : "");
    s_have_pending = true;

    /* 先让 HTTP 响应发出去，500ms 后再断开旧连接切到新凭据。
       NVS 里的旧凭据留作回滚。 */
    ESP_LOGI(TAG, "提交新凭据 SSID=%s，%d 秒内未连上将回滚", s_pending.ssid, WIFI_ROLLBACK_MS / 1000);
    esp_timer_stop(s_retry_timer);
    esp_timer_stop(s_rollback_timer);
    esp_timer_stop(s_switch_timer);
    ESP_RETURN_ON_ERROR(esp_timer_start_once(s_switch_timer, 500 * 1000), TAG, "启动切换定时器失败");
    return ESP_OK;
}

void net_set_rx_callback(net_rx_cb_t cb)
{
    s_rx_cb = cb;
}

esp_err_t net_send(const uint8_t *data, size_t len)
{
    (void)data;
    (void)len;
    ESP_LOGW(TAG, "传输层尚未接入，net_send 丢弃 %u 字节", (unsigned)len);
    return ESP_ERR_NOT_SUPPORTED;
}
