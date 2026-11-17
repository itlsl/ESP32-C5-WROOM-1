# display

显示屏：ST77916 面板（360×360 圆形 TFT，模组 NT150XV-C16-01，1.53 寸），QSPI 接口。

> **当前状态：背光亮、无图像。软件侧已排除 85 种组合（见文末「排查记录」），
> 最新证据指向 RESET 网络被外部拉低/短接到地 —— 面板被永久按在复位态，
> 所以任何命令都不会应答。待用万用表在 FPC3.6 上确认。**

## 职责

- 用乐鑫托管组件 `espressif/esp_lcd_st77916` 驱动 ST77916 面板
- 用屏厂官方初始化序列初始化面板（`st77916_init.c`）
- 背光控制（与板载 LED 共用 GPIO2，由 `bsp` 代劳）
- 分块刷屏（板上无 PSRAM，装不下整屏缓冲）

## 对外接口

```c
esp_err_t display_init(void);
esp_err_t display_backlight_set(bool on);
esp_err_t display_fill_rect(int x, int y, int w, int h, uint16_t color);
esp_err_t display_fill_screen(uint16_t color);
esp_err_t display_draw_area(int x, int y, int w, int h, const uint16_t *pixels);
esp_err_t display_draw_test_pattern(void);
```

分辨率 `DISPLAY_WIDTH` / `DISPLAY_HEIGHT` = 360 × 360，RGB565。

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
  屏厂序列与默认表的其他差异：缺 `0x21`(INVON)、`0x11`(SLPOUT)、`0x3A=0x05`(RGB565)，
  以及一整段 `0x60~0xAF` 的 ST77916 专属寄存器。
- **SPI host 用 `SPI2_HOST`，不能用 `SPI1_HOST`** —— C5 上 `SPI1_HOST` 被 flash(MSPI) 占用，
  `spi_bus_initialize` 会报 `SPI bus already initialized`。
- **背光限流电阻 R15 必须是 5.1Ω，不能是 10KΩ**。屏背光 If=60~75mA、VF=3.0V，
  R15=10K 会把电流限到 0.03mA，背光永远不亮。限流值 = (3.3−3.0)/0.06 ≈ 5Ω。
- **背光是高电平点亮**（Q1 是 S8050 NPN 低边开关，基极经 R13 接 GPIO2、R14 下拉到地），
  `bsp_led_set()` 里写成低电平点亮会让背光永远不亮。
- **没有 PSRAM，整屏缓冲放不下**：360×360×2B = 259KB，可用堆只有 233KB。
  所有绘制走 `flush_area()` 分块流式刷，每块 40 行（28.8KB）。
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

## 显示侧最新证据：RESET 线疑似短接到地

固件新增 `log_lcd_pin_levels()`，在 SPI 配置完、面板复位释放之后打印各信号线 pad 电平：

```
引脚电平 SCK=0 RST=0 CS=0 D0=0 D1=0 D2=0 D3=0
```

驱动 `esp_lcd_st77916` **确实**把 GPIO1 配成 `GPIO_MODE_OUTPUT`，并在复位时
`gpio_set_level(GPIO1, 1)` 释放为高，但 pad 实测仍是 0 ⇒ **输出被外部拉低**。
改用 `SWRESET` 软件复位（`reset_gpio_num = -1`，完全不碰 RST 脚）同样零应答，
佐证硬件复位一直在生效。

⇒ 下一步：断电用万用表量 **FPC 连接器 FPC3.6（RESET）焊盘对 GND 的电阻**，
再通电量模组侧第 6 脚电压（0V = 短路）。

