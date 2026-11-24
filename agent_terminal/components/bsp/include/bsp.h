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
 * 板上 R15 是 10KΩ（设计错误），只能给 0.3mA，背光点不亮。
 * 临时把 R15 短接成 0Ω 后，限流只剩背光 LED 自身的 I-V 曲线，
 * 峰值电流会冲到 150~300mA，必须靠占空比把平均电流压回屏要求的 60~75mA：
 * 平均电流 ≈ 峰值 × 占空比。15% 是保守起步值，可在 5~30% 之间调。
 */
#define BSP_BACKLIGHT_DEFAULT_DUTY 15

/**
 * @brief 背光占空比上限（%）。
 *
 * **R15 现在被短接成 0Ω**，限流只剩背光 LED 自身的 I-V 曲线：
 * 峰值电流 150~300mA，平均电流 ≈ 峰值 × 占空比。
 * 30% 对应约 45~90mA —— 再往上就和 WiFi 的电流尖峰叠加，
 * 会把 3.3V 轨压塌触发棕断复位（本板已经因为 phy_init 射频校准棕断过一次）。
 *
 * 把 R15 换成 4.7~5.1Ω 后（那是设计要的阻值），100% 对应约 60mA，
 * 就可以把这个上限改成 100，同时去掉 Web 端的限制。
 */
#define BSP_BACKLIGHT_DUTY_MAX 30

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

/** BOOT 键当前是否被按下（GPIO0，板上有上拉）。 */
bool bsp_key_boot_pressed(void);

/** 取共享的 I2C 总线句柄。bsp_init() 之后有效，返回 NULL 说明尚未初始化。 */
i2c_master_bus_handle_t bsp_i2c_bus(void);

/** 在共享 I2C 总线上挂一个新设备。 */
esp_err_t bsp_i2c_add_device(uint8_t addr, i2c_master_dev_handle_t *out_dev);

#ifdef __cplusplus
}
#endif
