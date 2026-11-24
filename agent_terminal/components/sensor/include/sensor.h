/**
 * @file sensor.h
 * @brief 温度采集接口：NTC 热敏电阻接在板边 CN1。
 *
 * 硬件：CN1.2 = IO4（ADC1_CH3），CN1.1 = GND；板载 R18(10kΩ) 把 IO4 上拉到 3V3，
 * 温度传感器（NTC B395010K）插在 CN1 上构成分压。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 初始化温度采集（配置 ADC1 与 IO4 通道，并拉起采样任务）。传感器没插不算失败。
 */
esp_err_t sensor_init(void);

/**
 * 取最近一次滤波后的温度（摄氏度）。不阻塞，直接读缓存。
 *
 * 采样由内部任务按 1 秒周期做（中位数 + 一阶低通），与调用频率无关。
 *
 * @return ESP_OK 成功；ESP_ERR_NOT_FOUND 尚无有效读数（刚开机，或传感器没插/开路/短路）。
 */
esp_err_t sensor_read_temperature(float *out_celsius);

#ifdef __cplusplus
}
#endif
