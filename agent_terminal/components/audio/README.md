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

## 依赖

- `bsp`：I2C 总线句柄、引脚
- `esp_driver_i2s`：I2S 通道
- `espressif/esp_codec_dev`：ES8311 驱动（托管组件，版本 1.6.2）

## 踩过的坑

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
- **NS4150B 的 CTRL 极性**按「高电平工作」处理（原理图上有 100K 下拉，默认关断）；
  若上板无声，先把 `es8311_codec_cfg_t.pa_reverted` 改成 true 再试。
- **`hw_gain.pa_gain` 只是音量曲线换算用的数字**，不是板上的反馈网络
  （板上的 R9/R10 45.3K/10K 是 3.3V 降压的反馈分压，跟功放无关）。

## 硬件缺陷（需要改板，2026-11-18 定位）

1. **SPK 电路的隔直电容 C17/C18 必须拆掉，喇叭直连 VoP/VON**：NS4150B 是
   **filterless（无滤波器）D 类功放**（数据手册：调制频率约 400kHz，输出是 ±5V 的 PWM 方波，
   **喇叭本来就该直接接输出，不需要任何串联电容**）。但板上串了 C17/C18，
   而串联电容的取舍是死结 —— 输出级每个周期都要给电容充放电，
   **平均电流 I = C × f × V**：
   | C | I = C·f·V（f=400kHz, V=5V） | 后果 |
   |---|---|---|
   | 1nF（原始板值） | 2 mA | 功放正常，但 16kHz 音频被衰减 **74dB**（\|Zc\|=9.9kΩ vs 4Ω 喇叭），只剩方波边沿灌进喇叭 → **「很沙哑，根本听不清说了什么」** |
   | 1µF | **2 A** | 远超 NS4150B 的过流保护阈值 → **功放进 hiccup 保护 → 完全没声**，同时断续的 PWM 串扰进麦克风 → 录音是饱和方波 |
   | 拆掉 / 0Ω | 0 | 喇叭直连输出，功放正常带 4Ω，音频完整通过 ✅ |

   **正解：拆掉 C17/C18（或换 0Ω），让喇叭直接接 VoP/VON。**
   ⚠️ 别动 **C16**：那是 1µF，接在 NS4150B 的 2 脚 Bypass（内部共模旁路）上，
   数据手册明确要求必须装 1µF 到地，拆了会偏置漂移、输出失调甚至自激。
   （想更干净可给每个输出串 10~22µH 电感做低通，但那是加分项。）
2. **麦克风的地被接到了 +3V3**：ZTS6216 的 pin2/pin3（两个 GND 脚）经 FB3 接 **+3V3** 而不是 GND。
   后果：麦克风两端 0V 完全不工作；ES8311 的 MIC1N 输入被顶到 3.3V，
   ADC 输入过驱动 → 输出恒定饱和（实测录音是一段削顶方波，静音时恒为 1，
   与原声互相关只有 0.003）。
   **正解：断开 FB3，把 MICN 节点接到 GND。**
3. **3.3V 轨只有 500mA**（U4 = SY8089A1AAC 降压，USB VBUS 经 1.5A 保险丝供电），
   ESP32-C5 开 WiFi 就接近上限，音频/背光/继电器都叠在上面 → 必须外接电源。
