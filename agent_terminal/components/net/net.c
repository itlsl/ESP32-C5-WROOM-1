/**
 * @file net.c
 * @brief 网络层实现：WiFi APSTA（配网热点 + 外部热点连接）+ NVS 凭据管理。
 *
 * 设计要点：
 * - AP 始终开着，固定 IP 10.10.10.10，手机连上就能打开配网页；
 * - STA 用 NVS 凭据连接（首次用 Kconfig 默认值），断线按 5/10/20/40/60 秒退避重连；
 * - 配网提交的凭据「先试后存」：拿到 IP 才写 NVS，20 秒没连上回滚旧凭据；
 * - 发射功率压到 10dBm、开 modem sleep，尽量削掉射频启动/发射的电流尖峰
 *   （本板 3.3V 供电余量不足，WiFi 校准尖峰曾触发棕断复位）。
 */
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "captive_dns.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_rtc_time.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "net";

#define WIFI_NAMESPACE "agent_wifi"
#define WIFI_KEY_SSID "ssid"
#define WIFI_KEY_PASS "pass"
#define WIFI_KEY_ON "on" /*!< "0" 表示用户主动断开过，不要自动连 */
#define WIFI_RETRY_MIN_MS 5000
#define WIFI_RETRY_MAX_MS 60000
#define WIFI_ROLLBACK_MS 20000
#define WIFI_DISCONNECT_DELAY_MS 500
#define WIFI_AP_REOPEN_DELAY_MS 10000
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
static esp_timer_handle_t s_disconnect_timer;
static esp_timer_handle_t s_ap_timer;
static uint32_t s_retry_delay_ms = WIFI_RETRY_MIN_MS;
static bool s_ap_on = true;      /*!< 配网热点是否开着 */
static wifi_config_t s_ap_cfg;   /*!< 热点配置，切模式后要重新下发 */

static esp_err_t apply_sta_config(void);
static esp_err_t ap_enable(bool on);

/**
 * @brief 延时把配网热点开回来。
 *
 * 外网一断就立刻开热点，会让热点随着 STA 的抖动来回闪（手机列表里热点
 * 一会有一会没）。所以先等一会儿：这段时间里 STA 自己连回来了，热点
 * 就保持关闭，外网真的断了才开。
 */
static void ap_schedule_open(void)
{
    esp_timer_stop(s_ap_timer);
    esp_timer_start_once(s_ap_timer, (uint64_t)WIFI_AP_REOPEN_DELAY_MS * 1000);
}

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

    /* 用户主动断开过：记一个标记，别再拿旧凭据自动连上去 */
    char on[4] = "1";
    size_t on_len = sizeof(on);
    if (nvs_get_str(h, WIFI_KEY_ON, on, &on_len) == ESP_OK && strcmp(on, "0") == 0) {
        s_creds.ssid[0] = '\0';
        s_creds.pass[0] = '\0';
        ESP_LOGI(TAG, "上次是主动断开的，不自动连接");
        nvs_close(h);
        return;
    }

    size_t len = sizeof(s_creds.ssid);
    if (nvs_get_str(h, WIFI_KEY_SSID, s_creds.ssid, &len) == ESP_OK) {
        len = sizeof(s_creds.pass);
        if (nvs_get_str(h, WIFI_KEY_PASS, s_creds.pass, &len) != ESP_OK) {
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
    esp_err_t err = nvs_set_str(h, WIFI_KEY_SSID, c->ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, WIFI_KEY_PASS, c->pass);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, WIFI_KEY_ON, "1");
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/** 用户主动断开：删掉凭据并打上「不要自动连」的标记。 */
static esp_err_t creds_clear(void)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(WIFI_NAMESPACE, NVS_READWRITE, &h), TAG, "打开 NVS 失败");
    /* 键不存在时 nvs_erase_key 报错，这里忽略 */
    nvs_erase_key(h, WIFI_KEY_SSID);
    nvs_erase_key(h, WIFI_KEY_PASS);
    esp_err_t err = nvs_set_str(h, WIFI_KEY_ON, "0");
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/**
 * @brief 彻底清掉已保存的 WiFi 凭据，回到「从未配过网」的状态。
 *
 * 与 creds_clear() 的区别：那个是「用户主动断开」，会打上「不要自动连」
 * 的标记（WIFI_KEY_ON = "0"）；这个是恢复出厂，标记也要一起删掉 ——
 * 否则重启后设备仍然不自动连接，而出厂状态应该是用默认凭据自动连上的。
 *
 * 驱动那份 STA 配置不用管：net_init() 里已经用 esp_wifi_set_storage
 * (WIFI_STORAGE_RAM) 把凭据改成只存内存，驱动不会再往 flash 里写一份。
 */
esp_err_t net_clear_credentials(void)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(WIFI_NAMESPACE, NVS_READWRITE, &h), TAG, "打开 NVS 失败");
    /* 键不存在时 nvs_erase_key 报错，这里忽略 */
    nvs_erase_key(h, WIFI_KEY_SSID);
    nvs_erase_key(h, WIFI_KEY_PASS);
    nvs_erase_key(h, WIFI_KEY_ON);
    esp_err_t err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "已清除 WiFi 凭据");
    }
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

/** 延时开热点的定时器到期：这时 STA 还没连回来，就把热点开回来。 */
static void ap_timer_cb(void *arg)
{
    (void)arg;
    if (!net_sta_connected()) {
        ap_enable(true);
    }
}

/**
 * @brief 真正断开 WiFi 并清除凭据。
 *
 * 延后执行是为了让 HTTP 响应先发出去：响应还在路上就把 STA 断了，
 * 浏览器收到的是空响应而不是「已断开」。
 */
static void disconnect_timer_cb(void *arg)
{
    (void)arg;
    s_have_pending = false;

    /* 先清凭据再断 STA：断开事件是异步投递的，
       如果先断再清，事件任务可能抢先跑到、看到旧凭据又安排上重连。 */
    s_creds.ssid[0] = '\0';
    s_creds.pass[0] = '\0';
    creds_clear();

    esp_wifi_disconnect();

    s_state = NET_STATE_STOPPED;
    ESP_LOGI(TAG, "已断开 WiFi，凭据已清除，不再自动重连");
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

/* ---------------------------------------------------------------- 校时 */

/** 校过时间了吗。没校过时设备不知道现在几点。 */
static volatile bool s_time_valid;

/**
 * @brief 上次校时的快照，放在 RTC 内存里。
 *
 * RTC 域在复位 / 重启 / panic 之后仍然有电，芯片的 RTC 定时器一直在走，
 * 所以上电时能用「上次校时的时刻 + RTC 走过的秒数」把墙上时间接回来，
 * 不必等联网。没开深睡，但复位本身不会清这片内存 —— 真正掉电才会丢。
 *
 * 字段全用 uint32_t：RTC 内存段只保证 4 字节对齐，64 位量放进去不保险。
 */
static RTC_NOINIT_ATTR struct {
    uint32_t magic;     /*!< 快照标记，掉电后是随机值，认不出来就当没有快照 */
    uint32_t epoch;     /*!< 上次校时得到的墙上时间（秒） */
    uint32_t rtc_us_lo; /*!< 当时 esp_rtc_get_time_us() 的低 32 位 */
    uint32_t rtc_us_hi; /*!< 当时 esp_rtc_get_time_us() 的高 32 位 */
} s_time_snap;

/** 快照标记，ASCII 的 "TIME"。 */
#define TIME_SNAP_MAGIC 0x54494D45u

/** 推算出的流逝时间超过这个上限就当快照不可信（30 天）。 */
#define TIME_SNAP_MAX_AGE_US (30LL * 24 * 3600 * 1000000LL)

/** 记下此刻的墙上时间，之后复位了能接回来。 */
static void time_snap_save(int64_t epoch)
{
    uint64_t rtc_us = esp_rtc_get_time_us();
    s_time_snap.magic = TIME_SNAP_MAGIC;
    s_time_snap.epoch = (uint32_t)epoch;
    s_time_snap.rtc_us_lo = (uint32_t)(rtc_us & UINT32_MAX);
    s_time_snap.rtc_us_hi = (uint32_t)(rtc_us >> 32);
}

/**
 * @brief 上电时用 RTC 快照把墙上时间接回来。
 *
 * 掉电、OTA 升级（IDF 会重置它自己那块 RTC 保留区）等情况下快照不可信，
 * 这时什么都不做 —— 交给联网校时。
 */
static void time_snap_restore(void)
{
    if (s_time_snap.magic != TIME_SNAP_MAGIC) {
        return; /* 掉过电，没有可用快照 */
    }

    uint64_t snap_us = ((uint64_t)s_time_snap.rtc_us_hi << 32) | s_time_snap.rtc_us_lo;
    uint64_t now_us = esp_rtc_get_time_us();
    if (now_us < snap_us) {
        ESP_LOGW(TAG, "RTC 快照不可信：读数比快照还早，放弃恢复");
        return;
    }

    int64_t elapsed_us = (int64_t)(now_us - snap_us);
    if (elapsed_us > TIME_SNAP_MAX_AGE_US) {
        ESP_LOGW(TAG, "RTC 快照不可信：已过去 %lld 秒，放弃恢复", (long long)(elapsed_us / 1000000));
        return;
    }

    int64_t epoch = (int64_t)s_time_snap.epoch + elapsed_us / 1000000;
    struct timeval tv = {.tv_sec = (time_t)epoch, .tv_usec = 0};
    settimeofday(&tv, NULL);
    s_time_valid = true;
    ESP_LOGI(TAG, "时间沿用上次校时（已过去 %lld 秒），没联网也能用了",
             (long long)(elapsed_us / 1000000));
}

/** 月份缩写 → 月份序号。 */
static int month_from_name(const char *m)
{
    static const char *const names[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    for (int i = 0; i < 12; i++) {
        if (strncmp(m, names[i], 3) == 0) {
            return i + 1;
        }
    }
    return 0;
}

/**
 * @brief 公历日期 → 天数（Howard Hinnant 的算法）。
 *
 * 不走 timegm/mktime —— 那两个依赖 TZ 环境变量与 libc 的时区实现，
 * 自己算只有 6 行，行为完全确定。
 */
static int64_t days_from_civil(int y, int m, int d)
{
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

/** 解析 HTTP 的 Date 头："Sun, 06 Nov 1994 08:49:37 GMT"。 */
static bool parse_http_date(const char *s, int64_t *out_epoch)
{
    int day = 0;
    int year = 0;
    int hh = 0;
    int mm = 0;
    int ss = 0;
    char mon[8] = {0};
    /* 跳过 "Sun,"，然后依次读 日 月 年 时:分:秒 */
    if (sscanf(s, "%*3[^,], %d %7s %d %d:%d:%d", &day, mon, &year, &hh, &mm, &ss) != 6) {
        return false;
    }
    int m = month_from_name(mon);
    if (m == 0 || day < 1 || day > 31 || year < 1970 || year > 2100) {
        return false;
    }
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) {
        return false;
    }
    int64_t days = days_from_civil(year, m, day);
    *out_epoch = days * 86400 + hh * 3600 + mm * 60 + ss; /* Date 头是 GMT */
    return true;
}

/**
 * @brief 取一次服务器时间。
 *
 * 不用 SNTP：`esp_netif_sntp` 常驻要占 24KB 堆（UDP socket + 收包线程 +
 * 收包缓冲），而堆一紧，mbedTLS 的握手就握不上 —— 它要 **16.7KB 连续**堆。
 * 表现是「连不上模型服务（检查设备能不能上外网）」，网络其实好好的。
 * 换成 HTTP 之后请求发完就 cleanup，常驻开销接近 0。
 *
 * @return true 这次校准成功了
 */
static bool http_fetch_time(void)
{
    esp_http_client_config_t cfg = {
        .url = CONFIG_AGENT_TIME_URL,
        .method = HTTP_METHOD_HEAD,
        .timeout_ms = 8000,
    };
    ESP_LOGI(TAG, "校时前：堆 %u 字节，最大连续块 %u 字节",
             (unsigned)heap_caps_get_free_size(0),
             (unsigned)heap_caps_get_largest_free_block(0));
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        ESP_LOGW(TAG, "校时：HTTP 客户端起不来");
        return false;
    }
    esp_http_client_set_header(client, "Connection", "close");

    bool synced = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        if (esp_http_client_fetch_headers(client) >= 0) {
            /* v6.1 里响应头要用 get_response_header（get_header 读的是请求头） */
            char *date = NULL;
            if (esp_http_client_get_response_header(client, "Date", &date) == ESP_OK &&
                date != NULL) {
                int64_t epoch = 0;
                if (parse_http_date(date, &epoch)) {
                    struct timeval tv = {.tv_sec = (time_t)epoch, .tv_usec = 0};
                    settimeofday(&tv, NULL);
                    s_time_valid = true;
                    time_snap_save(epoch); /* 记下这一刻，复位后好接回来 */
                    synced = true;
                    ESP_LOGI(TAG, "时间已校准（HTTP Date 头）：%s", date);
                } else {
                    ESP_LOGW(TAG, "校时：Date 头解析不了「%s」", date);
                }
            } else {
                ESP_LOGW(TAG, "校时：响应里没有 Date 头");
            }
        }
    } else {
        ESP_LOGW(TAG, "校时：连不上 %s", CONFIG_AGENT_TIME_URL);
    }
    esp_http_client_cleanup(client);
    return synced;
}

static void time_sync_task(void *arg);

/** 校时重试的定时器（失败才重试，成功就不再来）。 */
static esp_timer_handle_t s_time_retry_timer;

/** 重试回调。 */
static void time_retry_cb(void *arg)
{
    (void)arg;
    xTaskCreate(time_sync_task, "time_sync", 4096, NULL, 3, NULL);
}

/** 一次性校时任务：校完就把自己删掉，任务栈一起回收。 */
static void time_sync_task(void *arg)
{
    (void)arg;
    bool synced = http_fetch_time();
    if (!synced) {
        /* 这次没校上就 5 分钟后再试 —— 时间不对（哪怕是从 RTC 快照接回来的
           近似值），服务器证书都可能被判成「尚未生效」，握手必败。 */
        esp_timer_start_once(s_time_retry_timer, 5 * 60 * 1000000LL);
    }
    ESP_LOGI(TAG, "校时结束（当前时间 %lld，校时%s），剩余堆 %u",
             (long long)time(NULL), synced ? "成功" : "失败",
             (unsigned)esp_get_free_heap_size());
    vTaskDelete(NULL);
}

bool net_time_valid(void)
{
    return s_time_valid;
}

int64_t net_time_now(void)
{
    if (!s_time_valid) {
        return -1;
    }
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0) {
        return -1;
    }
    return (int64_t)tv.tv_sec;
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "WiFi 断开（reason=%d）", d->reason);

        /* 外网断了就把配网热点开回来，用户随时能连热点重新配网。
           但先等一会儿：STA 自己连回来了就别动热点，免得来回闪。 */
        ap_schedule_open();

        if (s_creds.ssid[0] == '\0') {
            /* 用户主动断开过：没有凭据，不重连 */
            s_state = NET_STATE_STOPPED;
            esp_timer_stop(s_retry_timer);
            return;
        }
        s_state = NET_STATE_WIFI_CONNECTING;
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

        ESP_LOGI(TAG, "WiFi 连上后：堆 %u 字节，最大连续块 %u 字节",
                 (unsigned)heap_caps_get_free_size(0),
                 (unsigned)heap_caps_get_largest_free_block(0));

        /* 有外网了就校时。设备不知道现在几点，「每天 22 点关灯」这类
           定时任务就建不了。校时跑在一次性任务里，跑完任务栈就回收了。 */
        xTaskCreate(time_sync_task, "time_sync", 4096, NULL, 3, NULL);

        /* 联网了就关掉配网热点，手机列表里少一个；
           外网一断上面的断开事件会延时把它开回来。 */
        esp_timer_stop(s_ap_timer);
        ap_enable(false);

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

/**
 * @brief 开/关配网热点。
 *
 * 靠切 WiFi 模式实现：只留 STA 时热点停止发信标，手机列表里少一个热点；
 * 切回 APSTA 热点重新拉起，固定 IP 和 DHCP 都还在。
 *
 * 顺序有讲究：**先切模式再下发热点配置** —— STA-only 模式下驱动不接受
 * `esp_wifi_set_config(WIFI_IF_AP, ...)`，调了会直接失败。
 */
static esp_err_t ap_enable(bool on)
{
    if (on == s_ap_on) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(on ? WIFI_MODE_APSTA : WIFI_MODE_STA), TAG,
                        "切换 WiFi 模式失败");

    s_ap_on = on;

    if (on) {
        /* 切回 APSTA 后把热点配置重新下发一遍，否则会退回默认配置 */
        esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &s_ap_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "重设热点配置失败: %s", esp_err_to_name(err));
        }

        /* DHCP 可能随热点停用一起停了，重新拉起（已启动会报错，忽略） */
        esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        if (ap != NULL) {
            esp_netif_dhcps_start(ap);
        }

        /* 热点回来了，强制门户的 DNS 也要跟着回来 */
        captive_dns_start();
    } else {
        /* 热点关了，强制门户 DNS 就没用了 ——
           不停的话白占 3KB 任务栈 + 一个 UDP socket，还每 100ms 醒一次。 */
        captive_dns_stop();
    }

    ESP_LOGI(TAG, "配网热点已%s", on ? "开启" : "关闭");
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

    /* 时区：国内固定 UTC+8。POSIX 的 TZ 写法里偏移量是反的，
       所以 UTC+8 写成 CST-8。 */
    setenv("TZ", "CST-8", 1);
    tzset();

    /* 没联网也先把时间接回来：复位不会清 RTC，掉电才会。
       放在这里是因为定时任务一开机就可能被创建，不能等到联网校时。 */
    time_snap_restore();

    /* AP 的固定 IP 必须在 WiFi 启动前设好 */
    ESP_RETURN_ON_ERROR(ap_set_static_ip(), TAG, "配置 AP 静态 IP 失败");

    creds_load();

    esp_timer_create_args_t time_retry_args = {
        .callback = time_retry_cb,
        .name = "time_retry",
    };
    ESP_ERROR_CHECK(esp_timer_create(&time_retry_args, &s_time_retry_timer));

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
    esp_timer_create_args_t disconnect_args = {
        .callback = disconnect_timer_cb,
        .name = "wifi_disconnect",
    };
    ESP_ERROR_CHECK(esp_timer_create(&disconnect_args, &s_disconnect_timer));
    esp_timer_create_args_t ap_args = {
        .callback = ap_timer_cb,
        .name = "wifi_ap",
    };
    ESP_ERROR_CHECK(esp_timer_create(&ap_args, &s_ap_timer));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));

    /* 凭据只由本模块的 NVS 管（agent_wifi 命名空间）。
       驱动默认会把自己那份 sta.ssid/sta.pswd 也存进 NVS 并在开机时自动重连，
       那会让「用户主动断开」在重启后失效，所以改成只存内存。 */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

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
    /* 留一份副本：切回 APSTA 模式后要重新下发 */
    s_ap_cfg = ap_cfg;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));

    ESP_LOGI(TAG, "启动 WiFi，启动前剩余堆 %u", (unsigned)esp_get_free_heap_size());
    ESP_ERROR_CHECK(esp_wifi_start());

    /* 射频启动后再设参数。发射功率 40 = 10dBm，尽量降低电流尖峰；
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
    esp_timer_stop(s_disconnect_timer);
    esp_wifi_disconnect();
    s_state = NET_STATE_STOPPED;
    return ESP_OK;
}

esp_err_t net_get_credentials(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    if (s_creds.ssid[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }
    if (ssid != NULL && ssid_len > 0) {
        snprintf(ssid, ssid_len, "%s", s_creds.ssid);
    }
    if (pass != NULL && pass_len > 0) {
        snprintf(pass, pass_len, "%s", s_creds.pass);
    }
    return ESP_OK;
}

esp_err_t net_disconnect(void)
{
    /* 先把响应发出去，500ms 后再真的断（否则浏览器收到空响应） */
    esp_timer_stop(s_retry_timer);
    esp_timer_stop(s_rollback_timer);
    esp_timer_stop(s_switch_timer);
    ESP_RETURN_ON_ERROR(esp_timer_start_once(s_disconnect_timer,
                                             WIFI_DISCONNECT_DELAY_MS * 1000), TAG,
                        "启动断开定时器失败");
    return ESP_OK;
}

bool net_ap_enabled(void)
{
    return s_ap_on;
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

esp_err_t net_get_access_ip(char *out, size_t len)
{
    ESP_RETURN_ON_FALSE(out != NULL && len >= 16, ESP_ERR_INVALID_ARG, TAG, "输出缓冲无效");
    if (net_sta_connected()) {
        return net_get_ip(out, len);
    }
    return net_get_ap_ip(out, len);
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

    /* 已经在连这个网、密码也一样：什么都不用做。
       切网会先断再连，实测要等一轮「重连 + 20 秒回滚」才恢复（三十多秒断网），
       用户不小心点一下已经连着的网络就白等。 */
    if (net_sta_connected() && strcmp(s_creds.ssid, ssid) == 0 &&
        strcmp(s_creds.pass, (password != NULL) ? password : "") == 0) {
        ESP_LOGI(TAG, "已经在连 %s，无需重连", ssid);
        return ESP_OK;
    }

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

/* ---------------------------------------------------------------- 扫描 */

static volatile bool s_scanning;
static portMUX_TYPE s_scan_mutex = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_scan_count;
static net_ap_t s_scan_list[NET_SCAN_MAX];

/** 按信号强度从强到弱排（插入排序，条数很少）。 */
static void scan_sort(void)
{
    for (int i = 1; i < s_scan_count; i++) {
        net_ap_t key = s_scan_list[i];
        int j = i - 1;
        while (j >= 0 && s_scan_list[j].rssi < key.rssi) {
            s_scan_list[j + 1] = s_scan_list[j];
            j--;
        }
        s_scan_list[j + 1] = key;
    }
}

static void scan_task(void *arg)
{
    (void)arg;
    wifi_ap_record_t records[NET_SCAN_MAX];
    uint16_t number = NET_SCAN_MAX;

    memset(records, 0, sizeof(records));

    /* 阻塞式扫描：这几秒射频被占，SoftAP 发不出信标，手机可能当场掉线。
       所以只在用户主动要列表时才触发，不在进页面时自动扫。 */
    esp_err_t err = esp_wifi_scan_start(NULL, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "扫描启动失败: %s", esp_err_to_name(err));
        goto done;
    }

    if (esp_wifi_scan_get_ap_records(&number, records) == ESP_OK) {
        int n = (number < NET_SCAN_MAX) ? number : NET_SCAN_MAX;
        int count = 0;
        for (int i = 0; i < n; i++) {
            /* SSID 不保证以 '\0' 结尾，拷 32 字节后手动补终止符 */
            memcpy(s_scan_list[count].ssid, records[i].ssid, sizeof(s_scan_list[count].ssid));
            s_scan_list[count].ssid[sizeof(s_scan_list[count].ssid) - 1] = '\0';
            if (s_scan_list[count].ssid[0] == '\0') {
                continue; /* 隐藏 SSID，列表里不显示 */
            }
            s_scan_list[count].rssi = records[i].rssi;
            s_scan_list[count].locked = (records[i].authmode != WIFI_AUTH_OPEN);
            count++;
        }

        /* 同名 SSID 只留信号最强的那个：
           2.4G 与 5G 用同一个名字时会扫到两条，列表里重复很难看。 */
        for (int i = 0; i < count; i++) {
            for (int j = i + 1; j < count; j++) {
                if (strcmp(s_scan_list[i].ssid, s_scan_list[j].ssid) != 0) {
                    continue;
                }
                if (s_scan_list[j].rssi > s_scan_list[i].rssi) {
                    s_scan_list[i] = s_scan_list[j];
                }
                s_scan_list[j] = s_scan_list[--count];
                j--;
            }
        }
        portENTER_CRITICAL(&s_scan_mutex);
        s_scan_count = count;
        portEXIT_CRITICAL(&s_scan_mutex);
        scan_sort();
        ESP_LOGI(TAG, "扫描到 %d 个热点", count);
    }

    esp_wifi_scan_stop();

done:
    s_scanning = false;
    vTaskDelete(NULL);
}

esp_err_t net_scan_start(void)
{
    if (s_scanning) {
        return ESP_ERR_INVALID_STATE;
    }
    s_scanning = true;
    s_scan_count = 0;

    if (xTaskCreate(scan_task, "net_scan", 4096, NULL, 4, NULL) != pdPASS) {
        s_scanning = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

int net_scan_get(net_ap_t *out, int max, bool *scanning)
{
    if (scanning != NULL) {
        *scanning = s_scanning;
    }
    if (out == NULL || max <= 0) {
        return 0;
    }

    int count;
    portENTER_CRITICAL(&s_scan_mutex);
    count = s_scan_count;
    int n = (count < max) ? count : max;
    for (int i = 0; i < n; i++) {
        out[i] = s_scan_list[i];
    }
    portEXIT_CRITICAL(&s_scan_mutex);
    return n;
}
