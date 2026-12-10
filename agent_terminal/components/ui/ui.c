/**
 * @file ui.c
 * @brief UI 任务：采集状态 → 合成仪表盘 → 刷屏。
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
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "llm.h"
#include "net.h"
#include "relay.h"
#include "sensor.h"
#include "taskmgr.h"
#include "ui_draw.h"

static const char *TAG = "ui";

/* 刷新节奏 */
#define UI_TEMP_REFRESH_MS 1000 /* 仪表盘刷新间隔：秒数要连续走，所以是 1 秒 */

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

    /* 眼睛颜色跟着任务栏走：空 → 白，有任务不打架 → 绿，有打架的 → 红 */
    if (task_count() == 0) {
        st->eye_color = UI_EYE_WHITE;
    } else if (task_has_conflict()) {
        st->eye_color = UI_EYE_RED;
    } else {
        st->eye_color = UI_EYE_GREEN;
    }
}

/** 上一次整帧采集到的状态 —— 眨眼时直接复用，不重新读 NVS / 采 ADC。 */
static ui_state_t s_state;

/**
 * @brief 合成并刷屏幕上的 [y0, y1) 这一段。
 *
 * 整帧就是 `draw_region(st, 0, DISPLAY_HEIGHT)`。眨眼时只刷眼睛所在的那 3 带 ——
 * 每带合成时都会把整屏内容画一遍（窗口外丢弃），所以局部刷出来和整帧一致，
 * 但合成+刷屏的工作量只有整帧的 1/12。
 */
static esp_err_t draw_region(const ui_state_t *st, int y0, int y1)
{
    esp_err_t err = ESP_OK;
    for (int y = y0; y < y1; y += UI_DRAW_BAND_ROWS) {
        int rows = UI_DRAW_BAND_ROWS;
        if (y + rows > DISPLAY_HEIGHT) {
            rows = DISPLAY_HEIGHT - y;
        }
        ui_draw_dashboard_band(s_band, st, y, rows);
        err = display_push_band(y, rows, s_band);
        if (err != ESP_OK) {
            break;
        }
    }
    return err;
}

/**
 * @brief 合成并刷一屏仪表盘。
 */
static esp_err_t draw_dashboard(void)
{
    ui_state_t st;
    collect_state(&s_state); /* 存一份给眨眼复用 */
    st = s_state;

    int64_t t0 = esp_timer_get_time();
    esp_err_t err = draw_region(&st, 0, DISPLAY_HEIGHT);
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
        static uint8_t s_last_eye = 0xFF;
        int8_t relay = (int8_t)((st.relay_on[0] ? 1 : 0) | (st.relay_on[1] ? 2 : 0));
        if (relay != s_last_relay || strcmp(s_last_ip, st.ip) != 0 ||
            strcmp(s_last_brand, st.brand) != 0 || st.eye_color != s_last_eye) {
            char temp_txt[16];
            if (st.temp_valid) {
                snprintf(temp_txt, sizeof(temp_txt), "%.1f", (double)st.temperature);
            } else {
                snprintf(temp_txt, sizeof(temp_txt), "--");
            }
            ESP_LOGI(TAG, "仪表盘：%s %s，%s℃，继电器 %d/%d，眼睛%s，IP %s（%s）",
                     st.date_text, st.time_text, temp_txt, st.relay_on[0] ? 1 : 0,
                     st.relay_on[1] ? 1 : 0,
                     st.eye_color == UI_EYE_RED ? "红" : (st.eye_color == UI_EYE_GREEN ? "绿" : "白"),
                     st.ip, st.wifi_connected ? "已联网" : "未联网");
            s_last_eye = st.eye_color;
            s_last_relay = relay;
            snprintf(s_last_ip, sizeof(s_last_ip), "%s", st.ip);
            snprintf(s_last_brand, sizeof(s_last_brand), "%s", st.brand);
        }
    }
    return err;
}

/* 眨眼节奏：3~6 秒一次，四分之一概率连眨两下 —— 人就是这么眨的 */
#define UI_BLINK_MIN_MS 3000
#define UI_BLINK_MAX_MS 6000
#define UI_BLINK_FRAME_MS 22 /* 每一帧之间的间隔，整次眨眼约 154ms */
#define UI_BLINK_DOUBLE_PCT 25

/* 眨眼时眼睛半轴高度的变化：闭得快（3 帧）→ 睁得慢（3 帧）—— 真人也是这样。
 * 睁眼状态是 15，第一帧 12 已经明显在往下走。 */
static const int8_t k_blink_frames[] = {12, 8, 4, 1, 3, 7, 11};
#define UI_BLINK_FRAMES (sizeof(k_blink_frames) / sizeof(k_blink_frames[0]))

/* 眨眼时只重画眼睛所在的 30 行（y 145~174，覆盖 ry=15 的完整眼睛），
 * 合成进一块专用缓冲后**一次刷屏**。
 *
 * ★ 为什么不用整帧那套「10 行一带」：实测每带刷屏要 6.75ms，其中绝大部分是
 *   `esp_lcd_panel_draw_bitmap` 重设地址窗口 + 等 DMA 完成的固定开销
 *   （7200 字节 / 6.75ms ≈ 1MB/s，而 QSPI 80MHz×4 理论有 40MB/s）。
 *   眨一次眼刷 4 带就是 27ms，帧间隔 45ms 时看着就卡。
 *   合成 3 带 + 一次刷屏，实测每帧 3~5ms，帧间隔才敢压到 22ms。 */
#define UI_BLINK_Y0 145
#define UI_BLINK_ROWS 30

/** 眨眼专用缓冲：30 行 × 360 × 2 = 21600 字节。 */
static uint16_t s_blink_buf[DISPLAY_WIDTH * UI_BLINK_ROWS];

/** 下一次眨眼的时刻（esp_timer 毫秒）。 */
static int64_t s_next_blink_ms;

/** 排下一次眨眼：随机间隔，偶尔连眨。 */
static void blink_schedule(int64_t now_ms, bool again)
{
    int64_t gap = UI_BLINK_MIN_MS + (int64_t)(esp_random() % (UI_BLINK_MAX_MS - UI_BLINK_MIN_MS));
    if (again) {
        gap = UI_BLINK_FRAME_MS * UI_BLINK_FRAMES + 120; /* 连眨：上一次眨完立刻再眨 */
    }
    s_next_blink_ms = now_ms + gap;
}

/**
 * @brief 眨一次眼：逐帧把眼睛压扁再放开，只刷眼睛所在的那几带。
 *
 * ★ **不重新采集状态** —— 眨眼只动眼睛，日期/时间/IP/温度/继电器全都不变，
 * 直接复用上一次整帧的 `s_state`。`collect_state()` 里要读 NVS（模型名）
 * 和采 ADC（温度），眨一次眼调 5 遍纯属浪费，那才是眨眼的真实瓶颈。
 */
static void blink_once(void)
{
    for (size_t i = 0; i < UI_BLINK_FRAMES; i++) {
        ui_state_t st = s_state;
        st.eye_ry = k_blink_frames[i];

        /* 逐带合成进 s_blink_buf 的对应位置，然后一次刷屏 */
        for (int b = 0; b < UI_BLINK_ROWS / UI_DRAW_BAND_ROWS; b++) {
            int y = UI_BLINK_Y0 + b * UI_DRAW_BAND_ROWS;
            ui_draw_dashboard_band(s_blink_buf + (size_t)b * UI_DRAW_BAND_ROWS * DISPLAY_WIDTH, &st, y,
                                   UI_DRAW_BAND_ROWS);
        }
        display_push_band(UI_BLINK_Y0, UI_BLINK_ROWS, s_blink_buf);

        vTaskDelay(pdMS_TO_TICKS(UI_BLINK_FRAME_MS));
    }
}

static void ui_task(void *arg)
{
    (void)arg;

    blink_schedule(esp_timer_get_time() / 1000, false);

    /* 仪表盘常驻，不再整屏轮播小智图 —— logo 已经缩小放在区域 2（模型名上方）。
       整帧每秒一次；眨眼时插在两次整帧之间，只刷眼睛那几带。 */
    for (;;) {
        draw_dashboard();

        int64_t now = esp_timer_get_time() / 1000;
        int64_t until_blink = s_next_blink_ms - now;
        if (until_blink >= UI_TEMP_REFRESH_MS) {
            vTaskDelay(pdMS_TO_TICKS(UI_TEMP_REFRESH_MS));
            continue;
        }
        if (until_blink > 0) {
            vTaskDelay(pdMS_TO_TICKS(until_blink));
        }

        blink_once();
        bool again = (esp_random() % 100) < UI_BLINK_DOUBLE_PCT;
        if (again) {
            vTaskDelay(pdMS_TO_TICKS(120));
            blink_once();
        }
        blink_schedule(esp_timer_get_time() / 1000, false);
    }
}

esp_err_t ui_start(void)
{
    /* 分区缓冲**只申请一次并常驻**。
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
    ESP_LOGI(TAG, "UI 任务已启动（仪表盘常驻，每 %dms 刷新），分区缓冲 %u 字节，剩余堆 %u",
             UI_TEMP_REFRESH_MS, (unsigned)UI_BAND_BYTES, (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}
