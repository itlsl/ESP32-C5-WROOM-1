# main

入口层：只做初始化编排，不写业务逻辑。

## 初始化顺序

1. `bsp_init()` —— LED、BOOT 键、共享 I2C 总线（ES8311 与温度模块都在这条线上）
2. `display_init()` —— 显示屏，随后 `display_draw_image()` 刷一张内嵌的小智 logo
3. `sensor_init()` / `relay_init()`
4. `net_init()` + `net_start()` —— WiFi 与后端连接
5. `app_init()` —— 建状态机任务
6. 点亮状态灯

顺序有依赖：I2C 总线必须先于 ES8311 起来（ES8311 的控制接口直接用 bsp 的总线句柄）。

## 当前临时状态（2026-11-17）

显示问题已解决（见 display 组件 README）。`app_main.c` 里还有三处被临时注释掉，都有明确原因，逐条放开：

| 被注释的 | 原因 |
|---|---|
| `audio_init()` | ES8311 的 I2S 初始化会 panic，待单独排查 |
| `net_init()` / `net_start()` | `net_init()` 内部就调了 `esp_wifi_start()`，射频校准电流尖峰把 3.3V 拉到 2.51V 以下 → **棕断复位循环**（复位 → USB 重新枚举 → 串口掉线 → 再复位）。根治要改善供电（换粗 USB 线 / 5V2A 电源）。**另外整屏缓冲吃掉了 253KB 堆，剩 ~56KB，也要先把显示改成图存 flash + 小块刷** |
| `display_backlight_set(true)` + 背光 PWM 自检 | R15 被短接成 0Ω 时背光是 200~300mA 无阻流负载，要先把 R15 换成 5.1Ω |

## 版面

- `app_main.c`：全部初始化逻辑 + 一行 banner 日志。

## 依赖

`bsp` `audio` `display` `sensor` `relay` `net` `app`。
