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

static const char *TAG = "app_main";

void app_main(void)
{
    ESP_LOGI(TAG, "==== agent_terminal 启动 ====");

    /* 板级：LED、按键、共享 I2C 总线 */
    ESP_ERROR_CHECK(bsp_init());

    /* 显示屏：排在音频之前，先把屏幕通路验证掉 */
    if (display_init() == ESP_OK) {
        /* 临时：扫描 8 种 MADCTL 方向组合，每种停 4 秒并刷测试图。
           测试图带四个不同颜色、位置明确的标记块（上偏左红 上偏右绿 左中蓝 下中黄），
           配合档位号黑点，一次定出方向与镜像。 */
        ESP_ERROR_CHECK(display_start_orientation_scan());
    } else {
        ESP_LOGE(TAG, "显示屏初始化失败，继续启动以便观察日志");
    }

    /* 音频：ES8311 + I2S + 功放使能 */
    // ESP_ERROR_CHECK(audio_init()); /* TODO: 音频 I2S 初始化会 panic，点亮屏幕期间临时跳过 */

    /* 外设 */
    ESP_ERROR_CHECK(sensor_init());
    ESP_ERROR_CHECK(relay_init());

    /* 网络与智能体链路
     * 临时：WiFi 整个不启。net_init() 内部就调了 esp_wifi_start()，
     * 射频校准（phy_init）的电流尖峰会把 3.3V 轨拉塌 → 棕断复位
     * → USB 重新枚举 → 串口反复掉线。排查显示问题期间先整个跳过，等换好供电再放开。 */
    // ESP_ERROR_CHECK(net_init());
    // ESP_ERROR_CHECK(net_start());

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
