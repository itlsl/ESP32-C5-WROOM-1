/**
 * @file net.c
 * @brief 网络层实现：WiFi STA 连接管理 + 传输层抽象。
 */
#include "net.h"

#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "net";

static net_state_t s_state = NET_STATE_STOPPED;
static net_rx_cb_t s_rx_cb;
static int s_retry_count;

#define WIFI_MAX_RETRY 5

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
        s_state = NET_STATE_WIFI_CONNECTING;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_retry_count++;
        if (s_retry_count < WIFI_MAX_RETRY) {
            ESP_LOGW(TAG, "WiFi 断开，%d 秒后重连", 5);
            s_state = NET_STATE_WIFI_CONNECTING;
            esp_wifi_connect();
        } else {
            s_state = NET_STATE_ERROR;
            ESP_LOGE(TAG, "WiFi 重连次数用尽");
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        s_retry_count = 0;
        s_state = NET_STATE_WIFI_CONNECTED;
        ESP_LOGI(TAG, "WiFi 已连接，IP: " IPSTR, IP2STR(&event->ip_info.ip));
    }
}

esp_err_t net_init(void)
{
    ESP_LOGI(TAG, "网络层初始化");

    /* WiFi 驱动要把校准数据写进 NVS，NVS 没初始化会报 ESP_ERR_NVS_NOT_INITIALIZED */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* 发射功率必须在 esp_wifi_start() 之后设置，否则报 ESP_ERR_WIFI_NOT_STARTED */
    ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(20));
    return ESP_OK;
}

esp_err_t net_start(void)
{
#if defined(CONFIG_AGENT_WIFI_AUTO_CONNECT) && CONFIG_AGENT_WIFI_AUTO_CONNECT
    wifi_config_t wifi_cfg = {
        .sta = {
            .ssid = CONFIG_AGENT_WIFI_SSID,
            .password = CONFIG_AGENT_WIFI_PASSWORD,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_LOGI(TAG, "连接 WiFi: %s", CONFIG_AGENT_WIFI_SSID);
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_connect());
    s_state = NET_STATE_WIFI_CONNECTING;
    return ESP_OK;
#else
    ESP_LOGW(TAG, "未配置 WiFi（menuconfig → Agent Terminal），net_start 跳过连接");
    s_state = NET_STATE_STOPPED;
    return ESP_OK;
#endif
}

esp_err_t net_stop(void)
{
    esp_wifi_disconnect();
    s_state = NET_STATE_STOPPED;
    return ESP_OK;
}

net_state_t net_state(void)
{
    return s_state;
}

esp_err_t net_get_ip(char *out, size_t len)
{
    ESP_RETURN_ON_FALSE(out != NULL && len >= 16, ESP_ERR_INVALID_ARG, TAG, "输出缓冲无效");

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == NULL) {
        /* net_init() 没跑过，或 STA netif 还没建 */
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

void net_set_rx_callback(net_rx_cb_t cb)
{
    s_rx_cb = cb;
}

esp_err_t net_send(const uint8_t *data, size_t len)
{
    (void)data;
    (void)len;
    /* TODO(agent): 接入 WebSocket 传输层后改为实际发送 */
    ESP_LOGW(TAG, "传输层尚未接入，net_send 丢弃 %u 字节", (unsigned)len);
    return ESP_ERR_NOT_SUPPORTED;
}
