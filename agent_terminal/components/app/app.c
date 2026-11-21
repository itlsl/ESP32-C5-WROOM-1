/**
 * @file app.c
 * @brief 应用层状态机实现。
 */
#include "app.h"

#include <stdio.h>

#include "bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app";

static app_state_t s_state = APP_STATE_IDLE;

const char *app_state_name(app_state_t state)
{
    switch (state) {
    case APP_STATE_IDLE:
        return "待机";
    case APP_STATE_LISTENING:
        return "聆听";
    case APP_STATE_THINKING:
        return "思考";
    case APP_STATE_EXECUTING:
        return "执行";
    case APP_STATE_SPEAKING:
        return "播报";
    case APP_STATE_ERROR:
        default:
        return "错误";
    }
}

static void set_state(app_state_t state)
{
    if (s_state == state) {
        return;
    }
    ESP_LOGI(TAG, "状态: %s -> %s", app_state_name(s_state), app_state_name(state));
    s_state = state;
}

static void app_task(void *arg)
{
    (void)arg;
    /* 骨架阶段用 BOOT 键手动触发一次会话，验证状态机流转；
     * 后续接入唤醒词与语音链路后由事件驱动，这里退化为后台保活。 */
    while (true) {
        if (bsp_key_boot_pressed()) {
            switch (s_state) {
            case APP_STATE_IDLE:
                set_state(APP_STATE_LISTENING);
                break;
            case APP_STATE_LISTENING:
                set_state(APP_STATE_THINKING);
                break;
            case APP_STATE_THINKING:
                set_state(APP_STATE_SPEAKING);
                break;
            case APP_STATE_SPEAKING:
                set_state(APP_STATE_IDLE);
                break;
            default:
                set_state(APP_STATE_IDLE);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

esp_err_t app_init(void)
{
    ESP_LOGI(TAG, "应用层初始化");
    BaseType_t ret = xTaskCreate(app_task, "app_task", 3072, NULL, 5, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "创建 app_task 失败");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

app_state_t app_state(void)
{
    return s_state;
}
