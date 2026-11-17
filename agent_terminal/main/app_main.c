/**
 * @file app_main.c
 * @brief agent_terminal 入口：按依赖顺序初始化各组件，然后交给应用层状态机。
 */
#include <stdio.h>

#include "app.h"
#include "audio.h"
#include "bsp.h"
#include "display.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net.h"
#include "relay.h"
#include "sensor.h"
#include "ui.h"
#include "web.h"

static const char *TAG = "app_main";

void app_main(void)
{
    ESP_LOGI(TAG, "==== agent_terminal 启动 ====");

    /* 板级：LED、按键、共享 I2C 总线 */
    ESP_ERROR_CHECK(bsp_init());

    /* 显示屏：排在音频之前，先把屏幕通路验证掉 */
    if (display_init() == ESP_OK) {
        ESP_LOGI(TAG, "显示屏初始化完成");
    } else {
        ESP_LOGE(TAG, "显示屏初始化失败，继续启动以便观察日志");
    }

    /* 音频：ES8311 + I2S + 功放使能 */
    // ESP_ERROR_CHECK(audio_init()); /* TODO: 音频 I2S 初始化会 panic，点亮屏幕期间临时跳过 */

    /* 外设 */
    ESP_ERROR_CHECK(sensor_init());
    ESP_ERROR_CHECK(relay_init());

    /* 屏幕交给 UI 任务：仪表盘页 10 秒（温度每 3 秒刷新）与小智页 3 秒轮播。
     * 放在外设初始化之后，任务第一帧就能读到真实的继电器状态。 */
    ESP_ERROR_CHECK(ui_start());

    /* 网络：APSTA（配网热点 + 手机热点）+ 本地 Web。
     *
     * 先等首帧刷完再开 WiFi：射频校准是全程电流尖峰最大的时刻，
     * 与整屏刷屏叠加容易把 3.3V 轨拉低触发棕断复位。
     * net_init() 内部已把发射功率压到 2dBm 并开 modem sleep 削峰。 */
    vTaskDelay(pdMS_TO_TICKS(500));
    ESP_ERROR_CHECK(net_init());
    ESP_ERROR_CHECK(net_start());
    ESP_ERROR_CHECK(web_start());

    /* 背光：临时全关。R15 短接成 0Ω 后背光是 200~300mA 无阻流负载，
     * 与 WiFi 尖峰叠加会再次压塌 3.3V 轨。排查显示问题期间先不点。 */
    // ESP_ERROR_CHECK(display_backlight_set(true));

    /* 应用状态机 */
    ESP_ERROR_CHECK(app_init());

    bsp_led_set(true);

    /* 临时：背光 PWM 自检 —— 逐档点亮 5% → 10% → 默认占空比，扫 3 轮，最后停在默认占空比。
       只在安全占空比范围内扫：R15 短接成 0Ω 后，100% 占空比是持续 200~300mA，会烧背光。 */
    // static const uint8_t duties[] = {5, 10, BSP_BACKLIGHT_DEFAULT_DUTY};
    // for (int round = 0; round < 3; round++) {
    //     for (int i = 0; i < 3; i++) {
    //         ESP_ERROR_CHECK(bsp_backlight_set_duty(duties[i]));
    //         vTaskDelay(pdMS_TO_TICKS(600));
    //     }
    // }
    // ESP_ERROR_CHECK(bsp_backlight_set_duty(BSP_BACKLIGHT_DEFAULT_DUTY));

    ESP_LOGI(TAG, "==== 初始化完成 ====");
}
