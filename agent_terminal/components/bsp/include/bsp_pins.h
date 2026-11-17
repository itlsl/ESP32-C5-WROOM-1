/**
 * @file bsp_pins.h
 * @brief 板级引脚表 —— 依据 hardware/ 网表与 ESP32-C5-WROOM-1 数据手册表 3-1 推导。
 *
 * 网表用的是模组管脚号，本文件已换算成 SoC 的 GPIO 编号：
 *   模组 IO2=管脚4 → GPIO2，模组 IO3=管脚5 → GPIO3 …（模组管脚 1~27 与数据手册表 3-1 一致）
 */
#pragma once

#include "driver/gpio.h"

/* 状态指示灯。板载 LED1 与显示屏背光共用这一路信号（原理图 Q1 + R13/R14），
 * 因此只能整体开关，无法单独关背光。 */
#define BSP_PIN_LED GPIO_NUM_2
#define BSP_PIN_DISPLAY_BACKLIGHT GPIO_NUM_2

/* 显示屏（1.5 寸 IPS，16P 0.5mm FPC，4 线 SPI） */
#define BSP_PIN_LCD_CS GPIO_NUM_3
#define BSP_PIN_LCD_SCK GPIO_NUM_0
#define BSP_PIN_LCD_RST GPIO_NUM_1
#define BSP_PIN_LCD_D0 GPIO_NUM_9
#define BSP_PIN_LCD_D1 GPIO_NUM_8
#define BSP_PIN_LCD_D2 GPIO_NUM_7
#define BSP_PIN_LCD_D3 GPIO_NUM_6

/* 继电器（ULN2003 反相驱动：输入高电平时输出拉低，继电器吸合） */
#define BSP_PIN_RELAY1 GPIO_NUM_10
#define BSP_PIN_RELAY2 GPIO_NUM_15

/* 音频 I2S（ES8311 编解码器） */
#define BSP_PIN_I2S_MCLK GPIO_NUM_25
#define BSP_PIN_I2S_BCLK GPIO_NUM_11
#define BSP_PIN_I2S_LRCLK GPIO_NUM_24
#define BSP_PIN_I2S_DIN GPIO_NUM_23 /* 芯片接收：codec ADC → ESP32 */
#define BSP_PIN_I2S_DOUT GPIO_NUM_12 /* 芯片发送：ESP32 → codec DAC */

/* 功放控制（NS4150B CTRL，低电平进入关断） */
#define BSP_PIN_AMP_CTRL GPIO_NUM_5

/* I2C 总线（ES8311 与温度采集模块共用） */
#define BSP_PIN_I2C_SDA GPIO_NUM_26
#define BSP_PIN_I2C_SCL GPIO_NUM_27

/* 按键。SW3 接的是芯片 EN 脚，不是 GPIO，无法读取；只有 BOOT 键可读。
   原理图上 BOOT 键接模组管脚 15 = GPIO28（C5 的 strapping 管脚之一，
   板上有 R16 10K 上拉，按下接地）。GPIO0 在这块板上是 SPI 的 SCK，不能用。 */
#define BSP_PIN_KEY_BOOT GPIO_NUM_28

/* I2C 参数 */
#define BSP_I2C_CLK_HZ 400000
#define BSP_I2C_TIMEOUT_MS 100
