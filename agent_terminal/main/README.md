# main

入口层：只做初始化编排，不写业务逻辑。

## 初始化顺序

1. `bsp_init()` —— LED、BOOT 键、共享 I2C 总线（ES8311 与温度模块都在这条线上）
2. `audio_init()` —— ES8311 + I2S 通道 + 功放使能
3. `display_init()` / `sensor_init()` / `relay_init()`
4. `net_init()` + `net_start()` —— WiFi 与后端连接
5. `app_init()` —— 建状态机任务
6. 点亮状态灯

顺序有依赖：I2C 总线必须先于 ES8311 起来（ES8311 的控制接口直接用 bsp 的总线句柄）。

## 版面

- `app_main.c`：全部初始化逻辑 + 一行 banner 日志。

## 依赖

`bsp` `audio` `display` `sensor` `relay` `net` `app`。
