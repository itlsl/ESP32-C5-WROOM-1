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

static const char *TAG = "audio";

static i2s_chan_handle_t s_tx_chan;
static i2s_chan_handle_t s_rx_chan;
static esp_codec_dev_handle_t s_codec;

/**
 * @brief 按原理图引脚创建 I2S 全双工通道（ESP32 侧是 I2S 主机，ES8311 是从机）。
 */
static esp_err_t i2s_channels_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 320;
    chan_cfg.auto_clear = true;

    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan), TAG, "创建 I2S 通道失败");

    i2s_std_gpio_config_t gpio_cfg = {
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
    };
    /* 全双工下两个通道共享时钟与引脚，只在接收通道上配置一次即可 */
    ESP_RETURN_ON_ERROR(i2s_channel_reconfig_std_gpio(s_rx_chan, &gpio_cfg), TAG, "配置 I2S 引脚失败");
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
            .pa_gain = 13.0, /* NS4150B 反馈网络 45.3K/10K */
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
        .channel = AUDIO_CHANNELS,
        .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0),
        .sample_rate = AUDIO_SAMPLE_RATE,
        .mclk_multiple = 256,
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

    /* 默认音量：输入 +30dB（小声麦需要增益），输出 0dB */
    esp_codec_dev_set_in_gain(s_codec, 30.0f);
    esp_codec_dev_set_out_vol(s_codec, 80);

    return ESP_OK;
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
    if (s_codec == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    int ret = esp_codec_dev_read(s_codec, buf, len);
    if (ret != ESP_CODEC_DEV_OK) {
        if (out_read) {
            *out_read = 0;
        }
        return ESP_FAIL;
    }
    if (out_read) {
        *out_read = len;
    }
    return ESP_OK;
}

esp_err_t audio_write(const uint8_t *buf, size_t len, size_t *out_written, uint32_t timeout_ms)
{
    (void)timeout_ms; /* esp_codec_dev 内部固定 1 秒超时 */
    if (s_codec == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    int ret = esp_codec_dev_write(s_codec, (void *)(buf), len);
    if (ret != ESP_CODEC_DEV_OK) {
        if (out_written) {
            *out_written = 0;
        }
        return ESP_FAIL;
    }
    if (out_written) {
        *out_written = len;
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
