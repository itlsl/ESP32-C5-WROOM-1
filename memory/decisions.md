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
- 2026-11-16 — 面板初始化序列改用 **MoveCall Moji2 那份 184 条表**（`components/display/st77916_init.c`）—— 与屏厂原始表逐条比对过：表头完全同源（F0=0x28 / F2=0x28 / 73=F0 / 7C=D1 / 83=E0 / 84=61），只有 gamma 值和 4 条命令不同；屏厂原始表（193 条，含 0x29/0x2C）另存为 `st77916_init_cmds_spi4` 供 4 线 SPI 模式使用
- 2026-11-16 — 「只有背光没有图像」的软件侧排查**已穷尽**：QSPI 与 4 线 SPI 两种接口、数据线全部 24 种排列、4 线 SPI 的 DC/MOSI 全部 12 种组合、CS↔SCK 与 RST↔数据线互换共 5 种接线场景、两张初始化表、10/40MHz —— 共 61 种组合全部无效，`0x3A`/`0x36` 寄存器回读**恒为 0x00/0xFF，从未出现面板真实值 0x55/0x05** → 判定问题在硬件侧（PCB 走线 / FPC 接触 / 模组不良）
- 2026-11-16 — Moji2 的参考实现文件是 `movecall_moji2_esp32s3.cc`（**S3 板**），`main/boards/movecall-moji2-esp32c5/` 目录里并没有 C5 专用实现 —— 「Moji2 能跑」不能直接推出「C5 上同款接法可行」
- 2026-11-16 — 屏模组图纸（`hardware/屏幕资料2.pdf`）NOTE 6 写「Interface: 4Wire SPI」，但市售同款 16P（K/A/GND/CS/SCL/RESET/IO3~IO0/TE/VCC/IOVCC/GND）模组普遍标 QSPI —— 图纸那句大概率是模板文字；两种接口都已实测排除，不能作为判据
- 2026-11-16 — ESP32-C5-WROOM-1 模组管脚→GPIO（数据手册表 3-1）：4=GPIO2、5=GPIO3、6=GPIO0、7=GPIO1、8=GPIO6、9=GPIO7、10=GPIO8、11=GPIO9、15=GPIO28、17=GPIO4、18=GPIO27(SCL)、27=GPIO26(SDA) —— 显示相关部分与网表、Moji2 三方一致
- 2026-11-17 — **BOOT 上拉 R16 必须从 10K 改 1K**（已改）：`ESPC5-32_User_Manual.pdf` Table 2.1 明确 —— **IO28 = LOW → UART Download Mode，HIGH (Default) → Flash Boot Mode**。ROM 在复位后仅几微秒内采样 IO28，10K 上拉在 3.3V 轨爬升期还拉不起来 → 采样到 LOW → **每次上电/冷复位都进下载模式**（`boot:0x9 (DOWNLOAD)`），表现为"芯片永远不跑 app、看不到日志、像卡在手动烧录模式"。换 1K 后恢复正常上电启动、串口常驻稳定。**这是"看不到日志/像卡在手动烧录"的真正根因**
- 2026-11-17 — ESP32-C5 **没有 DTR/RTS 物理线**（芯片自带原生 USB Serial/JTAG），esptool 与 idf.py monitor 的"复位"是走 USB 协议发软复位（`rst:0x15 USB_UART_HPSYS`），**ROM 收到这种复位会导向下载模式** → 烧录结束后芯片停在 download、app 起不来，只能靠 EN 硬复位或修好 strap 上拉后重新上电
- 2026-11-17 — **棕断根因是 `net_init()` 内部的 `esp_wifi_start()`**（不是 `net_start()`）：`components/net/net.c:65-71` 里 `esp_wifi_init` → `esp_wifi_start` 就在 net_init 里，射频校准（`phy_init`）的电流尖峰把 3.3V 轨拉到 2.51V 以下 → 棕断 → USB 重新枚举 → 串口掉线 → 再复位，形成循环。排查显示问题期间整个跳过 `net_init()`/`net_start()`
- 2026-11-17 — **WSL 侧 USB 重新枚举后 `/dev/ttyACM*` 设备号会变**（ttyACM0 ↔ ttyACM1 来回换），脚本写死 `/dev/ttyACM0` 会在节点消失后误判"设备在线"从而不再 attach —— `hardware/usb_watchdog.sh` 已改成用 `/dev/ttyACM*` 通配符判断
- 2026-11-17 — 用 esptool 直接读芯片寄存器定位 strap 问题：`esptool --chip esp32c5 -p <port> read-mem 0x60091000` = `GPIO_STRAP_REG`（bit4=GPIO28 启动采样值）、`0x60091064` = `GPIO_IN_REG`（bit28=GPIO28 实时电平）。**注意 STRAP 是只读的，保存的是上一次上电的采样值，不能当作每次复位的实时值**（此处曾得出过错误结论）
- 2026-11-17 — **GPIO0 没有 strapping 功能**：`ESPC5-32` 手册 Table 2.2 里 IO0 = "I/O/T GPIO0, XTAL_32K_P, LP_GPIO0, LP_UART_DTRN"，纯通用 IO —— 屏幕 SCK 用 GPIO0 合法且无副作用（曾一度误判为"GPIO0 占用导致启动冲突"，已纠正）
- 2026-11-17 — **烧录必须用 `esptool --chip esp32c5 -p <port> --no-stub --after hard-reset write-flash @flash_args`** —— `idf.py flash` 走的是 stub 模式，它的 USB 复位命令经 WSL usbip 转发后**芯片收不到**，结果固件写进去了但芯片不重启、一直跑旧代码（表现为"烧完没反应/日志是旧的"）；改用 ROM 模式（`--no-stub`）后复位有效、芯片自动启动新固件，**全程不需要手按 EN**
- 2026-11-17 — WSL 下串口工具会互相抢端口：`uart_sniff.py` 常驻时 esptool 报 `multiple access on port`；**用 esptool 前必须先停嗅探器**，烧录统一用 `--after hard-reset`
- 2026-11-17 — 显示侧诊断新证据：`gpio_get_level(GPIO1)`（RESET）在驱动把它配成 `GPIO_MODE_OUTPUT` 并释放为高之后**实测仍为 0** ⇒ **RESET 网络被外部拉低/短接到地**，面板被永久按在复位态 ⇒ 任何命令都不会应答。改用 `SWRESET` 软件复位（`reset_gpio_num = -1`，完全不碰 RST 脚）同样零应答，佐证硬件复位一直在生效。这是 85 种软件组合全部无效的最可能原因，待用万用表在 FPC3.6 上确认
