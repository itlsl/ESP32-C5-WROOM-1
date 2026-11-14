/**
 * @file sensor.c
 * @brief 温度采集实现。型号未定，当前只提供接口骨架。
 */
#include "sensor.h"

#include "bsp.h"
#include "esp_log.h"

static const char *TAG = "sensor";

esp_err_t sensor_init(void)
{
    ESP_LOGI(TAG, "温度采集模块初始化（型号未定，等待接入）");
    return ESP_OK;
}

esp_err_t sensor_read_temperature(float *out_celsius)
{
    (void)out_celsius;
    ESP_LOGW(TAG, "温度传感器型号未定，读数接口暂未实现");
    return ESP_ERR_NOT_SUPPORTED;
}
