# display

显示屏驱动：ST77916 面板（360×360 圆形 TFT，模组 NT150XV-C16-01，1.53 寸），QSPI 接口。

位于交互层最底 —— 它**只负责把像素送出去**，不知道画的是什么。
内容由 [ui](../ui/README.md) 合成好后交给这里。

## 职责

- 用乐鑫托管组件 `espressif/esp_lcd_st77916` 驱动 ST77916 面板
- 用**屏厂官方初始化序列**初始化面板（`st77916_init.c`，由 `hardware/屏幕资料1.txt` 解析生成）
- 背光控制（与板载 LED 共用 GPIO2，由 [bsp](../bsp/README.md) 代劳）
- **分区刷屏** —— 每笔颜色传输都等 DMA 真正完成，调用方可以安全复用缓冲
- 不持有任何整帧缓冲，也不持有分块缓冲 —— 绘制数据全部由调用方的分区缓冲直接送来

## 对外接口

```c
esp_err_t display_init(void);
esp_err_t display_backlight_set(bool on);
esp_err_t display_push_band(int y, int rows, const uint16_t *pixels); /* 刷一条横向分区，返回时 DMA 已完成 */
esp_err_t display_copy_logo_band(int y, int rows, uint16_t *dst);    /* 拷小智图的某几行 —— 当前无调用者 */
```

分辨率 `DISPLAY_WIDTH` / `DISPLAY_HEIGHT` = 360 × 360，RGB565。

## 关键参数

> 这几个值是这块屏能工作的前提，改错了表现是「形状对、颜色/接缝不对」。

| 项 | 值 | 说明 |
|---|---|---|
| `0x36` MADCTL | **0xA8** | `MY(0x80)｜MV(0x20)｜BGR(0x08)`。MV=1 行列交换 → 画面整体**逆时针转 90°**（硬件旋转，绘图代码不用改）；MY 决定方向，反了就换成 `0x68`（MX 替 MY）。⚠️ **不要调 `esp_lcd_panel_swap_xy()` / `mirror()`** —— 会覆盖驱动里的 MADCTL 缓存 |
| `0x3A` COLMOD | **0x55** | 屏厂序列里写的是 `0x05`，那是**给 4 线 SPI 的**。走 QSPI 时用 `0x05` 的表现是：形状全对但颜色整个乱掉（青蓝渐变变成绿/黄/橙/粉紫，渐变区还出现斜的色带） |
| 地址窗口 | `0x2A`/`0x2B` = 0~359 | 屏厂序列没给窗口，init 之后要显式补发一遍 |
| 刷屏方式 | **一次写完，中间不切成多笔** | 见下面「刷屏机制」 |

> **判读这类问题的口诀**：形状对、颜色乱 → 位序/格式错；
> **形状和颜色都对、只是有横向细线 → 先查 DMA 缓冲有没有被提前复用**。

### 为什么必须走 QSPI

面板是 **QSPI**（4 根双向数据线 IO0~IO3），**没有 DC 脚** —— 普通 SPI 靠 D/C 引脚区分
「命令还是数据」，这里没这根线，所以只能走驱动组件的 QSPI 模式
（`ST77916_PANEL_IO_QSPI_CONFIG`，`dc_gpio_num = -1`），走普通 SPI 模式缺 DC 脚用不了。

QSPI 的代价：占 7 个引脚、4 根数据线顺序容易搞错、时钟只能上 **10MHz**（FPC 走线长，
40MHz 四线 QSPI 信号完整性存疑）。

### 初始化序列必须用屏厂那份

**不能用驱动内置的默认表** —— 默认表第一条是 `0xF0=0x08`，屏厂要的是 `0xF0=0x28`，
**差的就是 bit5，它是 QSPI 模式使能位**。bit5 没置位时面板按普通 SPI 解读数据流，
全程无响应（背光可能都不亮，像"屏坏了"）。

屏厂序列与默认表的其他差异：多了 `0x21`(INVON)、`0x11`(SLPOUT)，以及一整段 `0x60~0xAF`
的 ST77916 专属寄存器。**唯一要改的是 `0x3A`：屏厂写 `0x05`（4 线 SPI 用），QSPI 必须用 `0x55`。**

屏厂序列共 192 条，另**补了 3 条**（`0x36` 方向、`0x2A`/`0x2B` 地址窗口），
末尾去掉 `0x2C`(Memory Write，写显存是驱动的活) 换成 `0x29`(开显示)。

### 刷屏机制

**① 必须等 DMA 结束**

`esp_lcd_panel_io_tx_color()` 内部是 `spi_device_queue_trans()` **异步排队**，
函数返回时 DMA 可能还在读调用方的缓冲。旧实现下一轮立刻覆盖同一块缓冲，
把还在传输的像素踩坏 —— 表现为**块交界处出现细横线**（一度被误判成"SPI 分笔边界错 1 像素"）。

现在用一个二值信号量同步：颜色传输完成回调里 give，`draw_bitmap_sync()` 在每笔之后 take，
返回时 DMA 一定已经结束。**所以 `display_push_band()` 返回后调用方可以立刻复用缓冲。**

**② 一笔必须发完，不能切分**

C5 的 SPI 单笔上限是 256KB，io 层会按 `.max_transfer_sz` 把每一笔切分。
**每笔边界处会错开 1 个像素** —— 累积起来就是"画面整体偏上 + 左边几条阶梯细线"。
所以 `LCD_BUF_PIXELS = 360 × LCD_BLOCK_ROWS` 同时也是 io 层的单笔上限，分块粒度和单笔上限是同一个数。

**③ 粒度**

| 层 | 常量 | 值 | 含义 |
|---|---|---|---|
| UI 合成粒度 | `UI_DRAW_BAND_ROWS` | **10 行 = 7200 字节** | ui 每合成一带就刷一带 |
| 驱动分块粒度 | `LCD_BLOCK_ROWS` | **20 行 = 14400 字节** | `tx_color` 的单笔上限 |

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

## 依赖

- `bsp`：背光、引脚
- `esp_driver_spi`、`esp_lcd`：SPI 总线与面板框架
- `espressif/esp_lcd_st77916`：ST77916 面板驱动（托管组件，v2.0.2）

## 注意事项

- **SPI host 用 `SPI2_HOST`，不能用 `SPI1_HOST`** —— C5 上 `SPI1_HOST` 被 flash(MSPI) 占用，
  `spi_bus_initialize` 会报 `SPI bus already initialized`。
- **背光限流电阻 R15 必须是 5.1Ω，不能是 10KΩ** —— 屏背光 If=60~75mA、VF=3.0V，
  R15=10K 会把电流限到 0.03mA，背光永远不亮。限流值 = (3.3−3.0)/0.06 ≈ 5Ω。
- **背光是高电平点亮** —— Q1 是 S8050 NPN 低边开关，基极经 R13 接 GPIO2、R14 下拉到地。
  `bsp_led_set()` 里写成低电平点亮会让背光永远不亮。
- **背光不能在 `display_init()` 里就点亮** —— WiFi 初始化是全程电流尖峰最大的时刻，
  背光负载叠上去会把 3.3V 轨拉低，触发棕断复位 → USB 重新枚举 → 串口掉线 → 再复位，
  **形成棕断重启循环，表现为串口一直断开重连**。
  现在背光改由 `app_main` 在 `net_start()` 之后才点亮。
- **C5 的 strapping 是 GPIO26/27/28**（I2C 的 SDA/SCL 和 BOOT 键），不是 GPIO0/8/9。
  面板数据线用 GPIO0/6/7/8/9，不影响启动模式。
- **堆余量**（实测）：WiFi 连上后空闲堆 **109KB**、最大连续块 **86KB**；
  发起模型请求时降到 **101KB / 82KB**。TLS 握手需要一整块 **16.7KB 连续**内存，
  现在有约 5 倍余量。
- **画面整体偏绿**（照片上白色区域呈薄荷绿）—— `0x21` inversion 与 BGR 都已按屏厂配置，
  怀疑是背光色温 + 相机白平衡，未继续深究。
- **⚠️ 可优化项：`display_img.c` 是 259KB 的死数据。** 里面内嵌的 360×360 RGB565
  小智图（约 1.08MB 源码 → **259,200 字节二进制**）自 2026-12-04 起**没有任何调用者**
  （`display_copy_logo_band()` 也没人调），但仍被 `CMakeLists.txt` 编译进固件 ——
  **占 app 分区（1.875MB）的 13.8%**。删掉 `display_img.c` 与 `display_copy_logo_band()`
  即可白赚这么多空间。这块板子无 PSRAM、Flash 只有 4MB，空间很金贵。
