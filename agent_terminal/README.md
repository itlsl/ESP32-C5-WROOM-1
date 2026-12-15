# agent_terminal 智能体终端


![整产品图](./docs/assets/hardware/产品图.jpg)
ESP32-C5 智能体终端：手机连配网热点打开本地网页，跟大模型对话来开关继电器、
读温度、设任务，同时在圆形屏上显示设备状态。

![电路板](./docs/assets/hardware/电路板.jpg)
自研板（[原理图](hardware/SCH_Schematic1_2026-11-14.pdf)：`hardware/SCH_Schematic1_2026-11-14.pdf`）。

## 能干什么

- **本地 Web 控制台**（HTTP :80，登录后使用）：实时状态与温度曲线、智能体聊天、
  任务栏、网络配置、模型配置、管理密码、固件 OTA、恢复出厂。
- **智能体会话**：接入 OpenAI 兼容的大模型（默认 MiniMax，另支持 DeepSeek、
  智谱 GLM、Kimi、豆包、千问），把设备实时状态交给模型；模型通过工具调用来
  开关继电器、调背光、读状态、增删改任务。
- **任务系统**：模型在会话里提议建「定时 / 条件 / 流程」三类任务，设备端
  调度执行（不依赖模型在线）；最多 5 条需求，带冲突检测与仲裁、暂停/恢复、
  叶子任务展开。
- **硬件控制**：两路继电器（断电恢复上次状态）、NTC 温度采集、屏幕背光调光
  （亮度存 NVS）。
- **圆形屏仪表盘**：360×360 圆形 TFT 常驻显示日期时间、IP 与联网状态灯、
  当前模型品牌 logo（眼睛颜色表示任务健康状态）、温度、两路继电器状态。
- **配网与联网**：WiFi APSTA（连上外网自动关热点，断网自动开回来）、
  captive 门户、NTP 替代方案（HTTP `Date` 头校时）、RTC 快照接回时间。
- **OTA 升级**：本地网页上传 `.bin`，双 app 分区 + 回滚保护。
- **恢复出厂**：开机后长按 BOOT 键 8 秒，或已登录在设置页操作。

> 2026-12-03 起 **音频组件整体移除**（ES8311 不应答/音频开发暂停，且白占
> 40KB 堆）。当前固件是纯文本对话 + 硬件控制，不含语音链路。

## 硬件

| 项 | 值 |
|---|---|
| 芯片 | ESP32-C5-WROOM-1-N4（RISC-V 单核，240MHz） |
| Flash / PSRAM | 4MB / 无 PSRAM（SRAM 321KB） |
| 显示屏 | 1.53 寸 360×360 圆形 TFT，ST77916，QSPI（4 线数据、无 DC 脚） |
| 继电器 | 2 路，ULN2003 反相驱动，5VDC 触点 |
| 传感器 | NTC 热敏电阻插板边 CN1（IO4 + GND），板载 10kΩ 上拉 |
| 电源 | Type-C 供电 / 电池座 P1 |
| USB | 芯片自带 USB Serial/JTAG（CDC ACM，`/dev/ttyACM0`） |

### 引脚表

模组管脚号 → GPIO 的换算依据是 `hardware/` 的网表与数据手册表 3-1，
完整定义见 [`components/bsp/include/bsp_pins.h`](components/bsp/include/bsp_pins.h)。

| 功能 | GPIO | 备注 |
|---|---|---|
| 状态灯 / 屏背光 | GPIO2 | LEDC PWM 调光，占空比 0~100%；`bsp_led_set()` 是背光开关封装 |
| 显示屏 QSPI | CS=GPIO3 SCK=GPIO0 RST=GPIO1 D0~D3=GPIO9/8/7/6 | GPIO0 是 SPI 的 SCK，不是 BOOT 键 |
| 继电器 1 / 2 | GPIO15 / GPIO10 | ULN2003 反相，高电平吸合；已按丝印对齐编号 |
| 按键 BOOT | GPIO28 | SW2，按下接地；C5 的 strapping 脚之一 |
| 温度 NTC | GPIO4 | ADC1_CH3，板边 CN1.2；只能当模拟输入 |
| 音频（已停用） | MCLK=25 BCLK=11 LRCLK=24 DIN=12 DOUT=23 | I2S 收发引脚已对调定义；ES8311 不应答 |
| 功放使能（已停用） | GPIO5 | NS4150B CTRL |
| I2C（已停用） | SDA=26 SCL=27 | 原 ES8311 总线，引脚定义仍保留 |

## 目录结构

```
agent_terminal/
├── main/            入口：按依赖顺序初始化各组件（app_main.c）
├── components/
│   ├── bsp/         引脚表、背光 PWM、BOOT 键、共享 I2C 总线
│   ├── display/     ST77916 面板驱动 + QSPI + 分区刷屏
│   ├── sensor/      NTC 温度采集（ADC + 中位数 + 一阶低通）
│   ├── relay/       两路继电器（NVS 记忆状态、可选吸合超时）
│   ├── net/         WiFi APSTA + 凭据管理 + captive DNS + 校时
│   ├── web/         本地 Web 控制台（登录鉴权、静态页面、API、OTA）
│   ├── llm/         OpenAI 兼容模型客户端（HTTPS + SSE 流式 + 连接复用）
│   ├── agent/       会话编排：system 提示 + 历史 + 工具调用裁决
│   ├── task/        定时/条件/流程任务：表、NVS 持久化、1 秒调度、仲裁
│   ├── ui/          圆形屏仪表盘（5 分区 + 小智 logo + 眨眼）
│   ├── factory_reset/ 长按 BOOT 恢复出厂/初始口令
│   └── app/         会话状态机（骨架）
├── tools/           主机端辅助脚本（仪表盘预览、字体生成、音频分析遗留）
├── partitions.csv   双 app 分区表（OTA 用）
├── sdkconfig / sdkconfig.defaults
└── main/idf_component.yml  托管组件（espressif/cjson）
```

组件索引与依赖关系见 [`components/README.md`](components/README.md)，
入口初始化顺序见 [`main/README.md`](main/README.md)。

## 编译烧录

```bash
idf idf.py -C agent_terminal build
idf idf.py -C agent_terminal flash
idf idf.py -C agent_terminal monitor
```

非交互 shell 里先 `. ~/esp/esp-idf/export.sh` 再执行 `idf.py -C agent_terminal build`。

## 快速使用

1. 上电后，手机连热点 `agent_terminal`（默认开放，可用 `CONFIG_AGENT_AP_PASSWORD` 设密码），
   浏览器打开 `http://10.10.10.10/` 进入配网页，选择并连接路由器。
2. 连上外网后热点自动关闭；在局域网访问设备的 STA IP（屏幕和实时页都能看到）。
3. 登录控制台：用户名固定 `admin`，初始口令 `123456`（登录后请到「设置 → 管理密码」修改）。
4. 「设置 → 模型配置」填 API Key（可选改端点/模型/厂家，内置六家信任锚），点「测试」。
5. 在「会话」页用自然语言对话，例如「打开继电器 1」「30 分钟后关掉继电器」
   「低于 25 度开继电器，高于 25 度关继电器」。

## 固件升级（OTA）

**本地网页上传 `.bin`**，不联网也能升：登录控制台 →「设置 → 固件升级」→
选固件 → 开始升级。

`partitions.csv` 有**两个 app 分区**（`ota_0` / `ota_1`，各 1.875MB），升级时
一个跑当前固件、另一个写新固件，写完才切启动分区。**任何一步失败都不改启动分区**，
设备继续跑现在的固件，不会变砖。新固件启动后 `app_main` 第一行调用
`esp_ota_mark_app_valid_cancel_rollback()`；没喊成功 bootloader 会回滚旧分区。

⚠️ 改分区表要串口全量重烧一次。nvs 留在 `0x9000` 没动，
**WiFi 密码、模型 Key、任务等不会丢**。

详见 [`components/web/README.md`](components/web/README.md) 的「固件升级（OTA）」。

## 配置项

`idf idf.py -C agent_terminal menuconfig` 下有四个菜单：

### Agent Terminal（`components/net/Kconfig.projbuild`）

| 选项 | 说明 |
|---|---|
| `AGENT_WIFI_AUTO_CONNECT` | 上电自动连 WiFi（默认开） |
| `AGENT_WIFI_SSID` / `AGENT_WIFI_PASSWORD` | 首次上电用的 WiFi 账号密码（配网后以 NVS 为准） |
| `AGENT_AP_SSID` / `AGENT_AP_PASSWORD` | 配网热点名称与密码（默认 `agent_terminal` / 空 = 开放） |
| `AGENT_AP_IP` | 配网热点固定 IP（默认 `10.10.10.10`） |
| `AGENT_TIME_URL` | 校时用 HTTP 地址，取响应 `Date` 头（默认 `http://www.baidu.com/`） |
| `AGENT_WS_URL` | 早期预留的 WebSocket 地址（当前链路未使用） |

### MiniMax 模型（`components/llm/Kconfig.projbuild`）

| 选项 | 默认 | 说明 |
|---|---|---|
| `AGENT_LLM_URL` | `https://api.minimax.cn/v1/chat/completions` | OpenAI 兼容端点 |
| `AGENT_LLM_MODEL` | `MiniMax-M3.1-Flash` | 模型名 |
| `AGENT_LLM_TIMEOUT_MS` | `45000` | 单次请求超时 |

端点与模型名可在网页上覆盖（存 NVS），页面未配置时回落到上述默认值。

### 继电器（`components/relay/Kconfig.projbuild`）

| 选项 | 说明 |
|---|---|
| `RELAY_MAX_ON_SEC` | 最大连续通电秒数，**0 = 不限时**（默认）；设上限后超时强制断开 |

### 任务（`components/task/Kconfig.projbuild`）

| 选项 | 默认 | 说明 |
|---|---|---|
| `TASK_GROUP_MAX` | 5 | 任务栏需求条数上限 |
| `TASK_RULES_PER_GROUP_MAX` | 3 | 每条需求最多规则数 |
| `TASK_MAX` | 15 | 底层规则条数上限 |
| `ARB_FLIP_WINDOW_SEC` / `ARB_FLIP_MAX` / `ARB_FREEZE_SEC` | 60 / 6 / 300 | 翻转熔断：窗口、阈值、冻结时长 |

## 内存占用

C5 的 **IRAM 和 DRAM 共用同一块 SRAM**（`sram_seg` 0x40800000，321,184 字节）——
所以 `.iram0.text` 里的代码和堆在抢同一块地。代码瘦一点，堆就宽一点。
mbedTLS 的 TLS 握手需要一整块约 16.7KB 的**连续**堆，堆被切碎时会出现
「网络正常但连不上模型服务」。

| 项 | 值（2026-12-07 实测） |
|---|---|
| HP SRAM 静态占用 | 176,449 字节（54.98%） |
| **运行时空闲堆（全部初始化完）** | **约 122,000 字节** |
| 最大连续块 | 约 94,000 字节 |
| Flash 占用 | 1,309,712 字节（app 分区 0x1E0000，余量约 33%） |

### 已做的内存优化

| 改动 | SRAM | Flash | 代价 |
|---|---|---|---|
| 编译等级 `-Og` → `-Os` | −10KB | −92KB | 调试信息弱化 |
| 关 WiFi IRAM 优化 | −23KB | +70KB | 吞吐约降 13%，噪声量级 |
| mbedTLS 只留客户端 + 关调试 | — | −50KB | 无 |
| 关 IDF 证书包 / IPv6 / GDB stub | — | 约 −90KB | 证书改用钉死的中间 CA |
| 裁 WiFi 收发缓冲、lwIP TCP 发送缓冲 | 约 −19KB | — | 吞吐略降 |
| 2026-12-03：移除 audio 组件、静态分带缓冲等 | −33KB+ | — | 见 `main/README.md` |

### 还能再挤的地方（尚未做）

- **httpd 任务栈**：4 连接 × 6144 字节 = 24.5KB（按连接数分配），降到 2 连接省 12KB。
- **SSE 每行建一次 cJSON 树**（`llm_sse.c`）：一句回答 200+ 次 malloc/free，
  是堆碎片主要来源，改成手写字段提取可根治。
- **`s_blink_buf` 21.6KB**（UI 眨眼区缓冲）：可与 `s_band_buf` 合并复用。

## WiFi 与配网

- 设备同时开 **AP + STA**：手机连热点 `agent_terminal` → 浏览器 `http://10.10.10.10/`；
  设备用 NVS 凭据连外部热点，**拿到 IP 后自动关热点**，外网断开 10 秒后自动开回。
- 配网凭据保存在 NVS（`agent_wifi`），先试后存，20 秒失败自动回滚；用户主动断开
  会清凭据并记「不要自动连」。
- 校时：连上外网后请求一次 `AGENT_TIME_URL`，从 `Date` 响应头取时间（不用 SNTP，
  省 ~24KB 堆）；时间也存进 RTC 内存，重启/断网可接回。
- **供电要求**：本板 3.3V 余量不足，开 WiFi 必须用带供电的 USB HUB 或独立 5V 电源。
  固件已通过 `CONFIG_ESP_PHY_RF_CAL_NONE=y` 跳过运行时射频校准来规避棕断，
  但外部供电仍是根治手段。

## 主机端测试与工具

```bash
# 组件逻辑单元测试（不需要板子）
components/llm/test/run_host_test.sh      # SSE 解析、请求体组装
components/agent/test/run_host_test.sh    # 工具 schema 与参数解析
components/task/test/run_host_test.sh     # 任务判定 32 组 + 仲裁 16 组
components/web/test/run_dom_test.sh       # 前端路由与聊天逻辑（最小 DOM 桩）

# 辅助脚本
python3 tools/preview_dashboard.py /tmp/dash.png   # 离线渲染仪表盘预览
python3 tools/gen_font.py                          # 重新生成 UI 字体
```

`tools/audio_capture.py`、`audio_compare.py`、`speaker_adc_analyze.py` 是音频
停产前的诊断脚本，当前固件不再包含音频功能，保留作历史遗留。

## 已知限制

1. **无音频**：ES8311 不应答（焊接/硬件问题），audio 组件已移除；麦克风与喇叭当前不可用。
2. **工具调用无人工确认**：模型请求的继电器动作直接执行；网页接口本身除登录门禁外
   没有二次确认。继电器一旦吸合没有自动断开（`RELAY_MAX_ON_SEC=0` 不限时），
   加热器这类负载请打开超时保护或加物理急停。
3. **温度未标定**：NTC 按标称 B3950 与板载 10kΩ 换算，绝对精度有几度偏差
   （相对趋势可用）。
4. **模型 API Key 走局域网 HTTP 明文提交**（需先登录），设备侧存 NVS；页面只回显末尾几位。
5. **换模型厂家受信任锚限制**：固件只钉了 MiniMax / DeepSeek / 智谱 / Kimi / 豆包 / 千问
   六家的中间 CA，换清单外域名需更新证书并重新编译。
6. **配网页免登录**：设备未连外网时任何连上热点的人都能改 WiFi；登录失败 5 次锁 30 秒。
7. **计时精度**：本板无外部 32.768kHz 晶振，断网后靠内部 RC 推算时间会缓慢漂移；
   重新联网校时即可修正。
8. **LED 与背光共用 GPIO2**：开背光无法单独关闭状态指示灯。
9. **供电余量不足**：WiFi 启动电流尖峰会触发棕断复位，必须用带供电的 USB HUB /
   独立 5V 电源；根治办法是 3.3V 轨加 100µF + 10µF 电容。
