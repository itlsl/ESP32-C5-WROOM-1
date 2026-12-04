/**
 * @file ui.c
 * @brief UI 任务：采集状态 → 合成仪表盘 → 刷屏，与小智页轮播。
 */
#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "display.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "llm.h"
#include "net.h"
#include "relay.h"
#include "sensor.h"
#include "ui_draw.h"

static const char *TAG = "ui";

/* 轮播节奏 */
#define UI_TERMINAL_HOLD_MS 12000 /* 终端仪表盘页显示时长 */
#define UI_TEMP_REFRESH_MS 1000   /* 仪表盘刷新间隔：秒数要连续走，所以是 1 秒 */
#define UI_XIAOZHI_HOLD_MS 3000   /* 小智全屏页显示时长 */

#define UI_BAND_BYTES ((size_t)DISPLAY_WIDTH * UI_DRAW_BAND_ROWS * sizeof(uint16_t))

/* 分区缓冲：只申请一次，常驻，仪表盘页与小智页共用。
 * 一帧分 UI_DRAW_BAND_ROWS 行一带合成、一带一刷，不再需要 259KB 整帧缓冲。 */
/**
 * 分区缓冲本体。
 *
 * ★ 放在静态区（BSS）而不是从堆上 malloc：
 *   从堆上拿 28.8KB 会把堆切成两半，「最大连续块」随之变小 ——
 *   而 TLS 握手需要**连续**的大块（mbedTLS 上下文 16.7KB + PSA 的密钥工作区），
 *   拿不到就报 -0x7200（HW_ACCEL_FAILED），表现为「连不上模型服务」。
 *   静态数组同样占内部 RAM，但不会在堆里切一刀。
 */
static uint16_t s_band_buf[UI_BAND_BYTES / sizeof(uint16_t)];
static uint16_t *s_band = s_band_buf;

/**
 * @brief 从模型名里挑出品牌名。
 *
 * 模型名形如「厂商-系列-规格」（MiniMax-M3.1-Flash、deepseek-chat、glm-4-flash），
 * 取第一段再规范成厂商自己的写法。表里没有的按「首字母大写」兜底。
 *
 * @param model 完整模型名
 * @param out   输出品牌名
 * @param len   输出缓冲长度
 */
static void brand_from_model(const char *model, char *out, size_t len)
{
    static const struct {
        const char *lower; /*!< 小写形式，用来比对 */
        const char *shown; /*!< 厂商自己的写法 */
    } known[] = {
        {"minimax", "MiniMax"}, {"deepseek", "DeepSeek"}, {"glm", "GLM"},
        {"kimi", "Kimi"},       {"qwen", "Qwen"},          {"doubao", "Doubao"},
    };

    /* 第一段：到第一个分隔符为止 */
    size_t n = 0;
    while (model[n] != '\0' && model[n] != '-' && model[n] != '_' && model[n] != ' ') {
        n++;
    }
    if (n == 0) {
        snprintf(out, len, "?");
        return;
    }
    if (n >= len) {
        n = len - 1;
    }

    char lower[16];
    for (size_t i = 0; i < n; i++) {
        lower[i] = (char)((model[i] >= 'A' && model[i] <= 'Z') ? model[i] + 32 : model[i]);
    }
    lower[n] = '\0';

    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strcmp(lower, known[i].lower) == 0) {
            snprintf(out, len, "%s", known[i].shown);
            return;
        }
    }

    /* 不认识：首字母大写、其余小写 */
    snprintf(out, len, "%s", lower);
    out[0] = (char)(out[0] - 32);
}

/**
 * @brief 把设备当前时间格式化成日期与时间两行文本。
 *
 * 时间来自 net：联网校准时准确，没网时由 RTC 快照接回，掉电后还没联网
 * 就真的不知道 —— 那时给占位符，不显示 1970 年骗人。
 */
static void collect_time(ui_state_t *st)
{
    int64_t now = net_time_now();
    if (now < 0) {
        snprintf(st->date_text, sizeof(st->date_text), "----/--/--");
        snprintf(st->time_text, sizeof(st->time_text), "--:--:--");
        return;
    }

    time_t t = (time_t)now;
    struct tm tm;
    localtime_r(&t, &tm); /* TZ 已在 net_init 里设成 CST-8 */
    snprintf(st->date_text, sizeof(st->date_text), "%04d-%02d-%02d",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    snprintf(st->time_text, sizeof(st->time_text), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
}

/**
 * @brief 采集一屏要显示的状态。
 */
static void collect_state(ui_state_t *st)
{
    memset(st, 0, sizeof(*st));

    net_state_t ns = net_state();
    st->wifi_connected = (ns == NET_STATE_WIFI_CONNECTED || ns == NET_STATE_TRANSPORT_CONNECTING ||
                          ns == NET_STATE_CONNECTED);
    /* 没连上外网就显示配网热点的固定 IP（10.10.10.10）——
       用户照着这个地址连热点、开浏览器就能配网。 */
    st->has_ip = (net_get_access_ip(st->ip, sizeof(st->ip)) == ESP_OK);
    if (!st->has_ip) {
        strcpy(st->ip, "0.0.0.0");
    }

    collect_time(st);

    char url[128];
    char model[64];
    if (llm_get_endpoint(url, sizeof(url), model, sizeof(model)) == ESP_OK && model[0] != '\0') {
        brand_from_model(model, st->brand, sizeof(st->brand));
    } else {
        snprintf(st->brand, sizeof(st->brand), "NO MODEL");
    }

    float temp;
    st->temp_valid = (sensor_read_temperature(&temp) == ESP_OK);
    st->temperature = st->temp_valid ? temp : 0.0f;

    st->relay_on[0] = relay_get(RELAY_1);
    st->relay_on[1] = relay_get(RELAY_2);
}

/**
 * @brief 合成并刷一屏仪表盘。
 */
static esp_err_t draw_dashboard(void)
{
    ui_state_t st;
    collect_state(&st);

    int64_t t0 = esp_timer_get_time();
    esp_err_t err = ESP_OK;
    for (int y = 0; y < DISPLAY_HEIGHT; y += UI_DRAW_BAND_ROWS) {
        int rows = UI_DRAW_BAND_ROWS;
        if (y + rows > DISPLAY_HEIGHT) {
            rows = DISPLAY_HEIGHT - y;
        }
        ui_draw_dashboard_band(s_band, &st, y, rows);
        err = display_push_band(y, rows, s_band);
        if (err != ESP_OK) {
            break;
        }
    }
    int64_t t1 = esp_timer_get_time();
    if (t1 - t0 > 1000000) { /* 整帧超过 1 秒才打印，正常是几百毫秒以内 */
        ESP_LOGW(TAG, "整帧合成+刷屏耗时 %lldms", (long long)((t1 - t0) / 1000));
    }

    if (err == ESP_OK) {
        /* 现在每秒刷一帧，日志不能跟着每秒打 —— 只在显示内容真变了时才说一句。
           温度缓变、秒数一直在走，都不算「变了」；IP / 继电器 / 品牌才算。 */
        static char s_last_ip[16];
        static char s_last_brand[16];
        static int8_t s_last_relay = -1;
        int8_t relay = (int8_t)((st.relay_on[0] ? 1 : 0) | (st.relay_on[1] ? 2 : 0));
        if (relay != s_last_relay || strcmp(s_last_ip, st.ip) != 0 ||
            strcmp(s_last_brand, st.brand) != 0) {
            char temp_txt[16];
            if (st.temp_valid) {
                snprintf(temp_txt, sizeof(temp_txt), "%.1f", (double)st.temperature);
            } else {
                snprintf(temp_txt, sizeof(temp_txt), "--");
            }
            ESP_LOGI(TAG, "仪表盘：%s %s，%s℃，继电器 %d/%d，IP %s（%s）",
                     st.date_text, st.time_text, temp_txt, st.relay_on[0] ? 1 : 0,
                     st.relay_on[1] ? 1 : 0, st.ip, st.wifi_connected ? "已联网" : "未联网");
            s_last_relay = relay;
            snprintf(s_last_ip, sizeof(s_last_ip), "%s", st.ip);
            snprintf(s_last_brand, sizeof(s_last_brand), "%s", st.brand);
        }
    }
    return err;
}

/**
 * @brief 刷一屏小智图。
 */
static esp_err_t draw_logo_page(void)
{
    for (int y = 0; y < DISPLAY_HEIGHT; y += UI_DRAW_BAND_ROWS) {
        int rows = UI_DRAW_BAND_ROWS;
        if (y + rows > DISPLAY_HEIGHT) {
            rows = DISPLAY_HEIGHT - y;
        }
        ESP_RETURN_ON_ERROR(display_copy_logo_band(y, rows, s_band), TAG, "取内嵌图失败");
        ESP_RETURN_ON_ERROR(display_push_band(y, rows, s_band), TAG, "刷分区失败");
    }
    return ESP_OK;
}

static void ui_task(void *arg)
{
    (void)arg;

    for (;;) {
        /* 终端仪表盘页：显示 12 秒，每秒刷新一次（秒数要连续走） */
        int64_t start = esp_timer_get_time() / 1000; /* 毫秒 */
        for (;;) {
            draw_dashboard();

            int64_t elapsed = esp_timer_get_time() / 1000 - start;
            /* 下一次刷新就会越过 12 秒，就停在最后一次刷新点上 */
            if (elapsed + UI_TEMP_REFRESH_MS >= UI_TERMINAL_HOLD_MS) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(UI_TEMP_REFRESH_MS));
        }

        /* 把这一页剩下的时间补满，再切到小智页 */
        int64_t remain = UI_TERMINAL_HOLD_MS - (esp_timer_get_time() / 1000 - start);
        if (remain > 0) {
            vTaskDelay(pdMS_TO_TICKS(remain));
        }

        /* 小智页：显示 3 秒 */
        draw_logo_page();
        vTaskDelay(pdMS_TO_TICKS(UI_XIAOZHI_HOLD_MS));
    }
}

esp_err_t ui_start(void)
{
    /* 分区缓冲**只申请一次并常驻**，两页共用。
     *
     * 一帧 360×40×2 = 28800 字节，比原来的 259200 字节整帧缓冲省 230KB，
     * 留给 WiFi / 音频。申请一次后不再释放，避免 ESP-IDF 堆的碎片问题。
     */

    BaseType_t ret = xTaskCreate(ui_task, "ui", 4096, NULL, 5, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "UI 任务创建失败");
        s_band = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "UI 任务已启动（仪表盘 %dms / 温度 %dms / 小智页 %dms），分区缓冲 %u 字节，剩余堆 %u",
             UI_TERMINAL_HOLD_MS, UI_TEMP_REFRESH_MS, UI_XIAOZHI_HOLD_MS,
             (unsigned)UI_BAND_BYTES, (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}
