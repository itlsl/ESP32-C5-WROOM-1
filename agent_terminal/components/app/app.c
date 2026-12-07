/**
 * @file app.c
 * @brief 应用层状态机实现。
 */
#include "app.h"

#include <stdio.h>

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
    /* BOOT 键已经让给 factory_reset —— 开机后长按 8 秒 = 请求恢复出厂。
     * 原来那套「按一下切一次状态」没法再用了：长按会连着切好几次状态，
     * 两边抢同一个键。
     *
     * 现在退化成后台保活，等唤醒词检测（还没接）来驱动状态迁移。
     * 栈从 3072 降到 2048：函数里已经没有大局部变量了，
     * 堆本来就紧（TLS 握手要 16.7KB 连续块），别白占 1KB。 */
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

esp_err_t app_init(void)
{
    ESP_LOGI(TAG, "应用层初始化");
    BaseType_t ret = xTaskCreate(app_task, "app_task", 2048, NULL, 5, NULL);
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

void app_state_set(app_state_t state)
{
    set_state(state);
}
