/**
 * @file captive_dns.c
 * @brief 强制门户 DNS 服务：所有 A 查询都回配网热点 IP。
 */
#include "captive_dns.h"

#include <errno.h>
#include <string.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"

static const char *TAG = "captive_dns";

#define DNS_PORT 53
#define DNS_MAX_PKT 512
#define DNS_TTL_SEC 60
#define DNS_TASK_STACK 3072

static TaskHandle_t s_task;
static int s_sock = -1;
static uint8_t s_ap_ip[4];
static volatile bool s_running;

/**
 * @brief 把查询包改写成"所有域名 → 热点 IP"的应答。
 *
 * @return 应答长度；不是可处理的查询时返回 0。
 */
static int build_response(const uint8_t *q, int qlen, uint8_t *resp, size_t cap)
{
    if (qlen < 12) {
        return 0;
    }
    uint16_t flags = (uint16_t)((q[2] << 8) | q[3]);
    if ((flags & 0x8000) != 0) {
        return 0; /* 已经是应答包 */
    }
    if (((q[4] << 8) | q[5]) == 0) {
        return 0; /* 没有查询段 */
    }

    /* 找到问题段的结尾：QNAME + QTYPE(2) + QCLASS(2) */
    int i = 12;
    while (i < qlen) {
        uint8_t label = q[i];
        if (label == 0) {
            i++;
            break;
        }
        if ((label & 0xC0) != 0) {
            return 0; /* 压缩指针，不处理 */
        }
        i += 1 + label;
    }
    if (i + 4 > qlen) {
        return 0;
    }
    int q_end = i + 4;
    if ((size_t)q_end + 16 > cap) {
        return 0;
    }

    memcpy(resp, q, (size_t)q_end);
    resp[2] = 0x81; /* QR=1, AA=1, RD=1 */
    resp[3] = 0x80; /* RA=1, RCODE=0 */
    resp[4] = 0;
    resp[5] = 1; /* QDCOUNT */
    resp[6] = 0;
    resp[7] = 1; /* ANCOUNT */
    resp[8] = resp[9] = resp[10] = resp[11] = 0;

    uint8_t *a = resp + q_end;
    a[0] = 0xC0; /* 域名压缩指针，指回问题段 */
    a[1] = 0x0C;
    a[2] = 0x00;
    a[3] = 0x01; /* TYPE A */
    a[4] = 0x00;
    a[5] = 0x01; /* CLASS IN */
    a[6] = 0;
    a[7] = 0;
    a[8] = (DNS_TTL_SEC >> 8) & 0xFF;
    a[9] = DNS_TTL_SEC & 0xFF;
    a[10] = 0;
    a[11] = 4; /* RDLENGTH */
    memcpy(a + 12, s_ap_ip, 4);
    return q_end + 16;
}

static void dns_task(void *arg)
{
    (void)arg;
    uint8_t rx[DNS_MAX_PKT];
    uint8_t tx[DNS_MAX_PKT];

    while (s_running) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(s_sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &from_len);
        if (n <= 0) {
            if (!s_running) {
                break; /* 被停掉了 */
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue; /* 收超时（SO_RCVTIMEO）：醒来看一眼标志就继续 */
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        int m = build_response(rx, n, tx, sizeof(tx));
        if (m > 0) {
            sendto(s_sock, tx, (size_t)m, 0, (struct sockaddr *)&from, from_len);
        }
    }

    /* 退出前把句柄清掉：停止方在等这个标志，确认任务真退干净了才收 socket */
    s_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t captive_dns_start(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }

    uint32_t ap_ip = esp_ip4addr_aton(CONFIG_AGENT_AP_IP);
    memcpy(s_ap_ip, &ap_ip, sizeof(s_ap_ip));

    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock < 0) {
        ESP_LOGE(TAG, "创建 DNS socket 失败");
        return ESP_FAIL;
    }

    /* 收包超时：让 recvfrom 每 200ms 醒一次。
     * 两个用处：① 停任务时靠这个标志位退出（UDP 的 shutdown() 叫不醒
     * 阻塞中的 recvfrom，lwIP 不支持）；② 不再每 100ms 空转一次。 */
    struct timeval tv = {.tv_sec = 0, .tv_usec = 200 * 1000};
    setsockopt(s_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(DNS_PORT);
    /* 只绑配网热点的固定 IP：热点关掉（连上外网后会自动关）时，
       设备就不会在局域网里替别人应答 DNS。 */
    addr.sin_addr.s_addr = htonl(ap_ip);
    if (bind(s_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "绑定 UDP:%d 失败", DNS_PORT);
        close(s_sock);
        s_sock = -1;
        return ESP_FAIL;
    }

    /* ⚠️ 必须在 xTaskCreate **之前**置位：DNS 任务优先级(4)比调用者高，
       创建的瞬间就会抢占执行 —— 若这时 s_running 还是 false，
       任务会直接退出，DNS 形同虚设。 */
    s_running = true;
    if (xTaskCreate(dns_task, "captive_dns", DNS_TASK_STACK, NULL, 4, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "创建 DNS 任务失败");
        s_running = false;
        close(s_sock);
        s_sock = -1;
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "captive DNS 已启动，所有域名 → %s", CONFIG_AGENT_AP_IP);
    return ESP_OK;
}

esp_err_t captive_dns_stop(void)
{
    if (s_task == NULL) {
        return ESP_OK;
    }

    /* 任务每 200ms 醒一次（socket 收包超时），看到标志位就退出。
       UDP 的 shutdown() 叫不醒阻塞中的 recvfrom（lwIP 不支持），靠这个超时。 */
    s_running = false;

    /* 等任务自己退出（它退出前会把 s_task 清成 NULL）——
       必须确认它真的走了才能收 socket，否则会出现两个任务用同一个 fd。 */
    for (int i = 0; i < 100 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_task != NULL) {
        ESP_LOGE(TAG, "DNS 任务没退干净，socket 先不收");
        return ESP_FAIL;
    }
    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
    ESP_LOGI(TAG, "captive DNS 已停止（任务栈与 socket 已回收）");
    return ESP_OK;
}
