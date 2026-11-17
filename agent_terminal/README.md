# agent_terminal

ESP32-C5 智能体终端：接入智能体做语音对话，同时控制板上的继电器、读传感器、刷屏。

对标小智 AI 的架构，但硬件是自研板（原理图：`hardware/SCH_Schematic1_2026-11-14.pdf`）。

## 能干什么

- 麦克风采集 → 智能体（语言对话）
- 智能体回复 → ES8311 DAC → NS4150B 功放 → 4Ω/3W 扬声器
- 智能体下发工具调用 → 开关两路继电器、读温度
- 显示屏显示状态（面板驱动待屏幕到货后接入）

## 硬件

| 项 | 值 |
|---|---|
| 芯片 | ESP32-C5-WROOM-1-N4（RISC-V 单核，240MHz） |
| Flash / PSRAM | 4MB / 无 PSRAM（堆约 326KB） |
| 音频 | ZTS6216 模拟麦 → ES8311 编解码器 → NS4150B 功放 → 4Ω/3W 喇叭 |
| 显示屏 | 1.5 寸 IPS，16P 0.5mm FPC，4 线 SPI（模组未到货） |
| 继电器 | 2 路，ULN2003 反相驱动，12VDC 触点 |
| 传感器 | 温度采集模块走 I2C（型号未定），另有一个 2P 备用口 |
| 电源 | Type-C 供电 / 电池座 P1 |

### 引脚表

模组管脚号 → GPIO 的换算依据是 `hardware/` 的网表与数据手册表 3-1，
完整定义见 [`components/bsp/include/bsp_pins.h`](components/bsp/include/bsp_pins.h)。

| 功能 | GPIO | 备注 |
|---|---|---|
| 状态灯 / 屏背光 | GPIO2 | 板载 LED1 与背光共用一路信号，无法分开开关 |
| 显示屏 SPI | CS=GPIO3 SCK=GPIO0 RST=GPIO1 D0~D3=GPIO9/8/7/6 | **GPIO0 是 strapping 脚**，还被 BOOT 键占用 |
| 继电器 1 / 2 | GPIO10 / GPIO15 | ULN2003 反相，高电平吸合 |
| 音频 I2S | MCLK=GPIO25 BCLK=GPIO11 LRCLK=GPIO24 DIN=GPIO23 DOUT=GPIO12 | ESP32 做 I2S 主机，ES8311 做从机 |
| 功放使能 | GPIO5 | NS4150B CTRL，高电平工作 |
| I2C | SDA=GPIO26 SCL=GPIO27 | ES8311 与温度模块共用 |
| 按键 | GPIO0 | SW2=BOOT；SW3 接的是芯片 EN，读不到 |

## 目录结构

```
agent_terminal/
├── main/            入口：按依赖顺序初始化各组件
└── components/
    ├── bsp/         引脚表、LED、按键、共享 I2C 总线、背光
    ├── audio/       ES8311 + I2S + 功放
    ├── display/     显示屏（面板驱动待接入）
    ├── sensor/      温度采集（型号待定）
    ├── relay/       两路继电器
    ├── net/         WiFi + 与后端的传输抽象（WebSocket 先行）
    └── app/         会话状态机
```

组件索引与依赖关系见 [`components/README.md`](components/README.md)。

## 编译烧录

```bash
idf idf.py -C agent_terminal build
idf idf.py -C agent_terminal flash
idf idf.py -C agent_terminal monitor
```

非交互 shell 里先 `. ~/esp/esp-idf/export.sh` 再执行 `idf.py -C agent_terminal build`。

## 配置项

`idf idf.py -C agent_terminal menuconfig` → **Agent Terminal**

| 选项 | 说明 |
|---|---|
| AGENT_WIFI_AUTO_CONNECT | 是否上电自动连 WiFi（默认关） |
| AGENT_WIFI_SSID / AGENT_WIFI_PASSWORD | WiFi 账号密码 |
| AGENT_WS_URL | 智能体后端 WebSocket 地址 |

## 已知限制

1. **显示屏模组未到货**：`display_draw()` 目前返回 `ESP_ERR_NOT_SUPPORTED`，背光可用。
2. **温度传感器型号未定**：`sensor_read_temperature()` 返回 `ESP_ERR_NOT_SUPPORTED`。
3. **智能体链路未接通**：`net_send()` 只打日志，WebSocket 客户端待接入。
4. **GPIO0 一脚两用**：BOOT 键与显示屏 SCK 共用，接屏时不能把它拉低。
5. **LED 与背光共用 GPIO2**：开背光必然点亮板载指示灯。
6. **音频格式待实测确认**：I2S 以 16kHz/16bit 单声道运行，STD 模式下每帧含两个 slot，
   ES8311 是否按预期取左声道需要上板听测；若不对，改用 TDM 单 slot 帧格式。
