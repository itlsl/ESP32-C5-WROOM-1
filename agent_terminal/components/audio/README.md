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

## 依赖

- `bsp`：I2C 总线句柄、引脚
- `esp_driver_i2s`：I2S 通道
- `espressif/esp_codec_dev`：ES8311 驱动（托管组件，版本 1.6.2）

## 踩过的坑

- **ES8311 的 I2C 地址要传 8 位地址**：`ES8311_CODEC_DEFAULT_ADDR` 是 0x30，
  托管组件内部会右移一位得到 7 位地址 0x18（ES8311 的真实 7 位地址）。
- **I2S 引脚只配一次**：全双工下 TX/RX 共享时钟与引脚，
  只在 RX 通道上调用 `i2s_channel_reconfig_std_gpio()`，两个通道都配会报错。
- **ESP-IDF v6.1 没有 `i2s_channel_config_std_gpio()`**，只有 `i2s_channel_reconfig_std_gpio()`。
- **单声道的帧格式要上板验**：STD 模式固定 2 个 slot，bclk = 32×采样率，
  ES8311 配 16bit 模式下是否只取左声道需要实测；若出现双倍速或噪声，
  改成 TDM 单 slot（total_slot=1，bclk=16×采样率）。
- **NS4150B 的 CTRL 极性**按「高电平工作」处理（原理图上有 100K 下拉，默认关断）；
  若上板无声，先把 `es8311_codec_cfg_t.pa_reverted` 改成 true 再试。
