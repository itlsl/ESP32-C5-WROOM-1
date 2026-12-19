# main

入口层：**只做初始化编排，不写业务逻辑**。

它是整个固件的起点 —— 按依赖顺序调用各组件的 `init/start`，
然后自己退出。**一行 `xTaskCreate` 都没有**：线程全由各组件自己起（见「线程模型」）。

## 职责

- 按正确的顺序初始化 12 个组件
- 注入跨组件的回调（墙钟 `task_set_now_cb(net_time_now)`）
- 把「硬件 → 网络 → 任务 → 模型 → 界面」这条依赖链串起来

## 初始化顺序

0. `esp_ota_mark_app_valid_cancel_rollback()` —— **必须是第一件事**。
   新固件起来了，告诉 bootloader「我活了」，别回滚到旧分区。
   放这么前面是因为：放后面的话 `app_main` 之前就崩掉的话没人喊，
   bootloader 会认定新固件不行。详见 [`web`](../components/web/README.md) 的「固件升级（OTA）」。
1. `bsp_init()` —— 背光 PWM、BOOT 键、共享 I2C 总线
2. `factory_reset_init()` —— 长按 BOOT 键的监测任务
   （必须放在 `bsp_init()` 之后、`web_start()` 之前）
3. `display_init()` —— 显示屏（面板 + 背光通路）
4. `sensor_init()` / `relay_init()`
5. 延时 500ms → `net_init()` + `net_start()` —— WiFi APSTA 与 captive DNS
6. `task_init()` —— 定时/条件/流程任务 + 调度器（要 NVS 先就绪）
7. `task_set_now_cb(net_time_now)` —— 把墙钟注入 task
8. `llm_init()` + `agent_init()` —— 模型客户端与智能体会话编排
9. `ui_start()` —— 屏幕交给 UI 任务：仪表盘**常驻**，每秒重画一次
10. `web_start()` —— HTTP :80
11. `display_backlight_set(true)` —— 点背光（放在 WiFi 之后）
12. `app_init()` —— 建状态机任务
13. `bsp_led_set(true)` —— 点亮状态灯

**顺序依赖的几条规矩**：

- **`ui_start()` 放在 `net_init()` / `llm_init()` 之后** —— 第一帧就要读时间（net）
  和模型名（llm，存在 NVS 里），放前面会让开机的头一秒显示占位符。
- **`task_init()` 放在 `net_init()` 之后** —— 任务表存在 NVS 里，NVS 要先初始化好。
- **`display_backlight_set(true)` 放在 `net_start()` 之后** —— WiFi 初始化是全程电流尖峰
  最大的时刻，背光负载叠上去会把 3.3V 轨拉低，触发棕断复位。
- **`web_start()` 放在 `net_init()` 之后** —— 要读联网状态。

## 线程模型

固件一共起 **12 个线程**，**全部由各组件自己创建**。
搞清楚这张表是读懂整个工程的前提 ——「谁在什么时候碰哪块数据」
决定了所有并发问题的位置。

| 线程 | 谁创建 | 栈 | 优先级 | 干什么 |
|---|---|---|---|---|
| `app_main` | IDF | — | — | 只做初始化，跑完即退出 |
| `httpd` | IDF（`web_start`） | 6KB | — | 所有 HTTP 请求**串行**处理 |
| `chat_task` | `agent`（`agent_init`） | 16KB | 5 | 会话主循环：等题 → 问模型 → 执行工具 |
| `task_tick` | `task`（`task_init`） | 4KB | 3 | **每秒扫一遍**任务表，执行到点的任务 |
| `ui` | `ui`（`ui_start`） | 4KB | 5 | 屏幕刷新（仪表盘常驻，眨眼插播） |
| `sensor` | `sensor`（`sensor_init`） | 3KB | 4 | 每秒采一次温度 |
| `boot_key` | `factory_reset`（`factory_reset_init`） | 3KB | 4 | 100ms 轮询 BOOT 键 |
| `captive_dns` | `net`（`net_init`） | — | 4 | 劫持 DNS，把手机导向配网页 |
| `time_sync` | `net`（连上 WiFi 时） | 4KB | 3 | 一次性校时，跑完自删 |
| `net_scan` | `net`（点「扫描」时） | 4KB | 4 | 扫描周围 WiFi，用完即走 |
| `ota_restart` | `web`（OTA 后） | 2KB | 5 | OTA 写完后重启 |
| `app_task` | `app`（`app_init`） | 2KB | 5 | **空转占位**，等唤醒词检测（还没接） |

> 后三个 `time_sync` / `net_scan` / `ota_restart` 是**按需创建、用完即走**的 ——
> 校时不需要常驻（校准一次就够），扫描占射频不能常驻，OTA 重启是瞬时动作。

## 关键约定

**两条并发结论**：

**① httpd 是单任务**（该 IDF 版本没开 `thread_count`）→ 两个网页请求**不会并发**，
web 层不需要考虑请求之间的竞争。

**② 真正的并发只有 `chat_task` ↔ `task_tick` 这一条缝。**
会话线程在等模型时，调度线程照常每秒扫任务表并可能发任务通知；
任务通知的回调要回头拿会话线程的锁。锁序固定为
`会话锁 → 任务表锁`，且**拿着任务表锁时不发通知** —— 否则就是 ABBA 死锁。
详见 [`task`](../components/task/README.md) 的「任务表的并发」。

**栈为什么这么分**：

`chat_task` 给 16KB 不是因为业务复杂，而是 **TLS 握手要吃栈**；
`app_task` 只占 2KB 是因为它现在是空转 ——「别白占 1KB，堆本来就紧」。
`httpd` 的栈只有 6KB，**在 handler 里直接发 HTTPS 会爆栈** —— 所以模型请求一律走
`chat_task`（见 [`agent`](../components/agent/README.md)）。

**内存余量**（实测）：WiFi 连上后空闲堆 **109KB** / 最大连续块 **86KB**；
发起模型请求时降到 **101KB / 82KB**。
TLS 握手需要一整块 **16.7KB 连续**内存，现在有约 5 倍余量
（优化前：58KB / 36.9KB —— 余量仅 6.8KB，正是「请求体组装失败」那个 bug 的根源）。

**依赖只向内流动**：`bsp` 不认识任何上层组件；`main` 是唯一同时认识所有组件的地方。
依赖清单：`bsp` `display` `sensor` `relay` `net` `app` `ui` `web` `agent` `llm` `task` `factory_reset`。

## 注意事项

- **本板 3.3V 供电余量不足** —— WiFi 必须用带供电的 USB HUB 或独立 5V 电源，
  否则 `esp_wifi_start()` 的射频校准尖峰会触发棕断复位（复位原因 9）。
  软件侧已把发射功率压到 10dBm、开 modem sleep、WiFi 启动错开首帧刷屏。
- **音频组件已整体移除**（ES8311 编解码 + I2S 收发 + 功放使能）——
  `audio_init()` 先建 I2S 通道再探 ES8311，而板上 ES8311 完全不应答 →
  提前返回、**已分配的 40KB DMA 缓冲从不释放**；加上麦克风芯片损毁、开发暂停。
  连带省 Flash 约 56KB。代码在 git 历史里，需要时整个拿回来即可。
  （详见 `memory/gotchas.md` 里 ES8311 的排查记录。）
- **`app_main` 里不能阻塞等状态**，所有耗时动作放到组件任务里。
- **`app_main.c` 的版面**：只有全部初始化逻辑 + 一行 banner 日志，不写业务逻辑。
