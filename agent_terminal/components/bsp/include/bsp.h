/**
 * @file bsp.h
 * @brief 板级支持层：LED、按键、共享 I2C 总线、显示屏背光。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 背光默认占空比（%）。
 *
 * 板上 R15 是屏背光的限流电阻，设计值 4.7~5.1Ω（背光 IF=60~75mA、VF=3.0V）。
 * 出厂贴的是 10KΩ（设计错误，只能给 0.3mA，背光点不亮），
 * 调试期被短接成 0Ω（限流只剩 LED 自身 I-V 曲线，占空比必须压到 15~30%）。
 *
 * 硬件现已换成 **5.1Ω**：满占空比对应约 60mA，正好落在屏的 IF 规格内，
 * 不再需要靠占空比压电流。60% 是保守起步值（约 36mA），可在 Web 上调到 100%。
 */
#define BSP_BACKLIGHT_DEFAULT_DUTY 60

/**
 * @brief 背光占空比上限（%）。
 *
 * R15 换成 5.1Ω 后限流由电阻决定，100% 对应约 60mA，安全，
 * 所以上限放开到 100（全量程调光）。
 *
 * 注意：这是在 3.3V 轨余量很紧的板子上测出来的 —— 满亮时背光约占 60mA，
 * 已经是设计电流，别再往上加。
 */
#define BSP_BACKLIGHT_DUTY_MAX 100

/** 初始化板级外设（LED 关闭、背光关闭、BOOT 键输入、I2C 总线）。 */
esp_err_t bsp_init(void);

/** 点亮 / 熄灭背光（占空比 100% / 0%）。 */
void bsp_led_set(bool on);

/** 读取背光状态。 */
bool bsp_led_get(void);

/** 打开 / 关闭显示屏背光。与 bsp_led_set() 作用于同一路信号。 */
void bsp_display_backlight_set(bool on);

/**
 * @brief 设置背光亮度（PWM 占空比）。
 *
 * GPIO2 → R13 → Q1(S8050) 基极，Q1 集电极接背光 LEDK，所以占空比即背光电流的平均比例。
 * 背光回路的电流上限由板上 R15 限流电阻决定，占空比只能在 0~100% 之间调。
 *
 * @param duty_percent 0~100，超过 100 按 100 处理。
 * @return ESP_OK 成功；LEDC 调用失败时返回对应错误码。
 */
esp_err_t bsp_backlight_set_duty(uint8_t duty_percent);

/** 当前背光占空比（%）。 */
uint8_t bsp_backlight_get_duty(void);

/** BOOT 键当前是否被按下（GPIO28，板上有上拉，按下接地）。 */
bool bsp_key_boot_pressed(void);

/** 取共享的 I2C 总线句柄。bsp_init() 之后有效，返回 NULL 说明尚未初始化。 */
i2c_master_bus_handle_t bsp_i2c_bus(void);

/** 在共享 I2C 总线上挂一个新设备。 */
esp_err_t bsp_i2c_add_device(uint8_t addr, i2c_master_dev_handle_t *out_dev);

#ifdef __cplusplus
}
#endif
