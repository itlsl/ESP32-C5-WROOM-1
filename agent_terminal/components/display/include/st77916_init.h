/**
 * @file st77916_init.h
 * @brief 屏厂官方初始化序列（ST77916 / 360×360 圆形 TFT，模组 NT150XV-C16-01）。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_lcd_st77916.h"

#ifdef __cplusplus
extern "C" {
#endif

/** QSPI 模式初始化序列（184 条命令，来源 MoveCall Moji2 实测可用）。 */
extern const st77916_lcd_init_cmd_t st77916_init_cmds[];

/** 序列长度。 */
extern const size_t st77916_init_cmds_size;

/** 屏厂原始初始化序列（193 条命令，来源 hardware/屏幕资料1.txt，按 4 线 SPI 接口编写）。 */
extern const st77916_lcd_init_cmd_t st77916_init_cmds_spi4[];

/** 序列长度。 */
extern const size_t st77916_init_cmds_spi4_size;

#ifdef __cplusplus
}
#endif
