# display

显示屏：ST77916 面板（360×360 圆形 TFT，模组 NT150XV-C16-01，1.53 寸），QSPI 接口。

> **当前状态（2026-11-17）：显示已打通。** 开机即显示内嵌的小智 AI logo。
>
> 硬件根因是 **CS 片选线短路到地**（电气诊断：CS 是 7 根线里唯一"内部上拉也读 0"的，
> 对地 <~700Ω），重新焊接 FPC 座后面板恢复应答 —— `0x3A` 回读 `0x55`，
> 这是此前 85 种软件组合里从未出现过的面板真实值，说明软件配置本来就是对的。
>
> 软件侧最后调通的三个参数见文末「显示打通的关键参数」：
> `0x36` = 0x08（BGR）、`0x3A` = 0x55（**不能用屏厂 4 线 SPI 那份的 0x05**）、
> 整屏一笔写完（分块刷会留接缝横线）。

## 职责

- 用乐鑫托管组件 `espressif/esp_lcd_st77916` 驱动 ST77916 面板
- 用屏厂官方初始化序列初始化面板（`st77916_init.c`，由 `hardware/屏幕资料1.txt` 解析生成）
- 背光控制（与板载 LED 共用 GPIO2，由 `bsp` 代劳）
- 刷屏（整屏一笔写完；堆不够时退回分块刷）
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
```

分辨率 `DISPLAY_WIDTH` / `DISPLAY_HEIGHT` = 360 × 360，RGB565。

## 显示打通的关键参数（2026-11-17）

调通这一轮踩了三个坑，全是"形状对、颜色/接缝不对"这一类，值都记在这里：

| 项 | 值 | 说明 |
|---|---|---|
| `0x36` MADCTL | **0x08** | 只开 BGR 位（bit3），其余保持屏厂默认 0。**不要调 `esp_lcd_panel_swap_xy()` / `mirror()`** —— 一调就把方向拧歪（之前设 swap_xy(true) 导致画面转 90°） |
| `0x3A` COLMOD | **0x55** | 屏厂序列里写的是 `0x05`，那是**给 4 线 SPI 的**。走 QSPI 时用 `0x05` 的表现是：形状全对但颜色整个乱掉（青蓝渐变变成绿/黄/橙/粉紫，渐变区还出现斜的色带） |
| 地址窗口 | `0x2A`/`0x2B` = 0~359 | 屏厂序列没给窗口，init 之后要显式补发一遍 |
| 刷屏方式 | **一次写完，中间不切成多笔** | 见下面「刷屏为什么必须一笔发完」 |

### 刷屏为什么必须一笔发完

**每一笔 SPI 传输的边界处会错开 1 个像素。**

`esp_lcd_panel_io` 会按 `.max_transfer_sz` 把一次 `tx_color` 切成多笔发送，
而每个笔与笔的交界处面板就会错 1 个像素。累积起来的表现是：

- 画面整体偏上（每错一处累积 1 像素）
- 画面上出现横向的阶梯细线（错位处的边界）

所以**一次要写的像素必须是一笔连续的 SPI 传输**，中间不能被切开。

C5 的 SPI 单笔上限是 256KB（`SPI_MS_DATA_BITLEN = 0x3FFFF`），
所以 360×360×2B = 259200 字节刚好能一笔发完 —— 但那需要 253KB 的 SRAM，
堆只剩 56KB，WiFi / 音频都放不下。

**当前的方案**：`ui` 组件把整屏合成进一块 360×360 的帧缓冲，
用 `display_push_frame()` **一笔**写完（259200 字节 < 262143）→ **零错位**。

帧缓冲由 `ui` 组件持有且**常驻**（259KB）。原因是 ESP-IDF 的堆对这种大块
不友好：申请一次再释放之后，堆里的连续大块会被打散（实测最大连续块从
262144 掉到 25804），第二次申请同样大小的块必然失败 —— 所以只能一次申请、
长期复用。详见 `components/ui/README.md`。

`display` 自己的分块缓冲（40 行 / 28.8KB）改成**按需申请**：
只有 `fill_rect` / `draw_area` / 测试图才会用到，整屏 UI 走不到这条路，
这 28.8KB 就让给别的组件。

> 判读这类问题时记住：**形状对、颜色乱 → 位序/格式错**；
> **形状和颜色都对、只是偏 + 有细线 → SPI 分笔边界**。

## 已知限制

- **堆剩 ~50KB**（`ui` 的整帧缓冲常驻 259KB）。放开 WiFi + mbedTLS 之前必须改：
  要么 `ui` 改成"分区合成 + 分区刷"（每区一笔，缝落在分隔线上），
  要么把分辨率降到 256×256（缓冲 128KB）。
- 背光当前 15% 占空比，偏暗；R15 短接成 0Ω 时不能调到 100%（200~300mA 无阻流）。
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
- **整屏缓冲要 259KB，堆只有 300KB 出头**。现在优先一次分配整屏（一次 CASET/RASET +
  一次 RAMWR 写完，没有块接缝），分配失败才退回 40 行一块（会有接缝横线）。
  代价是**剩余堆只剩 ~56KB**，放开 WiFi 前必须改成图存 flash + 小块刷。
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

