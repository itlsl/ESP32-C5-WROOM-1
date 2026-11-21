# audio

音频通路：麦克风 → ES8311 → ESP32（采集），ESP32 → ES8311 → NS4150B → 喇叭（播放）。

## 职责

- 用 `espressif/esp_codec_dev` 托管组件驱动 ES8311（寄存器配置、PGA/ALC、音量曲线）
- 按原理图引脚创建 I2S 全双工通道（ESP32 是主机，ES8311 是从机）
- 控制 NS4150B 功放的使能脚
- 麦克风采集 / 扬声器播放的阻塞式读写

## 对外接口

```c
esp_err_t audio_init(void);
esp_err_t audio_set_enabled(bool enabled);
esp_err_t audio_read(uint8_t *buf, size_t len, size_t *out_read, uint32_t timeout_ms);
esp_err_t audio_write(const uint8_t *buf, size_t len, size_t *out_written, uint32_t timeout_ms);
esp_err_t audio_set_input_volume(int volume);   /* 0~100 → -30dB~+30dB */
esp_err_t audio_set_output_volume(int volume);  /* 0~100 */
```

采样格式固定为 **16kHz / 16bit / 单声道**（`AUDIO_SAMPLE_RATE` 等宏）。
I2S 侧是 **立体声帧**（ES8311 从机模式的硬性要求），单声道在软件里转换。

**麦克风通路状态（2026-11-21）**：硬件缺陷（FB3 把麦克风地接到 +3V3）已修复，
MICN 已接 GND。软件上 `codec_mode` 已从 `WORK_MODE_DAC` 改为 `WORK_MODE_BOTH`，
不再手动写 `REG0E=0x62` 给 ADC/PGA 断电；`audio_set_enabled()` 同时启停 TX/RX。

## 依赖

- `bsp`：I2C 总线句柄、引脚
- `esp_driver_i2s`：I2S 通道
- `espressif/esp_codec_dev`：ES8311 驱动（托管组件，版本 1.6.2）

## 踩过的坑

- **`gpio_get_level()` 读的是 GPIO 的「输入」寄存器，不是输出寄存器**。
  对配成 `GPIO_MODE_OUTPUT` 的脚，它恒返回 0 —— 用它判断「功放 CTRL 有没有拉高」
  会得到**假警报**（本项目就误判过一次，以为功放一直关断）。
  要读真实 pad 电平，必须把脚配成 `GPIO_MODE_INPUT_OUTPUT` 再读。
- **`i2s_new_channel()` 出来的通道还没进 STD 模式**，必须先 `i2s_channel_init_std_mode()`，
  否则后面调 `i2s_channel_reconfig_std_gpio()` 会报
  `i2s_channel_reconfig_std_gpio: This handle is not working in standard mode`（ESP_ERR_INVALID_ARG）。
  之前 `audio_init()` 的 panic 就是这个原因。正确顺序：
  `i2s_new_channel()` → `i2s_channel_init_std_mode(tx)` → `i2s_channel_init_std_mode(rx)`
  → `i2s_channel_reconfig_std_gpio()`（收发配置必须完全一致，驱动才会组成全双工）。
- **ES8311 做从机时恒定输出 I2S 标准格式（每帧左右两个 slot）**，
  所以 I2S 侧必须用 STD **立体声** 帧（16bit × 2 slot，BCLK = 32 × 采样率），
  不能用单声道帧 —— 帧宽对不上会全是噪声。
  对外的 `audio_read/audio_write` 仍是**单声道**语义，由本组件在软件里转换
  （写：复制到 L/R；读：取左声道）。
- **ES8311 的 ADC 数据在右声道**（实测：左声道恒为 0~1，右声道才是有效信号）。
  所以 `audio_read()` 不能固定取左声道 —— 现在会逐块比较左右峰值并带迟滞自动选道
  （差 4 倍才切换），静音段选错了进入有声段也能纠正。
- **ES8311 的 I2C 地址要传 8 位地址**：`ES8311_CODEC_DEFAULT_ADDR` 是 0x30，
  托管组件内部会右移一位得到 7 位地址 0x18（ES8311 的真实 7 位地址）。
- **ESP-IDF v6.1 没有 `i2s_channel_config_std_gpio()`**，只有 `i2s_channel_reconfig_std_gpio()`。
- **`hw_gain.pa_gain` 直接决定 DAC 数字音量，必须按本板实际增益填**。
  原来填 13.0，而本板 NS4150B 的实际增益是 `240k/Rin = 240k/100k = 2.4`（+7.6dB），
  多扣的 13dB 再叠加默认曲线把 vol=80 映射成 -10dB，输出电平比数据手册参考设计
  低约 20dB，人声完全埋在功放/电源噪声底里 → 「听不清」。现改为 `pa_gain = 0`
  且 `codec_dac_voltage = pa_voltage`（两项互相抵消 `20log10(dac/pa)`），
  使「输出音量 100」正好对应 DAC 寄存器 `0xBF = 0dB`。
- **板上的功放增益比数据手册参考设计低 10.5dB**：参考电路用 30K 接到 INP/INN，
  本板用 100K（R4/R5），`A_ID = 240k/Rin` 只有 2.4 而不是 8。
  想要参考设计的增益就得把 R4/R5 换成 30K（改板）。
- **千万不要把 `REG04(DAC_OSR)` 改成 `0x10`**（曾经以为是 bug，实测是坑）。
  esp_codec_dev 在 8k/16k 档写 `0x20`，而芯片默认和 ESP-ADF 都写 `0x10`，看起来像驱动 bug；
  但 2026-11-19 实测：按 ESP-ADF 改成 `0x10` 之后，**1kHz 正弦变成「波波」的敲门声、
  语音完全听不出**，改回 `0x20` 才恢复。手册的 OSR 公式 `OSR = dac_mclk ÷ LRCK ÷ 8`
  = `256 ÷ 8 = 32`，正好是 `0x20` —— 驱动是对的，ESP-ADF 的 `0x10` 只配它自己的时钟组合。
- **`REG44` 默认被驱动写成 `0x58`（`ADCDAT_SEL=5`，ASDOUT 右槽塞 DAC 数据），
  ESP-ADF 写 `0x08`（ADC+ADC）**。`0x58` 会让录音的右声道变成回放数据，这正是此前
  「ADC 左声道恒为 0、右声道才有信号」的原因。`audio_init()` 里显式写回 `0x08`
  （只影响录音通路，不影响播放）。
- **别在听音测试时开 hex dump**：64KB 录音在 115200 下要灌 128KB 文本、耗时十几秒，
  会把串口占满、拖慢其它任务。`main/app_main.c` 的 `SELFTEST_DUMP_PCM` 默认关。

## 板级自测手段（2026-11-19 加）

`audio.c` 里的 `AUDIO_I2S_TX_LOOPBACK_DIAG` 开关打开后，把 I2S 接收脚指向发送脚 GPIO23
（该脚本来就连在 ES8311 的 DSDIN 上），ESP32 就能把自己发出去的数据读回来。
配合 `main/app_main.c` 里的 hex dump，可以在**不接喇叭、不用示波器、不改硬件**的前提下，
用电脑客观分析「I2S TX → DSDIN」这一段数字链路。

2026-11-19 实测结论（16kHz/16bit 立体声）：

| 检查项 | 结果 |
|---|---|
| 1kHz 正弦峰值 | 8000（= 代码设定值） |
| 1kHz 正弦 RMS | 5657（= 8000/√2，正弦无失真） |
| 基频 Goertzel 幅度 | 1000Hz → 4000（= 8000/2），其余频点 0 |
| 语音段与 `voice_test.pcm` 源文件 | **最长连续 52KB 逐比特完全相同** |
| DC 偏置 | 0 |
| I2S / DMA 报错 | 无 |

第二个开关 `AUDIO_DIAG_CODEC_ECHO`（在 `audio.h`）把 `REG44` 的 `ADCDAT_SEL` 设成 6，
让 ASDOUT 直接输出 **DAC 实际收到的数字数据**，ESP32 从 GPIO12 读回来。
这一步验证的是「ES8311 内部的 I2S 接收 + 字长 + 位对齐」，是 ESP32 自己看不到的那一段。

2026-11-19 实测（阶段B 发恒定平台 0x1000 / 0x4000）：

| 发送 | 回读 | 结论 |
|---|---|---|
| `0x1000` | `0x1001` | 值 **+1 LSB**（误差 0.003%） |
| `0x4000` | `0x4001` | 同上 |

**结论：数字链路从 ESP32 一直到 ES8311 的 DAC 输入都完全正确，故障必然在模拟段
（ES8311 DAC → OUTP/OUTN → 耦合网络 → NS4150B → 喇叭）。**

同时 `audio_dump_regs()` 会把 ES8311 的全部寄存器打出来，可与托管组件 `es8311.c`
系数表以及 ESP-ADF 官方驱动逐位对账；功放 CTRL（GPIO5）实测 pad 电平 = 1，功放确实被使能。

## 硬件缺陷（需要改板，2026-11-18 定位，2026-11-19 修正）

1. ~~**SPK 电路的隔直电容 C17/C18 必须拆掉，喇叭直连 VoP/VON**~~ —— **这条结论是错的，已推翻。**
   按网表（`hardware/Netlist_Schematic1_2026-11-14.tel`）逐节点核对：
   `C17.1 = FPC1.2 = U3.5(VON)`、`C17.2 = GND`；`C18.2 = FPC1.1 = U3.8(VoP)`、`C18.1 = GND`。
   **C17/C18 是对地旁路电容，不在喇叭信号通路里**，与 NS4150B 数据手册 9.11 节
   「磁珠与电容」推荐接法（每个输出对地各挂 1nF）完全一致，**不要拆**。
   之前那句「16kHz 音频被衰减 74dB」是把它们当成串联隔直电容算出来的，
   而旁路电容不衰减喇叭上的差模音频。喇叭本来就是直连 VoP/VON 的（BTL 输出）。
2. **麦克风的地被接到了 +3V3**：ZTS6216 的 pin2/pin3（两个 GND 脚）经 FB3 接 **+3V3** 而不是 GND
   （网表 `'+3V3' ; ... FB3.1 ...` + `MICN ; ... FB3.2 MIC1.2 MIC1.3`）。
   后果：麦克风 VDD 与 GND 都是 3.3V，**两端 0V，麦克风完全不工作**；
   ES8311 的 MIC1N 节点被顶到 3.3V，ADC 输入过驱动。
   2026-11-19 实测印证：ADC 左右声道峰值恒为 1~2 LSB（等于浮空噪声），录不到任何声音。
   **正解：断开 FB3，把 MICN 节点接到 GND。**
   **2026-11-21：硬件已按此修复，麦克风通路开始启用。**
3. **3.3V 轨只有 500mA**（U4 = SY8089A1AAC 降压，USB VBUS 经 1.5A 保险丝供电），
   ESP32-C5 开 WiFi 就接近上限，音频/背光/继电器都叠在上面 → 必须外接电源。
