<p align="center">
  <img src="docs/assets/hardware/产品图.jpg" alt="agent_terminal 智能体终端整机" width="520">
</p>

<h1 align="center">agent_terminal 智能体终端</h1>

<p align="center">
  一块会听人话、会替你记事、会动手的 ESP32-C5 智能终端
</p>

<p align="center">
  <a href="#概述">概述</a> ·
  <a href="#界面预览">界面预览</a> ·
  <a href="#硬件设计">硬件设计</a> ·
  <a href="#软件设计">软件设计</a><br>
  <a href="#3d-外壳设计">3D 外壳设计</a> ·
  <a href="#致谢">致谢</a>
</p>

---

## 概述

**agent_terminal** 是一块自研的 ESP32-C5 智能终端。手机连上它的热点，打开网页就能用大白话指挥它：
开关继电器、查温度、定任务。它自己接大模型，把你说的话翻译成对硬件的操作；
一块 360×360 圆形屏常驻显示时间、网络、温度和继电器状态。

<p align="center">
  <a href="https://www.bilibili.com/video/BV1e9UWzPE9p/" target="_blank">
    <img src="docs/智能体终端-封面B-横版-1920x1080.jpg" alt="智能体终端介绍视频封面" width="560">
  </a>
</p>

<p align="center">
  <sub>▶️ 点击封面，在哔哩哔哩观看完整演示</sub>
</p>

**它能做什么**

- **自然语言控制硬件** —— 「打开继电器 1」「现在多少度」「把屏幕调暗一点」。
  模型只负责提议，设备端校验后才真正动作。
- **三类任务** —— 定时（今晚 10 点关掉）、条件（低于 25 度开、高于则关）、
  流程（开继电器 2 → 等 5 分钟 → 关掉）。任务由设备端调度执行，**模型离线也照常跑**。
- **冲突管理** —— 多条任务抢同一路输出时按"后说的赢"仲裁，网页标红冲突卡片，
  屏幕上的 logo 眼睛变色。
- **开箱配网** —— 自动开热点，手机连上就能配网；连上外网热点自动关，断开自动重开。
- **本地 OTA 升级** —— 网页上传 `.bin` 即可升级，双 app 分区，失败继续跑旧固件，不会变砖。
- **安全与恢复** —— 控制台登录鉴权，长按 BOOT 键 8 秒可恢复初始口令或恢复出厂。

**硬件**：ESP32-C5-WROOM-1-N4（240MHz 单核，4MB Flash，无 PSRAM）·
1.53" 360×360 圆形 TFT（ST77916，QSPI）· 2 路继电器（5VDC 触点）· 外接 NTC 测温

**当前边界**：语音功能未实现（硬件有音频链路，固件没做），交互以网页文字对话为主。

---

## 界面预览

### Web 界面

手机浏览器打开设备的局域网 IP 即用，无需安装 App。

| 实时控制 | 智能体会话 | 任务栏 |
|---|---|---|
| <img src="docs/assets/screenshots/实时控制.png" width="230"> | <img src="docs/assets/screenshots/智能体会话.png" width="230"> | <img src="docs/assets/screenshots/任务栏.png" width="230"> |
| **实时控制** —— 设备在线状态与 WiFi 信号、**最近 2 分钟的温度曲线**、两路继电器开关、屏幕亮度 | **智能体会话** —— 和智能体对话。顶部灯显示模型是否可用，回复按 Markdown 渲染 | **任务栏** —— 每张卡片是一个用户需求，可展开看叶子任务、暂停或删除；冲突的卡片标红 |

| 设置 | 配网 | 登录 |
|---|---|---|
| <img src="docs/assets/screenshots/设置.png" width="230"> | <img src="docs/assets/screenshots/配网.png" width="230"> |  <img src="docs/assets/screenshots/登陆界面.png" width="230">|
| **设置** —— 网络、模型、管理密码、固件升级、恢复出厂五个入口 | **配网** —— 扫描附近 WiFi，就地输入密码连接 | **登录** —— 用户名 `admin`，初始口令 `123456`（建议立刻改） |

### 屏幕界面

360×360 圆形屏，仪表盘**常驻**，每秒重画一次。

<p align="center">
  <img src="docs/assets/screenshots/圆形屏仪表盘.jpg" alt="圆形屏仪表盘实拍" width="380">
</p>

```
        ┌───────────────────┐
        │  2026-12-19  14:30 │   ← 日期 + 时间（大字）
        │      ●  192.168.1.8 │   ← 联网状态灯 + IP
        ├─────────┬─────────┤
        │         │  TEMP   │
        │  小智   │   26.4  │   ← 左：模型 logo + 品牌名
        │  logo   │    °C   │      右：实时温度 + 0~50℃ 量程条
        ├─────────┼─────────┤
        │ RELAY 1 │ RELAY 2 │   ← 两路继电器状态
        │   ON    │   OFF   │
        └─────────┴─────────┘
```

| 区域 | 显示什么 |
|---|---|
| 上 | 日期、时间、联网状态灯、局域网 IP |
| 中左 | 小智 logo + 当前模型品牌名 |
| 中右 | 实时温度（大字）+ 量程条 |
| 下 | 两路继电器的通断状态 |

**logo 的眼睛是状态灯**：

| 颜色 | 含义 |
|---|---|
| ⚪ 白 | 任务栏为空，闲着 |
| 🟢 绿 | 有任务，且没有互相抢硬件的 |
| 🔴 红 | 两条任务抢同一硬件且要相反的值 —— 需要人工介入 |

---

## 硬件设计

### 原理图设计

![原理图图片](docs/assets/hardware/原理图图片.png)

> 原理图源文件：[`hardware/SCH_Schematic1_2026-12-15.pdf`](hardware/SCH_Schematic1_2026-12-15.pdf)

主要引脚分配（完整定义见 [`components/bsp/include/bsp_pins.h`](components/bsp/include/bsp_pins.h)）：

| 功能 | GPIO | 备注 |
|---|---|---|
| 屏背光 / 板载 LED | 2 | **两者共用**，无法单独关背光 |
| 显示屏 QSPI | CS=3 SCK=0 RST=1 D0~D3=9/8/7/6 | 模组 FPC 无 DC 脚 |
| 继电器 1 / 2 | 15 / 10 | ULN2003 反相驱动，高电平吸合 |
| BOOT 键 | 28 | C5 strapping 脚，按下接地 |
| 温度 NTC | 4 | ADC1_CH3，**只能当模拟输入** |

### PCB 设计

![PCB图片T](docs/assets/hardware/PCB图片T.png)
![PCB图片B](docs/assets/hardware/PCB图片B.png)
![PCB预览](docs/assets/hardware/PCB预览.png)
<p align="center">
  <img src="docs/assets/hardware/电路板.jpg" alt="agent_terminal 电路板" width="520">
</p>

---

## 软件设计

### 系统架构

<p align="center">
  <img src="docs/assets/diagrams/系统架构图.png" alt="系统架构图" width="680">
</p>

> 流程图文件：[`docs/assets/diagrams/流程图.pdf`](docs/assets/diagrams/流程图.pdf)

三层，依赖只向内流动：

| 层 | 组件 | 职责 |
|---|---|---|
| 交互层 | `web` / `ui` / `display` | 网页控制台与圆形屏，负责输入和展示 |
| 决策层 | `agent` / `llm` | 拼装设备状态与对话历史，调用模型并裁决工具调用 |
| 执行层 | `task` / `relay` / `sensor` / `bsp` | 秒级调度任务、仲裁冲突、驱动继电器 / 背光 / ADC |

数据全在设备本地 NVS（WiFi 凭据、模型 Key、任务表、继电器状态、背光亮度），**不依赖任何自建云端**。

**一次对话的链路**：

```mermaid
sequenceDiagram
    autonumber
    participant U as 用户
    participant W as Web
    participant A as agent
    participant M as 大模型
    participant T as 调度器

    U->>W: 「30 分钟后关闭继电器 1」
    W->>A: POST /api/chat（立刻返回，不阻塞 httpd）
    A->>A: 拼 system 提示（设备状态 + 规则 + 任务清单）
    A->>M: HTTPS + SSE 流式
    M-->>A: tool_call: create_task(...)
    A->>A: 白名单 + 参数校验
    A->>T: 创建一次性定时任务
    Note over T: 30 分钟后由设备端调度器<br/>核对时间并执行，不经过模型
```

### FreeRTOS 实时任务

固件一共起 **12 个线程**。这张表是读懂整个工程的前提 ——「谁在什么时候碰哪块数据」
决定了所有并发问题的位置。完整说明见 [`main/README.md`](main/README.md)。

| 线程 | 栈 | 优先级 | 干什么 |
|---|---|---|---|
| `chat_task` | 16KB | 5 | 会话主循环：等题 → 问模型 → 执行工具 |
| `task_tick` | 4KB | 3 | **每秒扫一遍**任务表，执行到点的任务 |
| `ui` | 4KB | 5 | 屏幕刷新（仪表盘常驻，眨眼插播） |
| `sensor` | 3KB | 4 | 每秒采一次温度（8 样本中位数 + 一阶低通） |
| `boot_key` | 3KB | 4 | 100ms 轮询 BOOT 键 |
| `time_sync` | 4KB | 3 | 联网校时 |
| `net_scan` | 4KB | 4 | 扫描周围 WiFi |
| `captive_dns` | — | 4 | 劫持 DNS，把手机导向配网页 |
| `ota_restart` | 2KB | 5 | OTA 写完后重启 |
| `app_task` | 2KB | 5 | **空转占位**，等唤醒词检测（还没接） |
| `httpd` | — | — | 所有 HTTP 请求**串行**处理 |
| `app_main` | — | — | 只做初始化，跑完即退出 |

**两条要记住的并发结论**：

- **httpd 是单任务** → 两个网页请求不会并发，web 层不需要考虑请求间竞争。
- **真正的并发只有 `chat_task` ↔ `task_tick` 这一条缝** —— 会话线程等模型时，
  调度线程照常扫任务表并可能发任务通知。锁序固定为「会话锁 → 任务表锁」，
  且**拿着任务表锁时不发通知**，否则就是 ABBA 死锁。

### 源码导览

```
agent_terminal/
├── main/          入口层：按依赖顺序初始化各组件
├── components/    12 个组件，每个都是独立的一层
├── tools/         主机端脚本：改字体、预览版面
├── docs/          素材、架构图、代码审查清单
└── hardware/      原理图与网表
```

#### 入口层

| 目录 | 干什么 | 细节 |
|---|---|---|
| [`main/`](main/) | 只做初始化编排，不写业务逻辑。13 步初始化顺序、线程模型、内存余量实测 | [`main/README.md`](main/README.md) |

#### 组件

依赖关系：`bsp` 在最底，`web` 在最上，中间按调用关系单向流动。
**想了解某个组件的具体设计，点进去看它自己的 README。**

| 组件 | 干什么 | 细节 |
|---|---|---|
| [`bsp`](components/bsp/) | 板级：引脚表、背光 PWM、BOOT 键、共享 I2C 总线 | [README](components/bsp/README.md) |
| [`display`](components/display/) | 屏幕：ST77916 面板驱动 + QSPI + 分块刷屏 | [README](components/display/README.md) |
| [`sensor`](components/sensor/) | 温度：NTC 采集（ADC + 中位数 + 一阶低通） | [README](components/sensor/README.md) |
| [`relay`](components/relay/) | 继电器：两路通断，NVS 记忆状态，可选吸合超时 | [README](components/relay/README.md) |
| [`net`](components/net/) | 网络：WiFi APSTA + 凭据管理 + captive DNS + 校时 | [README](components/net/README.md) |
| [`web`](components/web/) | 网页控制台：40+ 条路由 + 内嵌前端（`www/`） | [README](components/web/README.md) |
| [`llm`](components/llm/) | 模型客户端：OpenAI 兼容（HTTPS + SSE + 连接复用） | [README](components/llm/README.md) |
| [`agent`](components/agent/) | 会话编排：system 提示 + 历史 + **工具调用裁决（安全边界）** | [README](components/agent/README.md) |
| [`task`](components/task/) | 任务：定时 / 条件 / 流程，调度、持久化、**冲突仲裁** | [README](components/task/README.md) |
| [`ui`](components/ui/) | 圆形屏版面：5 分区仪表盘 + 小智 logo + 眨眼 | [README](components/ui/README.md) |
| [`factory_reset`](components/factory_reset/) | 长按 BOOT 键 → 恢复出厂 / 恢复初始口令 | [README](components/factory_reset/README.md) |
| [`app`](components/app/) | 会话状态机（**骨架**，等唤醒词） | [README](components/app/README.md) |

**组件索引与依赖关系图** → [`components/README.md`](components/README.md)

> **理解任务系统最快的入口**：[`components/task/README.md`](components/task/README.md)
> 里有「需求组 = 任务栏的一张卡片」「叶子任务 = 拆到最小的执行单元」、
> 冲突怎么判、输家怎么退场，以及这一块踩过的坑。

#### 工具与素材

| 目录 | 干什么 |
|---|---|
| [`tools/`](tools/) | `gen_font.py` 生成字体位图（**六套字号**：S12/S16/S24/S30/S48 + 等宽 M16）、`preview_dashboard.py` 在 PC 上预览版面（改版面不用烧板子） |
| [`docs/`](docs/) | README 素材（截图 / 架构图 / 视频封面）、[`CODE_REVIEW.md`](docs/CODE_REVIEW.md) 全项目审查清单 |
| [`hardware/`](hardware/) | 原理图 PDF、网表、屏幕模组资料 |

---

### 叶子任务 + 任务冲突判定

**叶子任务**
![叶子任务](docs/assets/diagrams/叶子任务.png)

**任务冲突判定**
![任务冲突判定](docs/assets/diagrams/任务冲突判定.png)

> 任务分解文件：[`docs/assets/diagrams/任务分解.pdf`](docs/assets/diagrams/任务分解.pdf)



## 3D 外壳设计

![3D外壳T](docs/assets/hardware/3D外壳T.png)
![3D外壳B](docs/assets/hardware/3D外壳B.png)
![3D外壳预览](docs/assets/hardware/3D外壳预览.png)

---

## 致谢

- 感谢嘉立创的 PCB 免费打样
- 感谢嘉立创的免费 3D 打印
