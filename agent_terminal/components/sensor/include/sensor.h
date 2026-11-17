/**
 * @file sensor.h
 * @brief 温度采集接口。传感器型号未定，先固化 I2C 通道与读数接口。
 *
 * 硬件：原理图「IIC 接口」测试点 TP7(SCL) / TP8(SDA) 与 ES8311 共用同一条 I2C 总线，
 * 温度采集模块从这里并接。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化温度采集模块。模块未接入时返回 ESP_ERR_NOT_FOUND。 */
esp_err_t sensor_init(void);

/** 读取一次温度（摄氏度）。模块未接入或型号未定时返回 ESP_ERR_NOT_SUPPORTED。 */
esp_err_t sensor_read_temperature(float *out_celsius);

#ifdef __cplusplus
}
#endif
