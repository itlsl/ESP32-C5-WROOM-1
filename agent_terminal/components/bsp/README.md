# bsp

板级支持层：所有硬件细节的落点。上层组件只调用这里的接口，不直接碰 GPIO。

## 职责

- 集中定义引脚（`include/bsp_pins.h`），推导依据是 `hardware/` 网表 + ESP32-C5 数据手册表 3-1
- 板载状态灯 / 显示屏背光（同一路信号）
- BOOT 键读取
- 共享 I2C 总线：ES8311 与温度采集模块挂在同一条线上

## 对外接口

```c
esp_err_t bsp_init(void);
void      bsp_led_set(bool on);
bool      bsp_led_get(void);
void      bsp_display_backlight_set(bool on);
bool      bsp_key_boot_pressed(void);
i2c_master_bus_handle_t bsp_i2c_bus(void);
esp_err_t bsp_i2c_add_device(uint8_t addr, i2c_master_dev_handle_t *out_dev);
```

## 依赖

只依赖 IDF 的 `driver`（gpio、i2c_master），不依赖任何上层组件。

## 踩过的坑

- **引脚号不是 GPIO 号**：网表里写的是模组管脚号（U1.x），要按数据手册表 3-1 换成 GPIO。
- **LED 与背光共用 GPIO2**：`bsp_led_set()` 和 `bsp_display_backlight_set()` 实际是同一个动作，
  写成一个函数只是为了让调用点读起来符合语义。
- **SW3 接的是芯片 EN 脚**，不是 GPIO，按下会复位芯片，无法读取状态；能读的只有 SW2（BOOT，GPIO0）。
