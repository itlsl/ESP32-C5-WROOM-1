# display

显示屏：ST77916 面板（360×360 圆形 TFT，模组 NT150XV-C16-01，1.53 寸），QSPI 接口。

> **当前状态（2026-11-17）：显示已打通。** 开机即显示内嵌的小智 AI logo。
>
> 硬件根因是 **CS 片选线短路到地**（电气诊断：CS 是 7 根线里唯一"内部上拉也读 0"的，
> 对地 <~700Ω），重新焊接 FPC 座后面板恢复应答 —— `0x3A` 回读 `0x55`，
> 这是此前 85 种软件组合里从未出现过的面板真实值，说明软件配置本来就是对的。
>
> 软件侧最后调通的三个参数见文末「显示打通的关键参数」：
> `0x36` = 0xA8（MY｜MV｜BGR，逆时针转 90°）、`0x3A` = 0x55（**不能用屏厂 4 线 SPI 那份的 0x05**）、
> 整屏一笔写完（分块刷会留接缝横线）。

## 职责

- 用乐鑫托管组件 `espressif/esp_lcd_st77916` 驱动 ST77916 面板
- 用屏厂官方初始化序列初始化面板（`st77916_init.c`，由 `hardware/屏幕资料1.txt` 解析生成）
- 背光控制（与板载 LED 共用 GPIO2，由 `bsp` 代劳）
- 分区刷屏（每笔颜色传输都等 DMA 真正完成，调用方可以安全复用缓冲）
- 内嵌一张 360×360 RGB565 的小智 AI logo（`display_img.c`），开机即显示

## 对外接口

```c
esp_err_t display_init(void);
esp_err_t display_backlight_set(bool on);
esp_err_t display_fill_rect(int x, int y, int w, int h, uint16_t color);
esp_err_t display_fill_screen(uint16_t color);
esp_err_t display_draw_area(int x, int y, int w, int h, const uint16_t *pixels);
esp_err_t display_draw_test_pattern(void);
esp_err_t display_draw_image(void);   /* 刷内嵌的小智 logo */
esp_err_t display_push_frame(const uint16_t *frame);  /* 刷调用方合成好的一整帧 */
esp_err_t display_copy_logo(uint16_t *dst);           /* 把内嵌图拷进调用方的缓冲 */
esp_err_t display_push_band(int y, int rows, const uint16_t *pixels); /* 刷一条横向分区，返回时 DMA 已完成 */
esp_err_t display_copy_logo_band(int y, int rows, uint16_t *dst);     /* 拷小智图的某几行 */
```

分辨率 `DISPLAY_WIDTH` / `DISPLAY_HEIGHT` = 360 × 360，RGB565。

## 显示打通的关键参数（2026-11-17）

调通这一轮踩了三个坑，全是"形状对、颜色/接缝不对"这一类，值都记在这里：

| 项 | 值 | 说明 |
|---|---|---|
| `0x36` MADCTL | **0xA8** | `MY(0x80)｜MV(0x20)｜BGR(0x08)`。MV=1 行列交换 → 画面整体**逆时针转 90°**（硬件旋转，绘图代码不用改）；MY 决定方向，反了就换成 `0x68`（MX 替 MY）。**不要调 `esp_lcd_panel_swap_xy()` / `mirror()`** —— 会覆盖驱动里的 MADCTL 缓存 |
| `0x3A` COLMOD | **0x55** | 屏厂序列里写的是 `0x05`，那是**给 4 线 SPI 的**。走 QSPI 时用 `0x05` 的表现是：形状全对但颜色整个乱掉（青蓝渐变变成绿/黄/橙/粉紫，渐变区还出现斜的色带） |
| 地址窗口 | `0x2A`/`0x2B` = 0~359 | 屏厂序列没给窗口，init 之后要显式补发一遍 |
| 刷屏方式 | **一次写完，中间不切成多笔** | 见下面「刷屏为什么必须一笔发完」 |

### 分块刷屏为什么曾经出现细横线（已修复）

之前按 40 行分块刷时，块交界处会出现细横线，一度被判断成"SPI 分笔边界错 1 像素"。
**真正的根因是 DMA 缓冲被提前复用**：

- `esp_lcd_panel_io_tx_color()` 内部是 `spi_device_queue_trans()` **异步排队**，
  函数返回时 DMA 可能还在读调用方的缓冲；
- 旧 `flush_area()` 在循环里立刻用同一块 `s_buf` 准备下一块，
  上一块还在传输的像素就被覆盖了。

现在 `display.c` 用一个二值信号量同步：颜色传输完成回调里 give，
`draw_bitmap_sync()` 在每笔之后 take，返回时 DMA 一定已经结束。
所以分块刷屏是安全的，`display_push_band()` 返回后调用方可以立刻复用缓冲。

**当前方案**：`ui` 组件按 40 行分区合成、分区刷（`display_push_band()`），
不再持有 259KB 整帧缓冲。`display_push_frame()` 仍保留给需要整帧的调用方。
分块行数 `LCD_BLOCK_ROWS` 现在是 **20 行**（原来 40 行）：分块缓冲
`360×20×2 = 14400` 字节，从堆上省下 14400 字节 —— 这台板子的堆要留给
TLS 握手（一整块连续的十几 KB），少一块大缓冲就少一次堆碎片。

> 判读这类问题时记住：**形状对、颜色乱 → 位序/格式错**；
> **形状和颜色都对、只是有横向细线 → 先查 DMA 缓冲有没有被提前复用**。

## 已知限制

- **堆剩 ~280KB**（UI 改成 40 行分区合成，只常驻 28.8KB 带缓冲）。
  实测启动后 `剩余堆 280204`，足够放开 WiFi + Web。
- 背光默认 60% 占空比；R15 已换成 5.1Ω，占空比上限放开到 100（可在 Web 上拖滑块调亮）
  （`BSP_BACKLIGHT_DUTY_MAX`），不能调到 100%（200~300mA 无阻流，会压塌 3.3V 轨）。
- 画面整体偏绿（照片上白色区域呈薄荷绿），`0x21` inversion 与 BGR 都已按屏厂配置，
  怀疑是背光色温 + 相机白平衡，未继续深究。
- logo 实际分辨率 288×288 放大显示（圆形屏上约 80% 直径），四周是纯白底。
- 临时排查代码还在（`display_start_interface_sweep()`、`display_start_pin_diag()`、
  `display_start_orientation_scan()` 及配套的 pin 诊断、方向扫描、测试图绘制），
  显示已打通后应当删除。

## 硬件连接

| 屏模组脚 | 信号 | ESP32-C5 GPIO | 网表 net |
|---|---|---|---|
| 1 | K（背光负） | 经 Q1 切换 | `LEDK` |
| 2 | A（背光正） | 经 R15 限流 | `LEDA` |
| 4 | CS | GPIO3 | `SPI_CS` |
| 5 | SCL | GPIO0 | `SPI_SCK` |
| 6 | RESET | GPIO1 | `SPI_RESET` |
| 7 | IO3 | GPIO6 | `SPI_D3` |
| 8 | IO2 | GPIO7 | `SPI_D2` |
| 9 | IO1 | GPIO8 | `SPI_D1` |
| 10 | IO0 | GPIO9 | `SPI_D0` |
| 11 | TE | 未接 | — |
| 12 / 13 | VCC / IOVCC | +3V3 | — |
| 14~16 | GND | GND | — |

面板是 **QSPI**（4 根双向数据线 IO0~IO3），**没有 DC 脚** —— 所以只能走驱动组件的 QSPI 模式
（`ST77916_PANEL_IO_QSPI_CONFIG`，`dc_gpio_num = -1`），走普通 SPI 模式缺 DC 脚用不了。

## 依赖

- `bsp`：背光、引脚
- `esp_driver_spi`、`esp_lcd`：SPI 总线与面板框架
- `espressif/esp_lcd_st77916`：ST77916 面板驱动（托管组件，v2.0.2）

## 踩过的坑

- **初始化序列必须用屏厂那份，不能用驱动内置默认表**。默认表第一条是 `0xF0=0x08`，
  屏厂要的是 `0xF0=0x28` —— 差的就是 **bit5，它是 QSPI 模式使能位**。
  bit5 没置位时面板按普通 SPI 解读数据流，全程无响应（背光可能都不亮，像"屏坏了"）。
  屏厂序列存在 `st77916_init.c`（由 `hardware/屏幕资料1.txt` 解析生成，192 条命令），
  经 `st77916_vendor_config_t.init_cmds` 传入。
  屏厂序列与默认表的其他差异：多了 `0x21`(INVON)、`0x11`(SLPOUT)，以及一整段 `0x60~0xAF`
  的 ST77916 专属寄存器。**唯一要改的是 `0x3A`：屏厂写 `0x05`（4 线 SPI 用），QSPI 必须用 `0x55`。**
- **SPI host 用 `SPI2_HOST`，不能用 `SPI1_HOST`** —— C5 上 `SPI1_HOST` 被 flash(MSPI) 占用，
  `spi_bus_initialize` 会报 `SPI bus already initialized`。
- **背光限流电阻 R15 必须是 5.1Ω，不能是 10KΩ**。屏背光 If=60~75mA、VF=3.0V，
  R15=10K 会把电流限到 0.03mA，背光永远不亮。限流值 = (3.3−3.0)/0.06 ≈ 5Ω。
- **背光是高电平点亮**（Q1 是 S8050 NPN 低边开关，基极经 R13 接 GPIO2、R14 下拉到地），
  `bsp_led_set()` 里写成低电平点亮会让背光永远不亮。
- **分块刷屏的细横线不是面板问题，是 DMA 缓冲被提前复用**：`tx_color()` 异步排队，
  旧 `flush_area()` 下一轮立刻覆盖 `s_buf`，把还在传输的像素踩坏。加完成信号量后
  40 行分块刷完全正常，UI 因此不再需要 259KB 整帧缓冲。
- **C5 的 strapping 是 GPIO26/27/28**（I2C 的 SDA/SCL 和 BOOT 键），不是 GPIO0/8/9。
  面板数据线用 GPIO0/6/7/8/9，不影响启动模式。
- **背光不能在 `display_init()` 里就点亮**：WiFi 初始化是全程电流尖峰最大的时刻，
  背光负载叠上去会把 3.3V 轨拉低，触发 `E BOD: Brownout detector was triggered` →
  芯片复位 → USB 重新枚举 → 串口掉线 → 再复位，**形成棕断重启循环，表现为串口一直断开重连**。
  现在背光改由 `app_main` 在 `net_start()` 之后才点亮。
- **棕断阈值说明**：`CONFIG_ESP_BROWNOUT_DET_LVL=7` 对应 **2.51V**（C5 的 7 档里最宽松的一档）。
  触发棕断说明 3.3V 轨真的塌到了 2.5V 以下，不是轻微纹波 —— 属于供电余量问题，
  建议换粗一点的 USB 线或用 5V/2A 充电头供电，配置 WiFi 前尤其要注意。

## 排查记录（2026-11-16，「只有背光没有图像」）

现象：背光亮（LEDA/LEDK 通路正常，说明 FPC 至少 1、2 脚接通且 3.3V 有电），
但屏幕全黑，没有任何图形。

软件侧已排除的可能（每一条都实机验证过）：

| 项 | 覆盖范围 | 结果 |
|---|---|---|
| 接口模式 | QSPI（命令单线走 MOSI=data0、像素数据四线 quad）+ 4 线 SPI（D/C+MOSI） | 都不行 |
| 数据线序 | 4 根线全部 **24 种排列** | 都不行 |
| 4 线 SPI 的 DC/MOSI | 4 根线上的全部 **12 种有序组合** | 都不行 |
| 接线角色错位 | CS↔SCK 互换、RST 与 4 根数据线分别互换（5 种场景） | 都不行 |
| 初始化序列 | Moji2 那份（184 条）+ 屏厂原始那份（193 条，含 `0x29`/`0x2C`） | 都不行 |
| 时钟 | 10MHz 与驱动默认 40MHz | 都不行 |
| 寄存器回读 | `0x3A`/`0x36`，61 种组合全部试过 | **恒为 0x00/0xFF，从未出现面板真实值 0x55/0x05** |

结论：**面板一次都没有应答过命令**，问题不在软件配置，而在「ESP32 → 面板」这一段的硬件：
PCB 走线、FPC 接触，或模组本身不良。

顺带确认过的事实（可放心引用）：

- 网表无误：`FPC3.12/13`（VCC/IOVCC）确实接 +3V3，`FPC3.4~10` 分别是 CS/SCL/RESET/IO3~IO0，
  `FPC3.11`(TE) 未接；显示相关网络上没有别的负载
- 模组管脚 → GPIO 换算与数据手册表 3-1 一致：4=GPIO2、5=GPIO3、6=GPIO0、7=GPIO1、
  8=GPIO6、9=GPIO7、10=GPIO8、11=GPIO9、15=GPIO28
- Moji2 那份参考实现来自 `movecall-moji2_esp32s3.cc`（**S3 板**），C5 目录里并没有 C5 专用实现，
  所以「Moji2 能跑」不等于「C5 上同款接法一定行」
- 模组图纸 NOTE 6 写的是「Interface: 4Wire SPI」，但市售同款 16P 模组普遍标 QSPI，
  两张初始化表的表头完全同源 —— 图纸那句话大概率是模板文字，但两种接口都已实测排除

> 临时排查代码（`display_start_interface_sweep()`：接口/线序/角色扫描 + 寄存器回读）
> 定位硬件问题后应当删除。

## 2026-11-17 追加：串口/烧录链路修复（与显示问题无关，但会伪装成显示问题）

排查显示时发现板子"一直像卡在手动烧录模式、看不到日志、串口反复掉线"，一度以为是
固件或 USB 线的问题，实际是三件独立的事：

| 现象 | 真实原因 | 处理 |
|---|---|---|
| 复位后芯片进下载模式、app 起不来 | **BOOT 上拉 R16 原为 10K 太弱** —— ROM 复位后只在几微秒内采样 IO28，10K 上拉在 3.3V 轨爬升期拉不起来，采样到 LOW → `boot:0x9 (DOWNLOAD)`。手册 `ESPC5-32_User_Manual.pdf` Table 2.1：IO28 = LOW 就是下载模式 | **R16 改 1K**，上电即正常启动 |
| 烧录后芯片不重启、跑的还是旧代码 | `idf.py flash` 走 stub 模式，它的 USB 复位命令经 WSL usbip 转发后芯片收不到 | 改用 `esptool --no-stub --after hard-reset write-flash @flash_args` |
| 串口反复断开重连 | **棕断复位循环**：`net_init()` 内部就调了 `esp_wifi_start()`，射频校准（`phy_init`）电流尖峰把 3.3V 拉到 2.51V 以下 → 棕断 → USB 重新枚举 → 掉线 | 排查期间跳过 `net_init()`；根治要改善供电（换粗 USB 线 / 5V2A 电源） |

另外两条已确认的事实：

- **GPIO0 没有 strapping 功能**（手册 Table 2.2：IO0 = GPIO0/XTAL_32K_P/LP_GPIO0/LP_UART_DTRN），
  屏幕 SCK 用 GPIO0 合法，BOOT 判定只看 IO28
- WSL 侧 USB 重新枚举后 **`/dev/ttyACM*` 设备号会变**（ttyACM0 ↔ ttyACM1），
  `hardware/usb_watchdog.sh` 已改成用通配符判断

## 显示侧最新证据：信号线被面板侧钳在低电位（2026-11-17 电气诊断）

### 测法

`lcd_pin_diag()`（display.c）在 SPI 初始化之前对每根信号线做两次测量：

1. 配成 `GPIO_MODE_OUTPUT` 推挽并拉高 → 读 pad 电平（看板子这边有没有把高电平送出去）
2. 释放为 `GPIO_MODE_INPUT` 并打开内部上拉（~45K）→ 再读 pad 电平

### 实测结果

```
SCK GPIO0  输出高=0 内部上拉=1  => 被钳在低(非硬短)
RST GPIO1  输出高=0 内部上拉=1  => 被钳在低(非硬短)
CS  GPIO3  输出高=0 内部上拉=0  => 对地强下拉/短路
D0  GPIO9  输出高=0 内部上拉=1  => 被钳在低(非硬短)
D1  GPIO8  输出高=0 内部上拉=1  => 被钳在低(非硬短)
D2  GPIO7  输出高=0 内部上拉=1  => 被钳在低(非硬短)
D3  GPIO6  输出高=0 内部上拉=1  => 被钳在低(非硬短)
```

### 怎么读

- **不是硬短路**：RST 与四根数据线在内部 45K 上拉下能被拉到高，说明对地没有低阻通路
  （上一版"RESET 短接到地"的判断据此被推翻）
- **但 ESP32 推挽输出高时 pad 仍是低**：7 根线同时如此，不可能每根各自短路 ⇒ 存在共同上游原因
- **最符合的解释：面板 IO 域没有电**。屏模组 VCC(pin12) / IOVCC(pin13) 若未到 3.3V，
  面板 IO 脚的 ESD 保护二极管会把信号脚钳在 0V 附近 —— 推挽强驱动时二极管导通（pad 读 0），
  换成 45K 弱上拉时二极管几乎不导通（pad 能到 3.1V，读 1），两种读数正好自洽
- **背光回路不经过 VCC/IOVCC**：LEDA(pin2)→R15→+3V3、LEDK(pin1)→Q1 集电极→GND，
  所以"背光亮 + 面板逻辑无响应"可以同时成立 —— 屏只接上了背光电源
- **CS 是唯一的异常**：内部上拉也读 0，说明对地有 <~700Ω 的下拉，需单独查
  （PCB 上 FPC3.4 走线短路到地？）

### 待测

万用表：

| 测点 | 期望 | 若不符说明 |
|---|---|---|
| FPC3.12 (VCC) 对 GND 电压 | 3.3V | 屏模组逻辑供电没到 |
| FPC3.13 (IOVCC) 对 GND 电压 | 3.3V | 同上 |
| FPC3.4 (CS) 对 GND 电阻（断电） | > 1kΩ | 近 0 则 CS 短路到地 |

> 已知排线本身没问题：屏模组图纸（`hardware/屏幕资料2.pdf`）的 16 脚定义
> （1=K 2=A 3=GND 4=CS 5=SCL 6=RESET 7=IO3 8=IO2 9=IO1 10=IO0 11=TE 12=VCC 13=IOVCC 14~16=GND）
> 与网表 FPC3.1~FPC3.16 **逐脚一致**，方向、位置、每脚对应都正确。

