/**
 * @file bsp.h
 * @brief 板级支持层：LED、按键、共享 I2C 总线、显示屏背光。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化板级外设（LED 关闭、背光关闭、BOOT 键输入、I2C 总线）。 */
esp_err_t bsp_init(void);

/** 点亮 / 熄灭板载状态灯（与显示屏背光同信号）。 */
void bsp_led_set(bool on);

/** 读取板载状态灯状态。 */
bool bsp_led_get(void);

/** 打开 / 关闭显示屏背光。与 bsp_led_set() 作用于同一路信号。 */
void bsp_display_backlight_set(bool on);

/** BOOT 键当前是否被按下（GPIO0，板上有上拉）。 */
bool bsp_key_boot_pressed(void);

/** 取共享的 I2C 总线句柄。bsp_init() 之后有效，返回 NULL 说明尚未初始化。 */
i2c_master_bus_handle_t bsp_i2c_bus(void);

/** 在共享 I2C 总线上挂一个新设备。 */
esp_err_t bsp_i2c_add_device(uint8_t addr, i2c_master_dev_handle_t *out_dev);

#ifdef __cplusplus
}
#endif
