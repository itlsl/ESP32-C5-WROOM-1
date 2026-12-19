# main

入口层：只做初始化编排，不写业务逻辑。

## 初始化顺序

0. `esp_ota_mark_app_valid_cancel_rollback()` —— **必须是第一件事**。
   新固件起来了，告诉 bootloader「我活了」，别回滚到旧分区。
   放这么前面是因为：放后面的话 `app_main` 之前就崩掉的话没人喊，
   bootloader 会认定新固件不行。详见 `components/web/README.md` 的「固件升级（OTA）」。
1. `bsp_init()` —— LED、BOOT 键、共享 I2C 总线（温度模块在这条线上）
2. `display_init()` —— 显示屏（面板 + 背光通路）
3. `sensor_init()` / `relay_init()`
4. `ui_start()` —— 屏幕交给 UI 任务：仪表盘**常驻**，每秒重画一次
   （2026-12-04 起去掉了整屏小智页轮播，logo 缩小后固定在仪表盘的左上区）
5. 延时 500ms —— 等首帧刷完
6. `net_init()` + `net_start()` —— WiFi APSTA（配网热点 + 外部热点）与 captive DNS
7. `task_init()` —— 定时/条件/流程任务 + 调度器（要 NVS 先就绪）
8. `llm_init()` + `agent_init()` —— 模型客户端与智能体会话编排
9. `web_start()` —— HTTP :80（配网 / 状态 / 继电器 / 聊天 / 固件升级）
10. `display_backlight_set(true)` —— 背光（放在 WiFi 之后，避免电流叠加触发棕断）
11. `app_init()` —— 建状态机任务
12. 点亮状态灯

顺序有依赖：UI 任务放在 `relay_init()` 之后，任务第一帧就能读到真实的继电器状态；
WiFi 放在首帧之后，避免射频校准尖峰与整屏刷屏的电流叠加。

## ★ 2026-12-03：音频组件整体移除

`audio` 组件（ES8311 编解码 + I2S 收发 + 功放使能）**已从固件里整个拿掉**，
连同 `app_main.c` 里的音频自检、PCNT 测频、背光 PWM 自检。

| 为什么移除 | 说明 |
|---|---|
| **白吃 40KB 堆** | `audio_init()` 的顺序是「先建 I2S 通道 → 再探 ES8311」，而这块板上 ES8311 完全不应答 → 函数提前返回，**已经分配的 16×320 帧双声道 DMA 缓冲（收发各 20.5KB）从不释放**，白白占着堆 |
| 功能已停 | 麦克风芯片损毁、音频开发暂停（详见 `memory/gotchas.md` 里 ES8311 的排查记录） |
| 连带收益 | 省 Flash 约 56KB（I2S 驱动 + esp_codec_dev），PCNT 驱动也不再链接 |

代码在 git 历史里，需要时整个拿回来即可（届时建议把 I2S 描述符从 16 降到 4~6，
DMA 从 40KB 压到 10~15KB）。

## 内存余量（2026-12-03 优化后实测）

| 时刻 | 空闲堆 | 最大连续块 |
|---|---|---|
| 启动（WiFi 连上后） | **109 KB** | **86 KB** |
| 发起模型请求时 | 101 KB | 82 KB |

TLS 握手需要一整块 **16.7KB 连续**内存，现在有约 5 倍余量
（优化前：58KB / 36.9KB，请求时只剩 49.5KB / 23.6KB —— 余量仅 6.8KB，
正是「请求体组装失败」那个 bug 的根源）。

> **本板 3.3V 供电余量不足，WiFi 必须用带供电的 USB HUB 或独立 5V 电源**，
> 否则 `esp_wifi_start()` 的射频校准尖峰会触发棕断复位（复位原因 9）。
> 软件侧已把发射功率压到 10dBm、开 modem sleep、WiFi 启动错开首帧刷屏。

## 线程模型

固件一共起 **12 个线程**。搞清楚这张表是读懂整个工程的前提 ——
「谁在什么时候碰哪块数据」决定了所有并发问题的位置。

| 线程 | 位置 | 栈 | 优先级 | 干什么 |
|---|---|---|---|---|
| `app_main` | `main/app_main.c` | — | — | 只做初始化，跑完即退出 |
| `chat_task` | `components/agent/agent.c:1248` | 16KB | 5 | 会话主循环：等题 → 问模型 → 执行工具 |
| `task_tick` | `components/task/task_sched.c:973` | 4KB | 3 | **每秒扫一遍**任务表，执行到点的任务 |
| `ui` | `components/ui/ui.c:341` | 4KB | 5 | 屏幕刷新（仪表盘常驻，眨眼插播） |
| `sensor` | `components/sensor/sensor.c:244` | 3KB | 4 | 每秒采一次温度（8 样本中位数 + 一阶低通） |
| `boot_key` | `components/factory_reset/factory_reset.c:205` | 3KB | 4 | 100ms 轮询 BOOT 键 |
| `time_sync` | `components/net/net.c:469` | 4KB | 3 | 联网校时 |
| `net_scan` | `components/net/net.c:1023` | 4KB | 4 | 扫描周围 WiFi |
| `captive_dns` | `components/net/captive_dns.c:164` | — | 4 | 劫持 DNS，把手机导向配网页 |
| `ota_restart` | `components/web/web.c:1512` | 2KB | 5 | OTA 写完后重启 |
| `app_task` | `components/app/app.c:63` | 2KB | 5 | **空转占位**，等唤醒词检测（还没接） |
| `httpd` | IDF 自带 | — | — | 所有 HTTP 请求**串行**处理 |

### 两条要记住的并发结论

**① httpd 是单任务**（该 IDF 版本没开 `thread_count`）→ 两个网页请求**不会并发**，
web 层不需要考虑请求之间的竞争。

**② 真正的并发只有 `chat_task` ↔ `task_tick` 这一条缝。**
会话线程在等模型时，调度线程照常每秒扫任务表并可能发任务通知；
任务通知的回调要回头拿会话线程的锁。锁序固定为
`会话锁 → 任务表锁`，且**拿着任务表锁时不发通知** ——
否则就是 ABBA 死锁。`components/task/task_lock.c` 里的
`task_lock_held_by_me()` 就是专门拦这条路的。

> ⚠️ 这个护栏本身有竞态（`s_owner`/`s_depth` 是手工维护的非原子变量），
> 详见 [`docs/CODE_REVIEW.md`](../docs/CODE_REVIEW.md) 的 **H8**。

### 栈为什么这么分

`chat_task` 给 16KB 不是因为业务复杂，而是 **TLS 握手要吃栈**；
`app_task` 只占 2KB 是因为它现在是空转 —— 「别白占 1KB，堆本来就紧」。
这条板子的堆要在 TLS 握手时拿出 **16.7KB 连续块**，拿不到就报 `-0x7200`，
表现为"连不上模型服务"。详见下面的「内存余量」。

## 版面

- `app_main.c`：全部初始化逻辑 + 一行 banner 日志。

## 依赖

`bsp` `display` `sensor` `relay` `net` `app` `ui` `web` `agent` `llm` `task`。
