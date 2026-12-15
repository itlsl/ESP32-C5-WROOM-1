<p align="center">
  <img src="docs/assets/hardware/产品图.jpg" alt="agent_terminal 智能体终端整机" width="560">
</p>

<h1 align="center">agent_terminal 智能体终端</h1>

<p align="center">
  一块会听人话、会替你记事、会动手的 ESP32-C5 智能终端
</p>

<p align="center">
  <a href="#功能特性">功能特性</a> ·
  <a href="#界面预览">界面预览</a> ·
  <a href="#系统架构">系统架构</a> ·
  <a href="#硬件">硬件</a> ·
  <a href="#快速开始">快速开始</a> ·
  <a href="#编译与烧录">编译与烧录</a> ·
  <a href="#项目结构">项目结构</a>
</p>

---

**agent_terminal** 是一个基于 ESP32-C5 的自研智能终端。手机连接它的热点打开本地网页，
用自然语言就能开关继电器、查看温度、设定时 / 条件 / 流程任务；设备通过 OpenAI 兼容接口
接入大模型，同时用一块 360×360 圆形屏常驻显示时间、网络、模型状态、温度和继电器通断。

> 当前版本为**文字对话 + 硬件控制**（不含语音输入/播放）。

## 演示视频

<a href="docs/assets/videos/demo.mp4">
  <img src="docs/视频封面.jpg" alt="点击观看演示视频" width="600">
</a>

<p align="center"><sub>点击封面观看完整演示与讲解视频</sub></p>

## 功能特性

- **自然语言控制硬件** — 把设备实时状态和用户的话交给大模型；模型只负责“提议”工具调用，
  设备端做过白名单和参数校验后才真正执行，例如「打开继电器 1」「把屏幕调暗一点」「现在多少度」。
- **定时 / 条件 / 流程任务** — 「今晚 10 点关掉继电器」「低于 25 度开、高于 25 度关」
  「开继电器 2 → 等 5 分钟 → 关掉」都能记住；任务由设备端调度器执行，**模型离线也照常运行**。
- **任务冲突管理** — 多条任务抢同一路输出时，按「后说的赢」仲裁并给出冲突提示；
  网页任务栏标红冲突卡片，圆形屏 logo 的眼睛颜色实时反映任务健康状况。
- **圆形屏仪表盘** — 360×360 圆形 TFT 常驻显示日期时间、IP 与联网状态灯、当前模型 logo、
  实时温度、两路继电器状态，每秒刷新一次。
- **本地 Web 控制台** — 手机浏览器即可查看实时状态和温度曲线、跟智能体聊天、管理任务、
  配置网络、切换模型厂家、修改密码、上传固件升级。
- **开箱配网** — 设备自动开热点 `agent_terminal`，手机连上打开 `10.10.10.10` 就能配网；
  连上外网后热点自动关闭，外网断开自动开回。
- **本地 OTA 升级** — 网页上传 `.bin` 即可升级，不需要外网；双 app 分区 + 回滚保护，
  升级失败继续运行旧固件，不会变砖。
- **安全与恢复** — 控制台登录鉴权（口令只存 SHA-256 哈希，失败 5 次锁 30 秒）；
  忘记密码可长按 BOOT 键 8 秒恢复初始口令或恢复出厂。

## 界面预览

| 实时控制 | 智能体会话 | 任务栏 |
|---|---|---|
| <img src="docs/assets/screenshots/实时控制.png" width="240"> | <img src="docs/assets/screenshots/智能体会话.png" width="240"> | <img src="docs/assets/screenshots/任务栏.png" width="240"> |
| 温度曲线、网络信息、继电器开关、屏幕亮度 | 对话记录、模型状态灯、Markdown 回复 | 需求卡片、暂停/删除、冲突提醒、叶子任务展开 |

| 设置 | 配网 | 圆形屏仪表盘 |
|---|---|---|
| <img src="docs/assets/screenshots/设置.png" width="240"> | <img src="docs/assets/screenshots/配网.png" width="240"> | <img src="docs/assets/screenshots/圆形屏仪表盘.jpg" width="240"> |
| 网络 / 模型 / 密码 / OTA / 恢复出厂 | 扫描附近 WiFi 并就地输入密码 | 时间、IP、模型 logo、温度、两路继电器 |

## 系统架构

<p align="center">
  <img src="docs/assets/diagrams/系统架构图.png" alt="系统架构图" width="760">
</p>

一次对话从「说话」到「硬件动作」的流程：

```mermaid
sequenceDiagram
    autonumber
    actor U as 用户
    participant W as Web 控制台
    participant A as 智能体会话（agent）
    participant M as 大模型（llm）
    participant T as 任务调度（task）
    participant H as 硬件（relay / sensor / display）

    U->>W: 「30 分钟后关闭继电器 1」
    W->>A: 提交问题（不阻塞 httpd）
    A->>H: 读取设备当前状态
    A->>M: system 提示 + 会话历史 + 工具定义
    M-->>A: tool_call: create_task(...)
    A->>A: 白名单 + 参数校验
    A->>T: 创建一次性定时任务
    T-->>U: 会话里回显执行记录
    Note over T,H: 30 分钟后由设备端调度器<br/>核对时间并执行，不经过模型
```

整体分为三层：

| 层 | 组件 | 职责 |
|---|---|---|
| 交互层 | `web` / `ui` / `display` | 本地网页控制台与圆形屏，负责输入和展示 |
| 决策层 | `agent` / `llm` | 拼装设备状态与对话历史，调用大模型并裁决工具调用 |
| 执行层 | `task` / `relay` / `sensor` / `bsp` | 秒级调度任务、仲裁冲突、驱动继电器/背光/ADC |

数据都存在设备本地 NVS（WiFi 凭据、模型 Key、任务表、继电器状态、背光亮度），
不依赖任何自建云端服务。

## 硬件

<p align="center">
  <img src="docs/assets/hardware/电路板.jpg" alt="agent_terminal 电路板" width="560">
</p>

| 项 | 规格 |
|---|---|
| 主控 | ESP32-C5-WROOM-1-N4（RISC-V 单核，240MHz） |
| 存储 | 4MB Flash，无 PSRAM，321KB SRAM |
| 显示屏 | 1.53 寸 360×360 圆形 TFT（ST77916，QSPI） |
| 继电器 | 2 路（ULN2003 反相驱动，5VDC 触点） |
| 温度 | NTC 热敏电阻，板边 CN1 接口，板载 10kΩ 上拉 |
| 电源 | Type-C 供电 / 电池座 P1 |
| 调试 | 芯片原生 USB Serial/JTAG（CDC ACM） |

主要引脚：([原理图](hardware/SCH_Schematic1_2026-12-15.pdf): hardware/SCH_Schematic1_2026-12-15.pdf)

| 功能 | GPIO | 备注 |
|---|---|---|
| 屏背光 / 状态灯 | GPIO2 | LEDC PWM 调光（0~100%） |
| 显示屏 QSPI | CS=3 SCK=0 RST=1 D0~D3=9/8/7/6 | ST77916，四线 QSPI |
| 继电器 1 / 2 | GPIO15 / GPIO10 | ULN2003 反相，高电平吸合 |
| BOOT 键 | GPIO28 | C5 strapping 脚，按下接地 |
| 温度 NTC | GPIO4 | ADC1_CH3，只能当模拟输入 |

完整引脚定义见 [`components/bsp/include/bsp_pins.h`](components/bsp/include/bsp_pins.h)，
硬件细节见 [`components/bsp/README.md`](components/bsp/README.md)；
原理图与网表位于仓库 `hardware/` 目录。

## 快速开始

1. 给板子上电，手机连接设备热点 `agent_terminal`（默认无密码）。
2. 浏览器打开 `http://10.10.10.10/`，选择路由器并输入 WiFi 密码。
3. 连上外网后热点自动关闭，打开设备的局域网 IP（屏幕和实时页都会显示）。
4. 登录控制台：用户名 `admin`，初始口令 `123456`（建议到「设置 → 管理密码」修改）。
5. 进入「设置 → 模型配置」，选择模型厂家、填写 API Key，点「测试」确认连通。
6. 回到「会话」页直接说话：

> - 「打开继电器 1」
> - 「温度多少？」
> - 「今晚 10 点关掉继电器 2」
> - 「低于 25 度打开继电器，高于 25 度关闭」
> - 「把第 2 条任务暂停」
> - 「把任务都删了」

支持 OpenAI 兼容接口的模型厂家已内置：
**MiniMax**（默认）、**DeepSeek**、**智谱 GLM**、**Kimi**、**豆包（火山方舟）**、**千问**。

## 编译与烧录

环境要求：**ESP-IDF v6.1**。

```bash
# 在仓库根目录执行（交互终端已激活 idf 环境）
idf idf.py -C agent_terminal build
idf idf.py -C agent_terminal flash
idf idf.py -C agent_terminal monitor
```

非交互 shell 中先执行 `. ~/esp/esp-idf/export.sh`，再用 `idf.py -C agent_terminal build`。
如果当前目录就是 `agent_terminal` 工程根，可直接 `idf.py build` / `flash` / `monitor`。

> 修改 `partitions.csv` 或 `sdkconfig` 后建议先 `idf.py -C agent_terminal fullclean` 再编译，
> 并通过串口全量重烧一次。

## 项目结构

```
agent_terminal/
├── main/              入口：按依赖顺序初始化各组件（app_main.c）
├── components/
│   ├── bsp/           引脚表、背光 PWM、BOOT 键、共享 I2C 总线
│   ├── display/       ST77916 面板驱动 + QSPI + 分区刷屏
│   ├── sensor/        NTC 温度采集（ADC + 中位数 + 一阶低通）
│   ├── relay/         两路继电器（NVS 记忆状态、可选吸合超时）
│   ├── net/           WiFi APSTA + 凭据管理 + captive DNS + 校时
│   ├── web/           本地 Web 控制台（登录鉴权、静态页面、API、OTA）
│   ├── llm/           OpenAI 兼容模型客户端（HTTPS + SSE + 连接复用）
│   ├── agent/         会话编排：system 提示 + 历史 + 工具调用裁决
│   ├── task/          定时/条件/流程任务：调度、持久化、冲突仲裁
│   ├── ui/            圆形屏仪表盘（5 分区 + 小智 logo + 眨眼）
│   ├── factory_reset/ 长按 BOOT 恢复出厂 / 初始口令
│   └── app/           会话状态机（骨架）
├── docs/assets/       README 图片、架构图、演示视频
├── tools/             主机端辅助脚本（仪表盘预览、字体生成）
├── partitions.csv     双 app 分区表（OTA 用）
├── sdkconfig / sdkconfig.defaults
└── main/idf_component.yml
```

组件职责与依赖图见 [`components/README.md`](components/README.md)，
入口初始化顺序见 [`main/README.md`](main/README.md)。

## 配置项

网页端可直接修改的配置（保存在 NVS，无需重新编译）：

- 网络：扫描并切换 WiFi、断开当前网络
- 模型：厂家、接口地址、模型名、API Key
- 管理密码、屏幕亮度、固件 OTA、恢复出厂

通过 `idf.py -C agent_terminal menuconfig` 修改的编译期配置（四个菜单）：

| 菜单 | 主要选项 |
|---|---|
| **Agent Terminal** | 默认 WiFi / 热点名称、密码、热点 IP、校时地址 |
| **MiniMax 模型** | 默认端点、模型名、请求超时 |
| **继电器** | 最大连续通电时长（默认 0 = 不限时） |
| **任务** | 任务栏容量、每条需求规则数、底层规则数、翻转熔断参数 |

默认模型端点为 `https://api.minimax.cn/v1/chat/completions`，默认模型 `MiniMax-M3.1-Flash`；
可在网页配置里改为其他兼容厂家。

## 主机端测试

组件里的纯逻辑支持在电脑上直接测试（不需要板子）：

```bash
components/llm/test/run_host_test.sh      # SSE 解析、请求体组装
components/agent/test/run_host_test.sh    # 工具 schema 与参数解析
components/task/test/run_host_test.sh     # 任务判定与仲裁规则
components/web/test/run_dom_test.sh       # 前端路由与聊天逻辑
```

## 固件升级（OTA）

登录控制台 →「设置 → 固件升级」→ 选择 `.bin` 文件 → 上传并重启。
`partitions.csv` 规划了 `ota_0` / `ota_1` 两个 1.875MB 的 app 分区，
升级时写入备用分区并切换启动分区；任何一步失败都不改启动分区。
新固件启动后自动标记有效，否则 bootloader 会回滚到旧固件。

详见 [`components/web/README.md`](components/web/README.md) 的「固件升级（OTA）」。

## 已知限制

- 当前版本不含语音输入/播放，交互以网页文字对话为主。
- 模型请求的工具调用无人工确认，直接由设备端校验后执行；继电器默认不限时吸合，
  接加热器等负载时请在 `menuconfig` 中设置 `RELAY_MAX_ON_SEC` 或加物理急停。
- 温度按 NTC 标称参数换算，未逐点标定，绝对精度有几度偏差（相对趋势可用）。
- 模型 API Key 经局域网 HTTP 明文提交（需先登录），请仅在可信网络中配网。
- 固件只内置六家模型厂商的 HTTPS 证书信任锚，接入其他域名需更新证书后重新编译。
- 设备未连外网时配网页免登录，任何连上热点的人都能改 WiFi 配置。
- 本板 3.3V 供电余量偏紧，WiFi 启动电流尖峰可能触发棕断复位，建议使用带供电的
  USB HUB 或独立 5V 电源（固件已跳过运行时射频校准以缓解）。
- 本板无外部 32.768kHz 晶振，断网后推算时间会缓慢漂移，重新联网校时即可修正。

## 致谢

- 感谢嘉立创的pcb免费3打板
- 感谢嘉立创的免费3D打印

## License


