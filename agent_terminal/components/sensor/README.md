# sensor

温度采集。传感器型号未定，先固化接口。

## 职责

- 预留温度读取接口
- 走原理图「IIC 接口」的测试点 TP7(SCL) / TP8(SDA)，与 ES8311 同一条 I2C 总线

## 对外接口

```c
esp_err_t sensor_init(void);
esp_err_t sensor_read_temperature(float *out_celsius);
```

型号未定前 `sensor_read_temperature()` 返回 `ESP_ERR_NOT_SUPPORTED`。

## 依赖

`bsp`（共享 I2C 总线）。

## 待办

- 确认温度模块型号（AHT10 / AHT20 / SHT30 / BME280 等）与 7 位地址
- 在 `bsp_i2c_bus()` 上挂设备，实现读数与单位换算
- 顺便确认原理图上的 CN1（2P，IO4 + GND，10K 上拉 + 100nF）是给什么模块用的

## 踩过的坑

- ES8311 也在这条 I2C 上，加设备时注意地址别撞（ES8311 是 0x18）。
