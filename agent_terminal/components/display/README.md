# display

显示屏：ST77916 面板（360×360 圆形 TFT，模组 NT150XV-C16-01，1.53 寸），QSPI 接口。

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
