/**
 * @file audio.c
 * @brief 音频通路实现：ES8311 编解码器 + I2S 收发 + NS4150B 功放控制。
 *
 * 芯片由乐鑫托管组件 esp_codec_dev 驱动（ES8311 寄存器配置、ALC/PGA、音量曲线都在里面），
 * I2S 通道由本文件按原理图引脚创建。
 */
#include "audio.h"

#include "bsp.h"
#include "bsp_pins.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es8311_codec.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "audio";

static i2s_chan_handle_t s_tx_chan;
static i2s_chan_handle_t s_rx_chan;
static esp_codec_dev_handle_t s_codec;

/* ES8311 从机模式下恒定输出 I2S 标准格式：每帧左右两个 slot。
   所以 I2S 侧必须用立体声帧（16bit × 2 slot，BCLK = 32 × 采样率），
   单声道由软件在 audio_read/audio_write 里转换。 */
#define AUDIO_CODEC_CHANNELS 2
#define AUDIO_CODEC_CHANNEL_MASK 0x03 /* 左右两个 slot */

/* 单声道 ⇄ 立体声转换的分块大小（单位：单声道样本数） */
#define AUDIO_CHUNK_SAMPLES 256

static uint16_t s_tx_stereo[AUDIO_CHUNK_SAMPLES * AUDIO_CODEC_CHANNELS];
static uint16_t s_rx_stereo[AUDIO_CHUNK_SAMPLES * AUDIO_CODEC_CHANNELS];

/* ADC 有效声道：-1 未判定，0 左，1 右（ES8311 单通道 ADC 落在哪一槽不确定） */
static int s_rx_channel = -1;
static int s_rx_log_count;

/**
 * @brief 按原理图引脚创建 I2S 全双工通道（ESP32 侧是 I2S 主机，ES8311 是从机）。
 */
static esp_err_t i2s_channels_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    /* DMA 缓冲要够厚：播放时如果 TX 队列欠载，DAC 会收到断帧，输出变成噪声。
       6×320 帧（16bit 立体声）只有 40ms，欠载裕量太小，这里加到 16×320 ≈ 107ms。 */
    chan_cfg.dma_desc_num = 16;
    chan_cfg.dma_frame_num = 320;
    chan_cfg.auto_clear = true;

    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan), TAG, "创建 I2S 通道失败");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(AUDIO_BITS_PER_SAMPLE, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_PIN_I2S_MCLK,
            .bclk = BSP_PIN_I2S_BCLK,
            .ws = BSP_PIN_I2S_LRCLK,
            .dout = BSP_PIN_I2S_DOUT,
            .din = BSP_PIN_I2S_DIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    /* 收发两路的时钟/槽位配置必须完全一致，驱动才会把两个通道组成全双工。
       i2s_new_channel() 建出来的通道还没进 STD 模式，必须先 init_std_mode，
       否则后面的 reconfig_std_gpio 会报 "not working in standard mode"。 */
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_chan, &std_cfg), TAG, "TX 进入 STD 模式失败");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_chan, &std_cfg), TAG, "RX 进入 STD 模式失败");
    return ESP_OK;
}

/**
 * @brief 组装 ES8311 编解码器并打开到指定采样格式。
 */
static esp_err_t codec_init(void)
{
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = s_rx_chan,
        .tx_handle = s_tx_chan,
        .clk_src = I2S_CLK_SRC_DEFAULT,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (data_if == NULL) {
        ESP_LOGE(TAG, "创建 I2S 数据接口失败");
        return ESP_FAIL;
    }

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = 0,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = bsp_i2c_bus(),
        .clock_speed_hz = 100000,
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (ctrl_if == NULL) {
        ESP_LOGE(TAG, "创建 I2C 控制接口失败");
        return ESP_FAIL;
    }

    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();

    /* 官方初始化流程要求：先把数字部分按在复位态几毫秒，再开始配置。
       小智的 es8311_audio_codec.cc 也是这么做的（写 0x00 = 0x1F，延时 5ms）。 */
    uint8_t reset_value = 0x1F;
    ctrl_if->write_reg(ctrl_if, 0x00, 1, &reset_value, 1);
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_LOGI(TAG, "ES8311 软复位完成");

    es8311_codec_cfg_t es8311_cfg = {
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .pa_pin = BSP_PIN_AMP_CTRL,
        .pa_reverted = false, /* NS4150B 的 CTRL 高电平工作 */
        .master_mode = false, /* 时钟由 ESP32 提供，ES8311 做从机 */
        .use_mclk = true,     /* 原理图把 IO25 接到了 ES8311 的 MCLK */
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = {
            .pa_voltage = 5.0,
            .codec_dac_voltage = 3.3,
            .pa_gain = 13.0, /* 仅用于音量曲线换算，不是板上的反馈网络 */
        },
        .mclk_div = 0, /* 0 表示 MCLK = 256 × 采样率 */
    };
    const audio_codec_if_t *codec_if = es8311_codec_new(&es8311_cfg);
    if (codec_if == NULL) {
        ESP_LOGE(TAG, "创建 ES8311 接口失败");
        return ESP_FAIL;
    }

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
        .codec_if = codec_if,
        .data_if = data_if,
    };
    s_codec = esp_codec_dev_new(&dev_cfg);
    if (s_codec == NULL) {
        ESP_LOGE(TAG, "创建 codec 设备失败");
        return ESP_FAIL;
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = AUDIO_BITS_PER_SAMPLE,
        .channel = AUDIO_CODEC_CHANNELS,
        .channel_mask = AUDIO_CODEC_CHANNEL_MASK,
        .sample_rate = AUDIO_SAMPLE_RATE,
        .mclk_multiple = I2S_MCLK_MULTIPLE_256,
    };
    int ret = esp_codec_dev_open(s_codec, &fs);
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "打开 codec 失败 (%d)", ret);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "ES8311 打开成功，%d Hz / %d bit / %d 声道", fs.sample_rate, fs.bits_per_sample, fs.channel);
    return ESP_OK;
}

esp_err_t audio_init(void)
{
    ESP_LOGI(TAG, "音频通路初始化");

    ESP_RETURN_ON_ERROR(i2s_channels_init(), TAG, "I2S 初始化失败");
    ESP_RETURN_ON_ERROR(codec_init(), TAG, "ES8311 初始化失败");

    /* 默认音量：输入 +10dB（30dB 会让 ADC 直接打满 32767，录音里全是削顶），
       输出 80/100 */
    int gain_ret = esp_codec_dev_set_in_gain(s_codec, 10.0f);
    int vol_ret = esp_codec_dev_set_out_vol(s_codec, 80);
    ESP_LOGI(TAG, "音量设置：输入增益 +30dB 返回 %d，输出音量 80 返回 %d", gain_ret, vol_ret);

    return ESP_OK;
}

void audio_dump_regs(void)
{
    if (s_codec == NULL) {
        return;
    }
    ESP_LOGI(TAG, "ES8311 寄存器快照：");
    esp_codec_dev_dump_reg(s_codec);
}

esp_err_t audio_set_enabled(bool enabled)
{
    if (s_rx_chan == NULL || s_tx_chan == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_OK;
    if (enabled) {
        ret = i2s_channel_enable(s_tx_chan);
        if (ret == ESP_OK) {
            ret = i2s_channel_enable(s_rx_chan);
        }
    } else {
        ret = i2s_channel_disable(s_rx_chan);
        if (ret == ESP_OK) {
            ret = i2s_channel_disable(s_tx_chan);
        }
    }
    ESP_LOGI(TAG, "音频通路 -> %s", enabled ? "开" : "关");
    return ret;
}

esp_err_t audio_read(uint8_t *buf, size_t len, size_t *out_read, uint32_t timeout_ms)
{
    (void)timeout_ms; /* esp_codec_dev 内部固定 1 秒超时 */
    if (s_codec == NULL || buf == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len % AUDIO_SAMPLE_BYTES != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t done = 0;
    while (done < len) {
        size_t samples = (len - done) / AUDIO_SAMPLE_BYTES;
        if (samples > AUDIO_CHUNK_SAMPLES) {
            samples = AUDIO_CHUNK_SAMPLES;
        }
        size_t stereo_bytes = samples * AUDIO_SAMPLE_BYTES * AUDIO_CODEC_CHANNELS;
        int ret = esp_codec_dev_read(s_codec, s_rx_stereo, (int)stereo_bytes);
        if (ret != ESP_CODEC_DEV_OK) {
            if (out_read) {
                *out_read = done;
            }
            return ESP_FAIL;
        }

        const int16_t *src = (const int16_t *)s_rx_stereo;

        /* ES8311 是单通道 ADC，语音落在左槽还是右槽不确定。
           逐块比较两路峰值并带迟滞地切换（差 4 倍才换），
           这样在静音段选错了、进入有声段也能自动纠正。 */
        int32_t peak[2] = {0, 0};
        for (size_t i = 0; i < samples; i++) {
            for (int c = 0; c < AUDIO_CODEC_CHANNELS; c++) {
                int32_t v = src[i * AUDIO_CODEC_CHANNELS + c];
                if (v < 0) {
                    v = -v;
                }
                if (v > peak[c]) {
                    peak[c] = v;
                }
            }
        }
        if (s_rx_channel < 0) {
            s_rx_channel = (peak[1] > peak[0]) ? 1 : 0;
            ESP_LOGI(TAG, "ADC 声道初选=%s（左峰 %ld 右峰 %ld）",
                     s_rx_channel == 0 ? "左" : "右", (long)peak[0], (long)peak[1]);
        } else if (peak[1 - s_rx_channel] > peak[s_rx_channel] * 4) {
            s_rx_channel = 1 - s_rx_channel;
            ESP_LOGI(TAG, "ADC 声道切换到%s（左峰 %ld 右峰 %ld）",
                     s_rx_channel == 0 ? "左" : "右", (long)peak[0], (long)peak[1]);
        }
        s_rx_log_count++;
        if (s_rx_log_count >= 50) { /* 每秒一次 */
            s_rx_log_count = 0;
            ESP_LOGI(TAG, "ADC 左右峰值：左 %ld 右 %ld（取用%s）",
                     (long)peak[0], (long)peak[1], s_rx_channel == 0 ? "左" : "右");
        }

        int16_t *dst = (int16_t *)(buf + done);
        for (size_t i = 0; i < samples; i++) {
            dst[i] = src[i * AUDIO_CODEC_CHANNELS + s_rx_channel];
        }
        done += samples * AUDIO_SAMPLE_BYTES;
    }

    if (out_read) {
        *out_read = done;
    }
    return ESP_OK;
}

esp_err_t audio_write(const uint8_t *buf, size_t len, size_t *out_written, uint32_t timeout_ms)
{
    (void)timeout_ms; /* esp_codec_dev 内部固定 1 秒超时 */
    if (s_codec == NULL || buf == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len % AUDIO_SAMPLE_BYTES != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t done = 0;
    while (done < len) {
        size_t samples = (len - done) / AUDIO_SAMPLE_BYTES;
        if (samples > AUDIO_CHUNK_SAMPLES) {
            samples = AUDIO_CHUNK_SAMPLES;
        }
        /* 单声道复制到左右两个 slot */
        const int16_t *src = (const int16_t *)(buf + done);
        for (size_t i = 0; i < samples; i++) {
            s_tx_stereo[i * AUDIO_CODEC_CHANNELS] = src[i];
            s_tx_stereo[i * AUDIO_CODEC_CHANNELS + 1] = src[i];
        }
        size_t stereo_bytes = samples * AUDIO_SAMPLE_BYTES * AUDIO_CODEC_CHANNELS;
        int ret = esp_codec_dev_write(s_codec, s_tx_stereo, (int)stereo_bytes);
        if (ret != ESP_CODEC_DEV_OK) {
            if (out_written) {
                *out_written = done;
            }
            return ESP_FAIL;
        }
        done += samples * AUDIO_SAMPLE_BYTES;
    }

    if (out_written) {
        *out_written = done;
    }
    return ESP_OK;
}

esp_err_t audio_play_pcm16_mono(const uint8_t *pcm, size_t bytes)
{
    if (pcm == NULL || bytes == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (bytes % AUDIO_SAMPLE_BYTES != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 分块写，避免一次性占用大缓冲 */
    const size_t chunk = AUDIO_CHUNK_SAMPLES * AUDIO_SAMPLE_BYTES;
    size_t done = 0;
    while (done < bytes) {
        size_t n = bytes - done;
        if (n > chunk) {
            n = chunk;
        }
        size_t written = 0;
        esp_err_t ret = audio_write(pcm + done, n, &written, 1000);
        if (ret != ESP_OK) {
            return ret;
        }
        done += written;
        if (written == 0) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

esp_err_t audio_set_input_volume(int volume)
{
    if (s_codec == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* 0~100 映射到 -30dB~+30dB */
    float db = (float)(volume - 50) * 0.6f;
    return esp_codec_dev_set_in_gain(s_codec, db) == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t audio_set_output_volume(int volume)
{
    if (s_codec == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_codec_dev_set_out_vol(s_codec, volume) == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}
