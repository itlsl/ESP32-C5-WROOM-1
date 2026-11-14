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
#include "net.h"
#include "relay.h"
#include "sensor.h"

static const char *TAG = "app_main";

void app_main(void)
{
    ESP_LOGI(TAG, "==== agent_terminal 启动 ====");

    /* 板级：LED、按键、共享 I2C 总线 */
    ESP_ERROR_CHECK(bsp_init());

    /* 音频：ES8311 + I2S + 功放使能 */
    ESP_ERROR_CHECK(audio_init());

    /* 外设 */
    ESP_ERROR_CHECK(display_init());
    ESP_ERROR_CHECK(sensor_init());
    ESP_ERROR_CHECK(relay_init());

    /* 网络与智能体链路 */
    ESP_ERROR_CHECK(net_init());
    ESP_ERROR_CHECK(net_start());

    /* 应用状态机 */
    ESP_ERROR_CHECK(app_init());

    bsp_led_set(true);
    ESP_LOGI(TAG, "==== 初始化完成 ====");
}
