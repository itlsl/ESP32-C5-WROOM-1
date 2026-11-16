# 架构决策

条目格式：`日期 — 决策 —— 理由`。一行一条。

- 2026-11-14 — 新增智能体终端子项目 `agent_terminal/`（自研板「ESP32-C5-小智智能研发板」）—— 开发者指定项目名，目录名即项目名
- 2026-11-14 — 音频驱动用乐鑫托管组件 `espressif/esp_codec_dev`（1.6.2）—— 官方维护、含 ES8311 的 PGA/ALC/音量曲线，比自研寄存器驱动稳
- 2026-11-14 — 智能体后端先走 WebSocket，net 层留传输抽象以便后期换 MQTT —— 开发者拍板「先做方法一」
- 2026-11-14 — 引脚表按「模组管脚号 → 数据手册表 3-1 → GPIO」推导并集中在 `components/bsp/include/bsp_pins.h` —— 网表只给模管脚号，且板载 LED 与屏背光共用 GPIO2 这类事实必须有个单一出处

- 2026-11-14 — 仓库按「一板一仓、每个子项目独立 ESP-IDF 工程」组织 —— 沿用 ESP32-WROOM-32E 的架构，芯片/内存配置互不干扰
- 2026-11-14 — 目标芯片定为 `esp32c5` —— ESP32-C5（RISC-V 单核），开发者指定
- 2026-11-14 — Flash 配置 `CONFIG_ESPTOOLPY_FLASHSIZE_4MB` —— **以 bootloader 实测 `Detected size(4096k)` 为准**，不采信型号描述（型号说的是 N16R8）
- 2026-11-14 — `CONFIG_SPIRAM=n` —— eFuse `PSRAM_CAP=0`/`PSRAM_VENDOR=0`，模组无 PSRAM 芯片；开着会在 `cpu_start` 阶段 abort
- 2026-11-14 — 分区表按 4MB 重排：nvs 24KB + phy_init 4KB + app ~1.9MB + storage ~2.1MB —— 4MB Flash 全量利用，app 段够用
- 2026-11-14 — 控制台主通道选 USB Serial/JTAG（`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`） —— 板上只有原生 USB 一个口，没有 UART 桥，日志只能从这里出
- 2026-11-14 — 技能集按 ESP32-WROOM-32E 的 `.claude/plugins/esp32/` 复制后改写 USB 通路 —— 保持两板工作流一致
- 2026-11-14 — `CLAUDE.local.md` 加入 `.gitignore` —— 文档明确写了「该文件不入 git」，与 ESP32-WROOM-32E 仓库的实际做法不一致，本仓按文档意图执行
- 2026-11-14 — 复位进 App 用 monitor 的 `Ctrl+T Ctrl+R`（USB 复位，banner 显示 `rst:0x15 (USB_UART_HPSYS)`）—— 自写 DTR/RTS 脚本极性易错，不如用现成实现
- 2026-11-14 — 工具链安装改用 `aria2c -x16 -s16` 预下载到 `~/.espressif/dist/` —— `idf_tools.py` 直连 GitHub 单连接限速且会中途断流（实测断在 170MB/376MB）；`idf_tools.py` 会复用本地文件并校验 sha256
- 2026-11-14 — 本仓插件市场名定为 **`esp32-c5`**（插件名仍为 `esp32`）—— 全局同名市场只有一个槽位，与 ESP32-WROOM-32E 的 `esp32` 撞名会导致互相覆盖 —— 命令前缀不变，仍是 `/esp32:build` 等五个技能
- 2026-11-14 — 插件启用用 `claude plugin install esp32@esp32-c5 --scope project` —— 项目级启用，作用域绑到本仓库路径 —— 与另一个板互不干扰

- 2026-11-16 — 显示屏按 **ST77916 / 360×360 / QSPI（4 根双向数据线、无 DC 脚）** 接入，用乐鑫托管组件 `espressif/esp_lcd_st77916` —— 模组 FPC3.11 为 NC，全板无 DC 脚，普通 SPI 模式用不了；只能走驱动组件的 QSPI 模式（`dc_gpio_num = -1`）
- 2026-11-16 — 面板初始化序列用**屏厂官方那份**（`components/display/st77916_init.c`，由 `hardware/屏幕资料1.txt` 解析生成，192 条），不走驱动内置默认表 —— 默认表首条 `0xF0=0x08` 没置 bit5（QSPI 使能位），屏厂要 `0xF0=0x28`；bit5 没置位时面板完全无响应，看起来像"屏坏了"
- 2026-11-16 — LCD 走 `SPI2_HOST`（FSPI）—— C5 上 `SPI1_HOST` 被 flash(MSPI) 占用，`spi_bus_initialize` 会报 `SPI bus already initialized`
- 2026-11-16 — 屏幕绘制一律按 **40 行分块流式刷**（`flush_area()`，28.8KB 中转缓冲）—— 板上无 PSRAM、可用堆 233KB，装不下 360×360×2B = 259KB 整屏缓冲
- 2026-11-16 — 背光走 **LEDC 硬件 PWM**（GPIO2，channel 0，25kHz/10bit）而不是普通 GPIO 输出 —— 换 R15 后需要真实调光；`bsp_led_set()` 退化为占空比 0/100 的封装
- 2026-11-16 — 背光是**高电平点亮**（Q1 是 S8050 NPN 低边开关：发射极接地、集电极接 LEDK、基极经 R13(1K) 接 GPIO2、R14(10K) 下拉）—— 写反了背光永远不亮
- 2026-11-16 — 板上 R15 应为 **4.7~5.1Ω**，实际贴的是 **10KΩ**（网表 `Res_0805 ! 10K`）—— 屏背光 IF=60~75mA、VF=3.0V(TYP)，10K 把电流限到 0.3mA（实测 81µA），背光物理上不可能点亮；**这是 PCB 设计取值错误，待换电阻**
- 2026-11-16 — 本板与 MoveCall **Moji2**（`MoveCall/xiaozhi-esp32` 的 `main/boards/movecall-moji2-esp32c5`）逐项比对过：引脚（CS3/SCK0/RST1/D0~D3=9,8,7,6/背光 GPIO2/BOOT GPIO28）、背光驱动（LEDC timer0 ch0 10bit 不反相）、初始化序列前 10 条（含 `0xF0=0x28` QSPI 使能）**全部一致** —— 软件侧照抄即可；唯一实质差异是本板 R15=10KΩ
- 2026-11-16 — **BOOT 键引脚修正：`BSP_PIN_KEY_BOOT` GPIO_NUM_0 → GPIO_NUM_28** —— 原理图上 BOOT 接模组管脚 15 = GPIO28（GPIO0 是 SPI 的 SCK）；原先误写成 GPIO0 导致 `bsp_key_boot_pressed()` 恒真，`app` 状态机每 350ms 空转刷屏
- 2026-11-16 — BOOT 键短按在 `bsp` 内循环背光档位（5/10/15/20/30/50/100%）—— R15 短接 0Ω 后要现场调亮度，避免反复烧录
- 2026-11-16 — 背光 PWM 频率取 **25kHz**（与 Moji2 一致）—— 25kHz 避开电感啸叫与频闪
- 2026-11-16 — **背光改为 `net_start()` 之后再点亮** —— WiFi 初始化是全程电流尖峰最大的时刻，背光负载叠上去会把 3.3V 轨拉到 2.51V 以下触发棕断复位，形成「复位 → USB 重新枚举 → 串口掉线 → 再复位」的循环，表现为串口一直断开重连（C5 棕断阈值 `CONFIG_ESP_BROWNOUT_DET_LVL=7` = 2.51V，是最宽松的一档，触发说明轨是真塌了，属供电余量问题）
- 2026-11-16 — WSL 烧录走**手动下载模式**（按住 BOOT + 短按 EN）—— 自动烧录时 esptool 的复位会让 USB 重新枚举，usbip 重连赶不上 esptool 的等待窗口，报 `No more data to read from the serial port`；手动模式下芯片停在 ROM 下载模式不复位，USB 全程稳定，一次成功
- 2026-11-16 — WSL 侧 USB 自愈用自写守护进程 `hardware/usb_watchdog.sh`（节点消失就按 VID:PID 动态查 BUSID 重新 attach，连续失败 5 次才 detach 重来）—— 芯片复位必然让 USB 重新枚举、`/dev/ttyACM0` 短暂消失；官方 `usbipd attach --auto-attach` 客户端实测会 `Failed to attach` 后放弃，不可靠
