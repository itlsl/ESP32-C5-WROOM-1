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
| 传感器 | NTC 热敏电阻插板边 CN1（IO4 + GND），板载 10K 上拉 |
| 电源 | Type-C 供电 / 电池座 P1 |

### 引脚表

模组管脚号 → GPIO 的换算依据是 `hardware/` 的网表与数据手册表 3-1，
完整定义见 [`components/bsp/include/bsp_pins.h`](components/bsp/include/bsp_pins.h)。

| 功能 | GPIO | 备注 |
|---|---|---|
| 状态灯 / 屏背光 | GPIO2 | 板载 LED1 与背光共用一路信号，无法分开开关 |
| 显示屏 SPI | CS=GPIO3 SCK=GPIO0 RST=GPIO1 D0~D3=GPIO9/8/7/6 | **GPIO0 是 strapping 脚**，还被 BOOT 键占用 |
| 继电器 1 / 2 | GPIO15 / GPIO10 | ULN2003 反相，高电平吸合；丝印 K2 接 IO10、K3 接 IO15，已在 `bsp_pins.h` 里对齐编号 |
| 音频 I2S | MCLK=GPIO25 BCLK=GPIO11 LRCLK=GPIO24 DIN=GPIO23 DOUT=GPIO12 | ESP32 做 I2S 主机，ES8311 做从机 |
| 功放使能 | GPIO5 | NS4150B CTRL，高电平工作 |
| I2C | SDA=GPIO26 SCL=GPIO27 | ES8311 独占 |
| 温度 NTC | IO4 = ADC1_CH3，板边 CN1 | CN1.2=IO4、CN1.1=GND；只能当模拟输入 |
| 按键 | GPIO28 | SW2=BOOT（GPIO0 是 SPI 的 SCK，不是按键）；SW3 接的是芯片 EN，读不到 |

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
    ├── net/         WiFi APSTA（配网热点 + 外部连接）+ 凭据 + captive DNS
    ├── web/         本地 Web：配网 / 状态 / 继电器（HTTP :80）
    ├── ui/          圆形屏幕 5 分区仪表盘 + 小智页轮播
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
| AGENT_WIFI_AUTO_CONNECT | 是否上电自动连 WiFi（默认开） |
| AGENT_WIFI_SSID / AGENT_WIFI_PASSWORD | 首次上电用的 WiFi 账号密码（默认 SELSL / 12345678；配网后以 NVS 为准） |
| AGENT_AP_SSID | 配网热点名称（默认 agent_terminal） |
| AGENT_AP_PASSWORD | 配网热点密码（留空 = 开放热点） |
| AGENT_AP_IP | 配网热点固定 IP（默认 10.10.10.10） |
| AGENT_WS_URL | 智能体后端 WebSocket 地址 |

## WiFi 与配网

- 设备同时开 **AP + STA**：
  - 手机连热点 `agent_terminal` → 浏览器打开 `http://10.10.10.10/` 进入配网页；
  - 设备自动连接 `SELSL` 等外部热点，STA IP 也会显示在同一页面上。
- 配网凭据保存在 NVS（命名空间 `agent_wifi`），拿到 IP 才落盘，20 秒失败自动回滚。
- 局域网内访问 `http://<STA IP>/` 是同一个页面，可以看状态、开关两路继电器。
- **供电要求**：本板 3.3V 余量不足，开 WiFi 必须用带供电的 USB HUB 或独立 5V 电源，
  否则射频校准尖峰会触发棕断复位（复位原因 9）。

## 已知限制

1. **背光限流电阻已修**：R15 的设计值应是 4.7~5.1Ω，出厂贴的是 10KΩ（背光点不亮），
   调试期被短接成 0Ω（占空比必须压到 30% 以下）。**现已换成 5.1Ω**，
   满占空比约 60mA（屏的 IF 规格 60~75mA），占空比上限已放开到 100%
   （`BSP_BACKLIGHT_DUTY_MAX`），Web 页滑块可全量程拖动。
2. **温度未标定**：NTC 按标称 B3950 与板载 R18 的标称 10kΩ 换算，
   绝对精度有几度偏差（相对趋势可用）。
3. **智能体链路未接通**：`net_send()` 只打日志，WebSocket 客户端待接入。
4. **LED 与背光共用 GPIO2**：开背光必然点亮板载指示灯。
5. **音频格式待实测确认**：I2S 以 16kHz/16bit 单声道运行，STD 模式下每帧含两个 slot，
   ES8311 是否按预期取左声道需要上板听测；若不对，改用 TDM 单 slot 帧格式。
6. **供电余量不足**：WiFi 射频校准的电流尖峰会触发棕断复位，必须用带供电的 USB HUB /
   独立 5V 电源；根治办法是 3.3V 轨加 100µF + 10µF 电容。
