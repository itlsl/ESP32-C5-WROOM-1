# main

入口层：只做初始化编排，不写业务逻辑。

## 初始化顺序

1. `bsp_init()` —— LED、BOOT 键、共享 I2C 总线（ES8311 与温度模块都在这条线上）
2. `display_init()` —— 显示屏（面板 + 背光通路）
3. `audio_init()` —— ES8311 + I2S 收发通道 + 功放使能（音频诊断任务默认**不启动**，见下）
   **失败不致命**：ES8311 不应答时打一条 ERROR 跳过音频，其余功能照常启动
4. `sensor_init()` / `relay_init()`
5. `ui_start()` —— 屏幕交给 UI 任务：仪表盘页 12 秒（温度每 3 秒刷新）与小智页 3 秒轮播
6. 延时 500ms —— 等首帧刷完
7. `net_init()` + `net_start()` —— WiFi APSTA（配网热点 + 外部热点）与 captive DNS（**当前临时注释**）
8. `web_start()` —— HTTP :80（配网 / 状态 / 继电器）（**当前临时注释**）
9. `app_init()` —— 建状态机任务
10. 点亮状态灯

顺序有依赖：I2C 总线必须先于 ES8311 起来（ES8311 的控制接口直接用 bsp 的总线句柄）；
UI 任务放在 `relay_init()` 之后，任务第一帧就能读到真实的继电器状态；
WiFi 放在首帧之后，避免射频校准尖峰与整屏刷屏的电流叠加。

## 当前临时状态（2026-12-01）

显示问题已解决（见 display 组件 README）。
**2026-12-01：ES8311 曾因焊接问题完全不应答**（I2C 全地址扫描 0 个器件应答，
bit-bang 也 NACK），重新焊接后恢复正常。根因与排查过程见 audio 组件 README。

`audio_init()` 已改成**失败不致命** —— 失败时打一条 ERROR 跳过音频继续启动。
之前的写法是 `ESP_ERROR_CHECK(audio_init())`，一旦音频失败就 abort 复位，
芯片反复重启（表现为**屏幕一闪一闪**），继电器 / Web / 模型全部不可用。
音频是可选外设，不该拖垮整机。

`app_main.c` 里还有几处被临时注释掉，都有明确原因，逐条放开：

| 被注释的 | 原因 |
|---|---|
| 背光 PWM 自检 | 排查背光 PWM 用，正式固件不需要。R15 换成 5.1Ω 后已经可以全量程扫 |

> WiFi 三件套（`net_init()` / `net_start()` / `web_start()`）与 `display_backlight_set(true)`
> 已放开：射频校准棕断由 `CONFIG_ESP_PHY_RF_CAL_NONE` 规避，背光的电气限制
> 也随 R15 从 0Ω 短接换成 5.1Ω 而解除。

`app_main.c` 里还有两个音频诊断任务 `audio_diag_task` / `audio_selftest_task`
（分 5 段做音频自检：录麦 → 静音写入 → 小信号 → 正常音量 → 边播边录），
**2026-11-27 起默认不启动**（函数保留，`xTaskCreate` 两行注释掉了，要调麦克风时放回来）：

| 不启动的原因 | 说明 |
|---|---|
| 麦克风芯片已损毁 | 等新板子回来再开发麦克风，诊断没有意义 |
| **白吃 40KB 堆** | 自检的 1 秒录音缓冲 32KB + 两个任务栈 8KB。堆被吃光后 mbedTLS 的 PSA 密钥库放不下证书公钥 → TLS 握手报 `-141`，页面显示「连不上模型服务」（详见 `components/llm/README.md` 的踩坑记录） |
| 一直刷日志 | `audio_diag_inject_monitor()` 是死循环，每秒好几行日志，把串口和 CPU 占满 |

停掉之后堆从 ~34KB 回到 ~80KB，模型问答连续 12 次全部正常。

> **本板 3.3V 供电余量不足，WiFi 必须用带供电的 USB HUB 或独立 5V 电源**，
> 否则 `esp_wifi_start()` 的射频校准尖峰会触发棕断复位（复位原因 9）。
> 软件侧已把发射功率压到 10dBm、开 modem sleep、WiFi 启动错开首帧刷屏。

## 版面

- `app_main.c`：全部初始化逻辑 + 一行 banner 日志。

## 依赖

`bsp` `audio` `display` `sensor` `relay` `net` `app`。
