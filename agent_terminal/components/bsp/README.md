# bsp

板级支持层：**所有硬件细节的唯一落点**。位于依赖链最底 —— 上层组件只调用这里的接口，不直接碰 GPIO。

## 职责

- 集中定义引脚（`include/bsp_pins.h`），推导依据是 `hardware/` 网表 + ESP32-C5 数据手册表 3-1
- 显示屏背光（GPIO2 → Q1，LEDC PWM 调光）
- BOOT 键读取
- I2C 总线（GPIO26/27）
- 温度传感器的模拟输入脚 CN1.2 = IO4（`BSP_PIN_TEMP_ADC`）

## 对外接口

```c
esp_err_t bsp_init(void);
void      bsp_led_set(bool on);
bool      bsp_led_get(void);
void      bsp_display_backlight_set(bool on);
esp_err_t bsp_backlight_set_duty(uint8_t duty_percent);
uint8_t  bsp_backlight_get_duty(void);
bool      bsp_key_boot_pressed(void);
i2c_master_bus_handle_t bsp_i2c_bus(void);
esp_err_t bsp_i2c_add_device(uint8_t addr, i2c_master_dev_handle_t *out_dev);
```

## 关键约定

> 改这块代码、或接线时必须知道的几条。

**引脚号不是 GPIO 号** —— 网表里写的是模组管脚号（U1.x），要按数据手册表 3-1 换成 GPIO。

**背光和板载 LED 共用 GPIO2** —— `bsp_led_set()` 和 `bsp_display_backlight_set()` 实际是同一个动作，
写成两个函数只是让调用点读起来符合语义。**没法单独关背光而留 LED 亮。**

**背光是高电平点亮** —— Q1 是 S8050（NPN）低边开关：发射极接地、集电极接 LEDK、
基极经 R13(1K) 接 GPIO2 并由 R14(10K) 下拉。GPIO2 输出**高**时 Q1 导通、LEDK 接地、背光有电流。
写成"低电平点亮"会永远不亮。

**背光用 LEDC 硬件 PWM 调光** —— GPIO2 → LEDC channel 0（**25kHz、10bit**），
占空比即亮度平均比例。C5 的 LEDC 走 GPIO matrix，任意 GPIO 都能挂。
`bsp_led_set()` 是 `bsp_backlight_set_duty(0/100)` 的封装。

**背光电流上限由板上 R15 决定，不由软件决定** —— R15 出厂贴的是 10KΩ（设计错误），
就算占空比 100% 电流也只有 0.3mA（实测 81µA），**背光不可能点亮**。
现已换成设计值 **5.1Ω**，满占空比约 60mA（屏 IF=60~75mA），占空比才能全量程放开。

**`bsp_led_set(true)` 要沿用当前占空比，不能写死默认值** —— 写死 `BSP_BACKLIGHT_DEFAULT_DUTY`
的话，开机就把用户在 Web 上调好的亮度盖掉。

**BOOT 键是 GPIO28，不是 GPIO0** —— GPIO0 在这块板上是 SPI 的 SCK。
C5 的 strapping 管脚是 GPIO26/27/28，**GPIO28 拉低 = 芯片进下载模式**。

**SW3 接的是芯片 EN 脚** —— 按下会复位芯片，无法读取状态；能读的只有 SW2（BOOT，GPIO28）。

**I2S 的收发在网表上是反的**（当前语音功能未启用，但引脚定义还在 `bsp_pins.h` 里）——
网表 net 名 `DOUT` 其实是 `GPIO12 → U2.7 (ASDOUT)`，而 ASDOUT 是 ES8311 的 **ADC 输出**；
net 名 `DIN` 其实是 `GPIO23 → U2.9 (DSDIN)`，是 **DAC 输入**。
也就是说**芯片的发送脚被接到了 codec 的输出脚上** —— 输出对输出打架，
播放时每个 BCLK 跳变都产生电流脉冲，把 3.3V 轨拉塌成棕断复位。
所以 `bsp_pins.h` 里把两个引脚的角色**对调**了：`BSP_PIN_I2S_DOUT = GPIO23`（→ DSDIN）、
`BSP_PIN_I2S_DIN = GPIO12`（← ASDOUT）。

## 背光亮度

- 背光走 GPIO2 的 LEDC PWM，占空比即亮度（0~100%）
- **亮度存在 NVS 里**（命名空间 `agent_bl`，键 `duty`），开机自动恢复上次设定；
  没有记录就用 `BSP_BACKLIGHT_DEFAULT_DUTY`（60%）
- 由本地 Web 页的「屏幕亮度」滑块调整（`POST /api/backlight`，
  `duty=0..BSP_BACKLIGHT_DUTY_MAX`），`GET /api/status` 里的 `bl` 是当前值、
  `bl_max` 是当前上限
- **占空比上限 100%**（`BSP_BACKLIGHT_DUTY_MAX`）：R15 现在是 5.1Ω，
  限流由电阻决定，满占空比约 60mA，正好落在屏的 IF 规格（60~75mA）内。
  Web 端会拒绝超限请求，`bsp` 层还会再 clamp 一次当最后防线
- NVS 里的旧值（0Ω 短接时期存的低亮度）开机仍会照常恢复，
  觉得暗就在 Web 上拖滑块重新设一次
- **落盘有节流**：值没变不写；变了也最多 **5 秒**写一次。
  任务可以每秒改一次亮度 —— 原来那样就是每秒擦一次 flash，几周就能把这一小块写坏。
  代价是「改完亮度 5 秒内立刻断电」会丢掉这次改动

## 按键

BOOT 键（GPIO28，板上有 R16 10K 上拉，按下接地）**只做输入**：
原先短按循环背光档位的扫描任务已删除，亮度改由 Web 页控制，这个键留给后面的功能用。

## 依赖

只依赖 IDF 的 `driver`（gpio、i2c_master、ledc）与 `nvs_flash`，**不依赖任何上层组件**。

## 注意事项

- **曾用 0Ω 短接 R15，占空比被压到 15%** —— 短接后限流只剩背光 LED 自身的 I-V 曲线，
  峰值电流会冲到 150~300mA，平均电流 = 峰值 × 占空比，15% 对应约 30~45mA。
  代价：① 脉冲峰值高，长期用会伤背光 LED；② 这块板 3.3V 轨余量本来就紧，
  200~300mA 的脉冲负载会加剧掉压。**已换回 5.1Ω —— 平稳 60mA，占空比上限回到 100%。**
- 换完 R15 后 Q1 不再深度饱和，LEDK 会从 0V 升到 0.05~0.3V，属正常。
