/**
 * @file ui.c
 * @brief UI 任务：采集状态 → 合成仪表盘 → 刷屏，与小智页轮播。
 */
#include "ui.h"

#include <math.h>
#include <string.h>

#include "display.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net.h"
#include "relay.h"
#include "sensor.h"
#include "ui_draw.h"

static const char *TAG = "ui";

/* 轮播节奏 */
#define UI_TERMINAL_HOLD_MS 12000 /* 终端仪表盘页显示时长 */
#define UI_TEMP_REFRESH_MS 3000   /* 温度刷新间隔（仪表盘页内） */
#define UI_XIAOZHI_HOLD_MS 3000   /* 小智全屏页显示时长 */

#define UI_BAND_BYTES ((size_t)DISPLAY_WIDTH * UI_DRAW_BAND_ROWS * sizeof(uint16_t))

/* 分区缓冲：只申请一次，常驻，仪表盘页与小智页共用。
 * 一帧分 UI_DRAW_BAND_ROWS 行一带合成、一带一刷，不再需要 259KB 整帧缓冲。 */
static uint16_t *s_band;

/**
 * @brief 模拟温度。
 *
 * 温度模块型号未定（sensor_read_temperature 一直返回 ESP_ERR_NOT_SUPPORTED），
 * 先用一条缓慢起伏的曲线顶着，接口一通就能换真值。
 */
static float simulated_temperature(uint64_t uptime_ms)
{
    double t = (double)uptime_ms / 1000.0;
    return 24.0f + 1.5f * (float)sin(t / 23.0) + 0.4f * (float)sin(t / 7.0);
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

    float temp;
    if (sensor_read_temperature(&temp) == ESP_OK) {
        st->temperature = temp;
    } else {
        st->temperature = simulated_temperature(esp_timer_get_time() / 1000);
    }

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
        ESP_LOGI(TAG, "仪表盘已刷：%.1f℃，继电器 %d/%d，IP %s",
                 (double)st.temperature, st.relay_on[0] ? 1 : 0, st.relay_on[1] ? 1 : 0, st.ip);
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
        /* 终端仪表盘页：显示 12 秒，温度在第 3、6、9 秒各刷新一次 */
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
    s_band = heap_caps_malloc(UI_BAND_BYTES, MALLOC_CAP_INTERNAL);
    if (s_band == NULL) {
        ESP_LOGE(TAG, "分区缓冲申请失败（要 %u 字节），当前空闲 %u，最大连续块 %u",
                 (unsigned)UI_BAND_BYTES, (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ret = xTaskCreate(ui_task, "ui", 4096, NULL, 5, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "UI 任务创建失败");
        heap_caps_free(s_band);
        s_band = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "UI 任务已启动（仪表盘 %dms / 温度 %dms / 小智页 %dms），分区缓冲 %u 字节，剩余堆 %u",
             UI_TERMINAL_HOLD_MS, UI_TEMP_REFRESH_MS, UI_XIAOZHI_HOLD_MS,
             (unsigned)UI_BAND_BYTES, (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}
