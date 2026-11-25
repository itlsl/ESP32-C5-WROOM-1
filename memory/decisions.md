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
- 2026-11-17 — **显示问题的新硬证据（纠正上一条"RESET 短接到地"的判断）**：新增 `lcd_pin_diag()` 电气诊断（每根线两次测量 —— ①配推挽输出拉高读 pad 电平；②释放为输入并开内部上拉 ~45K 再读），实测结果：
  | 线 | 输出高 | 内部上拉 | 判读 |
  |---|---|---|---|
  | SCK(GPIO0) / RST(GPIO1) / D0~D3(GPIO9/8/7/6) | 0 | 1 | 不是硬短路，但 pad 被外部钳在低电位 |
  | CS(GPIO3) | 0 | 0 | 对地有强下拉（<~700Ω），疑似短路到地 |

  **7 根线全部"驱动为高却读回 0"，不可能是 7 根线各自短路** —— 说明存在一个共同的上游原因。最符合的解释是**面板的 IO 域没有电**：屏模组 VCC(pin12) / IOVCC(pin13) 没到 3.3V，面板 IO 脚的 ESD 保护二极管把 ESP32 的信号脚钳在 0V 附近（推挽强驱动时二极管导通 → pad 读 0；换成 45K 内部弱上拉时二极管几乎不导通 → pad 能到 3.1V 读 1，两种读数正好自洽）。
  **背光回路不经过 VCC/IOVCC**（LEDA(pin2)→R15→+3V3，LEDK(pin1)→Q1 集电极→GND），所以"背光亮 + 面板逻辑无响应"是可以同时成立的 —— 屏只接上了背光电源。
  待测（万用表）：**FPC3.12 (VCC) 与 FPC3.13 (IOVCC) 对 GND 的电压**，期望 3.3V；同时断电量 FPC3.4 (CS) 对地电阻。
- 2026-11-17 — **屏模组引脚定义与 PCB 网表逐脚核对通过**：`hardware/屏幕资料2.pdf` 标 1=K 2=A 3=GND 4=CS 5=SCL 6=RESET 7=IO3 8=IO2 9=IO1 10=IO0 11=TE 12=VCC 13=IOVCC 14~16=GND，与网表 FPC3.1~FPC3.16 完全一致 ⇒ 排线方向、每脚对应、连接器位置均正确，排除"排线插反/插歪"。图纸 NOTE 8：背光 If=60~75mA、VF=3.0V(TYP)；NOTE 6：驱动 IC ST77916
- 2026-11-17 — **显示问题重大突破：面板开始应答了** —— 硬件问题（CS 对地短路、FPC 座焊接）修好后，`0x3A` 寄存器回读得到 `0x55`（面板真实值），此前 85 种组合下从未出现过任何面板应答。此前的"软件无效"结论已作废：软件侧本来是对的，坏的是硬件
- 2026-11-17 — **ST77916 的地址窗口必须在 `esp_lcd_panel_init()` 之后显式补发 CASET/RASET，写在初始化表里的 0x2A/0x2B 不生效** —— 表里带了窗口时画面被压成左侧细竖条 + 右侧一大片残留（列地址越界）；init 之后用 `esp_lcd_panel_io_tx_param(s_io, (0x02<<24)|(0x2A<<8), {0x00,0x00,0x01,0x67}, 4)` 补发后图案完全正常。顺序必须是**先 MADCTL 再窗口**（MV 位会改变行列地址的解释）
- 2026-11-17 — **画面被转置/旋转了 90°，且红蓝反了** —— 照片核对：色条（应在上）出现在右、灰阶（应在下）出现在左、棋盘格在中间；大片蓝色其实是我们的红条 ⇒ 需要 MV=1 且 BGR 位置反。最终参数待方向扫描定死
- 2026-11-17 — **显示问题收官：屏幕已能正常显示**。开机即显示内嵌的小智 AI logo（`components/display/display_img.c`，360×360 RGB565，取自 `https://xiaozhi.me/home-favicon.svg` 官方矢量图）
- 2026-11-17 — **纠正上一条「画面被转置/旋转了 90°」的判断**：旋转不是面板的问题，是我们自己调了 `esp_lcd_panel_swap_xy(true)` 把 MADCTL 从 `0x00` 改成了 `0x20`。**屏厂官方序列（`hardware/屏幕资料1.txt`）里没有 `0x36`，MADCTL 就该保持上电默认 `0x00`，任何 `swap_xy()` / `mirror()` 都不能调** —— 一调方向就歪
- 2026-11-17 — **`0x3A` COLMOD 必须用 `0x55`，不能用屏厂序列里的 `0x05`** —— 屏厂那套是按 **4 线 SPI** 写的，走 **QSPI** 时 `0x05` 的表现是「形状全对但颜色整个乱掉」（青蓝渐变变成绿/黄/橙/粉紫，渐变区出现斜的色带）。`0x55` 是乐鑫驱动在同款面板上验证过的值。判据：**形状对 + 颜色乱 = 位序/格式错**
- 2026-11-17 — **必须开 MADCTL 的 BGR 位（`0x36` = `0x08`）** —— 该模组的 RGB 通道顺序是 BGR，不开的话蓝变粉紫
- 2026-11-17 — **刷屏要整屏一笔写完** —— 驱动的 `draw_bitmap` 每次调用都会重发一次 `CASET`/`RASET` + `RAMWR`，按 40 行分 9 块刷会在块交界处留下细横线（照片上横贯全屏）。现在一次分配整屏缓冲（253KB）一次写完；SPI 层仍按 28.8KB 切笔发送（CS 保持有效），窗口不重设 ⇒ 无接缝。**代价：剩余堆只剩 ~56KB，放开 WiFi/音频前必须改成「图存 flash + 小块刷」**
- 2026-11-17 — **显示排查过程中被推翻的三个错误判断**（留档避免重犯）：①「GPIO1 短接到地」—— 内部 45K 上拉能读到高，不是硬短；②「正方框 + 十字探针能检出转置」—— 方块和十字一起旋转，相对几何不变，检不出；③「斜切是列地址回绕、面板行宽只有 320」—— 屏厂序列的窗口是 0~359，360 宽是对的，斜切实为分块接缝
- 2026-11-17 — **刷屏必须一笔发完，不能被切成多笔 SPI 传输** —— `esp_lcd_panel_io` 按 `.max_transfer_sz` 切分一次 `tx_color`，而**每笔的边界处面板会错开 1 个像素**。累积表现：画面整体偏上 + 横向阶梯细线（之前误判为"MV=1 导致窗口错乱"和"面板坏行"）。C5 的 SPI 单笔上限是 256KB（`SPI_MS_DATA_BITLEN = 0x3FFFF`），所以 360×360×2B = 259200 字节能一笔发完 —— 代价是 253KB SRAM、堆只剩 56KB
- 2026-11-17 — **显示方案定稿（内存与画质折中）**：① 分块把整屏铺成纯白底色（纯色，1 像素错位看不出来；步长取块高一半，每行写两遍不留残影）；② 把 **288×288** 的图**一笔**写到中央（165888 字节 < 262143，零错位）。堆从 56KB 回到 **146KB**，够 WiFi + 音频
- 2026-11-17 — **别把 24 位色值当 RGB565 用**：底色本想写 `#F5FBFF`，随手写成 `0xF5FB`，按 RGB565 解读是 RGB(247,190,222) = 淡紫色，屏幕上下露出一圈紫边。`#F5FBFF` 的正确 RGB565 是 `0xFFFF`（纯白）
- 2026-11-17 — **终端 UI 定稿（新增 `ui` 组件）**：圆形屏 5 分区（①网络+IP ②小智logo ③实时温度 ④继电器1 ⑤继电器2），轮播节奏 = 仪表盘页 10 秒（温度每 3 秒刷新）+ 小智全屏页 3 秒。合成全部发生在一块 360×360 的 RGB565 帧缓冲里，再用 `display_push_frame()` 一笔刷完，保持"零笔边界错位"
- 2026-11-17 — **ESP-IDF 的堆对大块内存不友好：259KB 的块"申请一次再释放"之后就再也申请不到了** —— 实测第一次 `heap_caps_malloc(259200)` 成功，释放后总空闲没变（280292 → 281316）但**最大连续块从 262144 掉到 25804**，第二次申请必然失败。结论：**大缓冲只能一次申请、常驻复用**，不能"每帧申请/释放"
- 2026-11-17 — **`esp_lcd_panel_io` 的 `tx_color` 是队列式（异步）发送** —— 用 `spi_device_queue_trans` 排队，函数返回时 DMA 可能还在读缓冲，所以缓冲不能在刷完的瞬间释放并立刻复用
- 2026-11-17 — **`esp_timer_get_time()` 返回微秒** —— 拿它跟毫秒常量比会让"显示 10 秒"变成 10 毫秒（页面一闪就切走）。本项目里所有时长常量都按毫秒写，比较前先 `/1000`
- 2026-11-17 — **点阵字体用脚本生成**：`tools/gen_font.py` 用 DejaVu Sans 16px 渲染 ASCII 32~126 + `°`，1bit/像素打包成 `components/ui/ui_font.c`（96 个字形 / 1578 字节位图），字形带 `x_off/y_off/advance`，绘制时整数倍放大。配套 `tools/preview_dashboard.py` 用同一套坐标把版面渲染成 PNG，改排版先看 PNG 再烧板子
- 2026-11-17 — **`display` 的分块缓冲（28.8KB）改成按需申请** —— 整屏 UI 自带常驻帧缓冲，走不到 `fill_rect`/`draw_area` 那条路，这 28.8KB 让给别的组件。当前常驻堆约 50KB，放开 WiFi 前必须把 `ui` 改成"分区合成 + 分区刷"
- 2026-11-17 — **圆形屏 UI 定为"Apple 深色 + 科技感"风格**：竖向渐变底（#0D1117 → #04060A）、logo 区蓝柔光、温度区琥珀柔光、大号细体数字、宽字距小标签、极淡分隔线（白 22/255）、屏幕内缘细环。字体分两套：SANS = Liberation Sans（Helvetica 系，接近 SF Pro 的观感）、MONO = Noto Sans Mono（IP）。`tools/preview_dashboard.py` 用同一套坐标在 PC 上渲染 PNG，改版面先看图再烧板子
- 2026-11-17 — **ESP32-C5 没有 FPU，逐像素浮点运算极贵** —— 柔光/圆环第一版用 `sqrtf` 逐像素算距离，单帧合成耗时 1.2 秒，把 3 秒的刷新间隔拖成 4.2 秒。改法：柔光用整数平方衰减 `(r²-d²)²/r⁴`、圆环改成逐行求交点（每行一次整数平方根）、混色用 `(v+128+(v>>8))>>8` 代替除 255 —— 单帧回到几毫秒。**C5 上做像素处理一律避开逐像素浮点**
- 2026-11-17 — **UI 轮播节奏定为：仪表盘页 12 秒（温度在第 3、6、9 秒刷新）+ 小智全屏页 3 秒**，循环。实现上仪表盘页画 4 次（t=0/3/6/9），第 10 秒起把剩余时间补满到 12 秒再切页
- 2026-11-17 — **分块刷屏"细横线"的真因是 DMA 缓冲被提前复用，不是面板错位** —— `esp_lcd_panel_io_tx_color()` 内部 `spi_device_queue_trans()` 异步排队，函数返回时 DMA 可能还在读 `s_buf`；旧 `flush_area()` 下一轮立刻覆盖同一块缓冲，块边界像素就被踩坏。修法：用 `on_color_trans_done` 回调给二值信号量，`draw_bitmap_sync()` 每笔之后 take，返回时 DMA 已结束。修好后 40 行分块刷完全正常
- 2026-11-17 — **UI 改成 40 行分区合成 + 分区刷** —— 常驻缓冲从 259200 字节降到 28800 字节，启动后剩余堆从 **49892 → 280204**，为 WiFi / Web 腾出空间；画面坐标、字体、配色一律不变。所有绘制原语都经 `fb_put`/`fb_blend`，只需给这两个函数加带内裁剪与行偏移
- 2026-11-17 — **WiFi 方案定为 APSTA 常开**：AP `agent_terminal`（默认开放）、固定 IP `10.10.10.10/24`，STA 连外部热点（首次默认 SELSL/12345678，配网后以 NVS 为准）。AP 的固定 IP 必须在 `esp_wifi_start()` 之前按 `dhcps_stop → set_ip_info → set_dns_info → dhcps_start` 设置，否则 DHCP 会下发默认 192.168.4.1
- 2026-11-17 — **配网凭据「先试后存 + 失败回滚」**：NVS 命名空间 `agent_wifi`；只有 `IP_EVENT_STA_GOT_IP` 才 `creds_save()`；20 秒没连上用 NVS 旧凭据回滚。提交凭据后**延时 500ms 再断开 STA**，否则 HTTP 响应还没发出去 TCP 就被一起断掉
- 2026-11-17 — **captive portal = DHCP DNS 指向热点 + UDP 53 全量应答 + HTTP 302**：`captive_dns.c` 把所有 A 查询回答成 10.10.10.10；web 未注册路径 302 回 `http://<Host>/`。参考项目 `captive_dns.c` 把应答写死成 192.168.4.1 是 bug，本项目用 `CONFIG_AGENT_AP_IP`
- 2026-11-17 — **棕断根因实测确认并解决**：`esp_wifi_start()` 里的 `phy_init` 射频校准把 3.3V 拉到 2.51V 以下 → 复位原因 9（BROWNOUT）→ USB 重枚举 → 串口掉线循环。**外部供电（带供电 USB HUB / 独立 5V）后 WiFi 正常连接**（SELSL，IP 172.20.10.2，RSSI -40）。软件侧保留棕断检测、发射功率压到 10dBm、modem sleep、WiFi 启动放在首帧刷屏之后 500ms
- 2026-11-17 — **首次校准可能比后续启动重**：校准数据存进 `phy_init` 分区后走部分校准。实测刷完固件后的第一次启动偶发一次棕断，第二次启动恢复正常；反复棕断优先查供电，不靠关棕断检测掩盖
- 2026-11-21 — **背光亮度改由本地 Web 页的滑块控制，BOOT 键不再调亮度** —— BOOT 键（GPIO28）腾出来留给后续功能；亮度存 NVS（命名空间 `agent_bl`、键 `duty`）开机自动恢复，`POST /api/backlight`（duty=0..100）设置。踩坑：`bsp_led_set(true)` 若写死默认占空比，开机会把用户设的亮度盖掉 —— 它现在沿用当前占空比
- 2026-11-25 — **背光占空比上限从 30% 放开到 100%，默认占空比 15%→60%** —— R15 换成设计值 5.1Ω 后限流由电阻决定，满占空比约 60mA 正是屏的 IF 规格（60~75mA），不再需要靠 PWM 压电流；Web 端的超限拒绝同步放开。**不引入「电阻版本标记」**：NVS 里 0Ω 时期存的旧亮度照常恢复，觉得暗在 Web 上拖一次滑块即可（多一个机制换一次手动操作不划算）
- 2026-11-25 — **`REG44(0x44)` 是数字 MUX，位定义以 Linux 内核驱动 `sound/soc/codecs/es8311.h` 为准**（`bit[7]=ADC2DAC_SEL`、`bit[6:4]=ADCDAT_SEL`）—— 本项目旧注释写反了；实测 ADCDAT_SEL=5/6 时 **DAC 数据出现在 ASDOUT 左槽**，而 `0x68` 是 **DAC 输入直通、绕过整个 ADC 调制器**，用它做的回环证明不了麦克风通路
- 2026-11-25 — **麦克风通路故障已定位到 ES8311 的 ADC 侧，不是 ESP32 侧** —— F7 把 I2S RX 脚切到 GPIO23 做自环，读回完整斜坡（相邻差合法 95.9%、跨度 32752），证明 ESP32 的 I2S RX 通路完全正常；而 REG44=0xC8（ADC2DAC_SEL 回环）下 ASDOUT 仍恒定，证明 **ADC 本身没有输出**，不是 MUX 路由问题
- 2026-11-25 — **已排除的元凶**：ALC / 自动静音 / 噪声门（REG18=REG19=REG1A=0x00，上电默认就关）、PGA 增益（11 档写后读回均成功但输出纹丝不动）、LINSEL（4 档无差别）、MCLK 源切换（外部 256Fs ↔ 内部由 BCLK 生成，两种读数相同）
- 2026-11-25 — **最强假设：MIC1P/MIC1N 一侧开路或虚焊，PGA 输入浮空** —— 能同时解释「ADC 恒定」与「改 PGA 增益纹丝不动」；判据是量 ES8311 pin17/pin18 对 GND 应 ≈1.66V（内部偏置到 VMID），量到 0V 即开路
- 2026-11-25 — **判 DAC 直通不能用「读回值 == 发送值」** —— 写读之间有 DMA 延迟，读到的是前几轮的数据，相位对不上（第一轮 F7/F8 全部误判成 0%）；**相位无关的判据是「相邻样本差值恒为 +16」与「幅度跨度 ≈ 32752」**
- 2026-11-25 — **PCNT 的 `high_limit` 硬件上限 32767**，填 65000 配置失效、计出来全是 0；高频测量要靠 `pcnt_unit_config_t.flags.accum_count = 1`（溢出累加而非清零）；且 MCLK 引脚振铃会让读数偏大（实测 7181818 vs 期望 4096000），**权威值是 IDF 的 `I2S_IF` INFO 日志**
- 2026-11-25 — **`esp_codec_dev_set_in_gain()` 没有 bug**（曾误判）：它把 dB 值除以每档 6dB 换算成 `ADC_SCALE` 档位号，`set_in_gain(12.0)` → REG16=0x02 → 12dB
- 2026-11-25 — **软件侧已穷尽：ASDOUT 上没有数据流，只有固定 pattern** —— 改 `REG0A` 输出字长（16/18/20/24/32bit）、`REG17` ADC 音量、`REG14` 的 LINSEL/PGAGAIN、`REG18/19/1A` 的 ALC/噪声门、`REG44` 的 ADCDAT_SEL 与 ADC2DAC_SEL、MCLK 源与 `mclk_multiple`(256/384/512)、以及按驱动 open()+start() 完整重配 —— **全部读数纹丝不动**；而 I2C 寄存器读写完全正常（芯片 ID 0x83/0x11 正确）。寄存器正常但串行输出死 ⇒ **ES8311 的模拟部分没电**（AVDD/VMID/ADCVREF）是当前最强假设
- 2026-11-25 — **注入测试（K1）就绪**：GPIO5 用 LEDC（TIMER_2/CHANNEL_2，XTAL 40MHz 分频）输出 1kHz 方波，串 1kΩ 拉到 C4 的麦克风侧（MICP 节点，**麦克风不用拆**），判据是**过零率**（1kHz → ≈2000Hz，恒定 → 0Hz）；能一刀切分「ES8311 的 ADC 通路死了」与「麦克风器件/线路问题」
- 2026-11-25 — **C5 的 I2S0 做全双工时 RX 被驱动从 master 切成 slave**（`i2s_common: the rx channel on I2S0 is switched from master to slave`），伴随两条无害的 `i2s_channel_disable: the channel has not been enabled yet` ERROR；J1 用 RX 采样时钟脚时 BCLK/LRCK 读到恒定是**自采样的必然结果**，不能据此判断时钟有无
- 2026-11-25 — **万用表实测把故障缩到麦克风器件一侧** —— FB2(AVDD)=3.32V、C6(VMID)=1.62V、C4芯片端(MIC1P)=1.63V、C5芯片端(MIC1N)=1.63V、MICN=0V **全部正常**（「AVDD 缺电」假设被否掉）；**唯独 C4 麦克风端 MICP 只有 0.61V**，而 ZTS6216 在 3.3V 供电下输出偏置应 ≈1.65V（≈VDD/2）⇒ **麦克风没有交流输出**。差分通路本身是通的（差分 = 麦克风的交流），所以「ASDOUT 恒定 +1/-2」是差分恒为 0 的必然结果
- 2026-11-25 — **ZTS6216 规格**（用于核对引脚与工作点）：Pin1=OUT / Pin2、GND / Pin3=GND / Pin4=VDD，与网表一致；供电 1.5~3.6V；**输出直流偏置 ≈ VDD/2**（VDD=1.5V 时典型 0.9V）；**输出阻抗仅 100Ω @1kHz**（所以注入测试不用拆麦克风，信号只被衰减到约 70%）；pin2/pin3 两个地脚必须都可靠接地
- 2026-11-25 — **待确认的次要异常**：`C7`(ADCVREF) 实测 2.78V、`C8`(DACVREF) 2.8V，高于预期的 AVDD/2=1.66V；不影响采麦（VMID=1.62V 在 ADC 输入范围内），但影响播放，待查 C7/C8 是否焊好、容值是否 1uF
- 2026-11-25 — **注入测试源改用 GPIO4（CN1.2）而不是 GPIO5** —— GPIO5 是功放 CTRL 脚，用 LEDC 输出 1kHz 方波会让功放不停开关；本板 3.3V 轨只有 500mA 余量而 WiFi 仍在跑，**实测因此把 USB 整条链路搞掉过（Windows 侧设备直接消失，不是 WSL 的问题）**。GPIO4 引到 CN1 的 2.54mm 排针，插杜邦线比夹 0805 焊盘方便得多，且不碰功放
- 2026-11-25 — **K1 注入测试升级为双注入点** —— ① MICP 侧（测「麦克风+C4+ES8311」整条）② MIC1P 侧（绕过麦克风和 C4，只测 ES8311）；组合能直接区分「C4 虚焊开路」与「麦克风坏了」。判据是**过零率**（1kHz → ≈2000Hz，恒定 → 0Hz）
