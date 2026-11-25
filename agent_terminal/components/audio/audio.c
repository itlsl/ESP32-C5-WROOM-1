/**
 * @file audio.c
 * @brief 音频通路实现：ES8311 编解码器 + I2S 收发 + NS4150B 功放控制。
 *
 * 芯片由乐鑫托管组件 esp_codec_dev 驱动（ES8311 寄存器配置、ALC/PGA、音量曲线都在里面），
 * I2S 通道由本文件按原理图引脚创建。
 */
#include "audio.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "bsp.h"
#include "bsp_pins.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es8311_codec.h"
#include "esp_log.h"
#include "esp_timer.h"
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

/* I2S 数字链路自测开关（诊断用，默认关闭）。
 *
 * 打开后把 I2S 接收脚指向发送脚 GPIO23 —— GPIO23 本来就接在 ES8311 的 DSDIN 上，
 * ESP32 的 TX 把它当输出驱动、RX 把同一个脚当输入读回，于是「I2S TX → DSDIN →
 * ES8311」这一段数字链路的数据被 ESP32 自己收到，可以直接 hex dump 到电脑上做
 * 客观分析（频率/幅度/位序/帧结构），不需要喇叭、不需要示波器、不改任何硬件。
 *
 * 2026-11-21 用它做 ESP32 侧 I2S 通路的自检：TX→RX 直连时读回必须与发送
 * 逐比特相同；若不同则问题在 ESP32 的 I2S/DMA 侧，与 ES8311 无关。
 * 正常收麦时必须接回 GPIO12（ES8311 的 ASDOUT）。 */
#define AUDIO_I2S_TX_LOOPBACK_DIAG 0

static uint16_t s_tx_stereo[AUDIO_CHUNK_SAMPLES * AUDIO_CODEC_CHANNELS];
static uint16_t s_rx_stereo[AUDIO_CHUNK_SAMPLES * AUDIO_CODEC_CHANNELS];

/* ADC 有效声道：-1 未判定，0 左，1 右（ES8311 单通道 ADC 落在哪一槽不确定） */
static int s_rx_channel = -1;
static int s_rx_log_count;

/**
 * @brief 按原理图引脚创建 I2S 收发通道（ESP32 是 I2S 主机，ES8311 是从机）。
 *
 * TX 送 DAC、RX 收 ADC，两者共用 I2S_NUM_0 的时钟。注意 `esp_codec_dev_open()`
 * 会先配 TX 时钟再配 RX 时钟；若 RX 在 slave 模式下那次 `reconfig_std_clock`
 * 把共享的时钟寄存器重写，可能冲掉 TX 的分频（历史上出现过「DAC 只锁存极少数
 * 样本」）。本工程收发都按 master 配置，若播放/录音异常优先检查这里。
 */
static esp_err_t i2s_channels_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    /* DMA 缓冲要够厚：播放时如果 TX 队列欠载，DAC 会收到断帧，输出变成噪声。
       16 个描述符 × 320 帧（16bit 立体声）≈ 320ms。 */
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
#if AUDIO_I2S_TX_LOOPBACK_DIAG
            .din = BSP_PIN_I2S_DOUT, /* 自测：接收脚接回发送脚 */
#else
            .din = BSP_PIN_I2S_DIN,
#endif
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    /* i2s_new_channel() 建出来的通道还没进 STD 模式，必须先 init_std_mode，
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
        /* 录音与播放同时开启。麦克风地线（FB3→+3V3）已在硬件上修复（MICN 接 GND），
           ADC 前级不再过驱动 VMID，可以正常采集。 */
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .pa_pin = BSP_PIN_AMP_CTRL,
        .pa_reverted = false, /* NS4150B 的 CTRL 高电平工作 */
        .master_mode = false, /* 时钟由 ESP32 提供，ES8311 做从机 */
        /* 主时钟取自 MCLK 引脚（原理图 IO25 → ES8311 pin2 MCLK）。
           从机模式下 ES8311 自动检测 MCLK/LRCK 比例（User Guide 8.7）。
           团队记录的 16kHz/256Fs/从机 参考寄存器值是 REG01=0x3f、REG02=0x00，
           正对应本配置（use_mclk=true 时驱动写 REG01=0x3f）。
           2026-11-21 曾试过 use_mclk=false（REG01=0xbf、REG02=0x18），
           此时 DAC 数据回环读回的是常数而非发送值，故改回 true。 */
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = {
            /* 音量曲线换算用的「系统增益」，不是板上的反馈网络。
               本板 NS4150B 的实际增益 = 240k/Rin = 240k/100k = 2.4（+7.6dB），
               原来填 pa_gain=13.0 会让 DAC 数字音量白白多扣 13dB，
               再叠加默认曲线把 vol=80 映射成 -10dB，输出电平比数据手册参考设计低约 20dB，
               人声完全埋在功放/电源噪声底里 → 「听不清」。
               现在 pa_gain=0，且把 codec_dac_voltage 也设成 pa_voltage（两项互相抵消
               20log10(dac/pa) 这一项），让「输出音量 100」正好对应 DAC 寄存器 0xBF = 0dB，
               音量刻度与实际电平一一对应。 */
            .pa_voltage = 5.0,
            .codec_dac_voltage = 5.0,
            .pa_gain = 0.0,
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

#if AUDIO_DIAG_CODEC_ECHO
    /* ADCDAT_SEL=6：ASDOUT 输出 DACL+DACR，即 DAC 实际收到的数字数据。
       默认驱动写的是 0x58(ADCDAT_SEL=5)，会盖掉，所以这里必须写在 open 之后。 */
    esp_codec_dev_write_reg(s_codec, 0x44, 0x68);
    ESP_LOGW(TAG, "诊断：REG44=0x68（ADCDAT_SEL=6，ASDOUT 回读 DAC 数据）");
#else
    /* REG44 默认被驱动写成 0x58(ADCDAT_SEL=5，ASDOUT 右槽塞 DAC 数据)，
     * ESP-ADF 写 0x08(ADC+ADC)。0x58 会让录音的右声道变成回放数据，
     * 这也解释了之前「ADC 左声道恒为 0、右声道才有信号」的怪现象。
     *
     * ⚠️ 不要改 REG04(DAC_OSR)。esp_codec_dev 在 8k/16k 档写 0x20，
     * 与芯片默认/ESP-ADF 的 0x10 不同，看起来像 bug；但 2026-11-19 实测按
     * ESP-ADF 改成 0x10 后，1kHz 正弦变成「波波」的敲门声、语音完全听不出，
     * 改回 0x20 才恢复正常。手册的 OSR 公式 OSR = dac_mclk÷LRCK÷8
     * = 256÷8 = 32，正好是 0x20 —— 驱动的 0x20 是对的，ESP-ADF 的 0x10
     * 只适用于它自己的时钟组合。 */
    esp_codec_dev_write_reg(s_codec, 0x44, 0x08);
    ESP_LOGI(TAG, "REG44 已按 ESP-ADF 改为 0x08（修录音右声道）");

    /* REG0E 保持驱动默认（PGA/ADC 调制器上电）。不再像硬件修复前那样写 0x62 断电。 */

    /* REG0D 的 VMIDSEL[1:0]（User Guide 9.2）：
     *   00=掉电  01=VMID 正常速度充电启动  10=VMID 正常工作  11=快速充电启动
     * 驱动写的是 0x01（充电态），基准缓冲不是稳态 → DC 表量着 1.66V 正常，
     * 实际一直在抖 -> DAC 输入全 0 也会输出很大声的沙沙。
     * 改成 0x02 = VMIDSEL 正常工作档。 */
    esp_codec_dev_write_reg(s_codec, 0x0D, 0x02);
    ESP_LOGI(TAG, "REG0D=0x02：VMIDSEL 切到 normal vmid operation（原来是充电态）");
#endif

    return ESP_OK;
}

esp_err_t audio_init(void)
{
    ESP_LOGI(TAG, "音频通路初始化");

    ESP_RETURN_ON_ERROR(i2s_channels_init(), TAG, "I2S 初始化失败");
    ESP_RETURN_ON_ERROR(codec_init(), TAG, "ES8311 初始化失败");

    /* 输入增益分两处，别混淆：
       - REG14[3:0] PGAGAIN = 模拟 PGA（0~45dB），驱动在 open 时已写 0x1A
         （LINSEL=01 选 MIC1P-MIC1N，PGAGAIN=1010 即 30dB）—— 这才是麦克风前级的主增益。
       - REG16[2:0] ADC_SCALE = ADC 内部数字增益（0/6/12/18/24/30/36/42dB），
         由 esp_codec_dev_set_in_gain() 写入。
       两者叠加超过 60dB 会让正常说话直接削顶，所以这里 ADC_SCALE 取 0dB，
       模拟 PGA 保留 30dB。
       2026-11-21 实测：把模拟 PGA 拉到 45dB + ADC_SCALE 30dB + ADC_VOLUME +32dB
       （合计 107dB）后，读回仍是 48000 个样本里 47999 个恒为 1（+1LSB 偏移），
       过零率 0 —— 说明 MIC1P/MIC1N 差分电压为 0，模拟端根本没有信号，
       与增益无关。 */
    int gain_ret = esp_codec_dev_set_in_gain(s_codec, 12.0f);
    int vol_ret = esp_codec_dev_set_out_vol(s_codec, AUDIO_DEFAULT_OUT_VOL);
    ESP_LOGI(TAG, "音量设置：ADC_SCALE +%.1f dB 返回 %d，输出音量 %d 返回 %d",
             12.0f, gain_ret, AUDIO_DEFAULT_OUT_VOL, vol_ret);

    /* 功放使能：NS4150B 的 CTRL 高电平=工作（板上 R6 100K 下拉为默认关断）。
       不完全依赖 codec 驱动去拉这个脚 —— 这里显式配置并拉高，
       并且配成「输入输出」模式：gpio_get_level() 读的是 GPIO 的**输入**寄存器，
       纯输出模式下它恒为 0，只有打开输入通路才能读到真实 pad 电平。 */
    gpio_config_t pa_io = {
        .pin_bit_mask = BIT64(BSP_PIN_AMP_CTRL),
        .mode = GPIO_MODE_INPUT_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&pa_io));
    if (gpio_get_level(BSP_PIN_AMP_CTRL) == 0) {
        ESP_LOGW(TAG, "功放 CTRL 初始为低电平（功放处于关断），强制拉高");
    }
    gpio_set_level(BSP_PIN_AMP_CTRL, 1);
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_LOGI(TAG, "功放 CTRL(GPIO%d) pad 电平=%d（1=工作，0=关断）",
             BSP_PIN_AMP_CTRL, gpio_get_level(BSP_PIN_AMP_CTRL));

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
    if (s_tx_chan == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret_tx = enabled ? i2s_channel_enable(s_tx_chan) : i2s_channel_disable(s_tx_chan);
    esp_err_t ret_rx = ESP_OK;
    if (s_rx_chan != NULL) {
        ret_rx = enabled ? i2s_channel_enable(s_rx_chan) : i2s_channel_disable(s_rx_chan);
    }
    ESP_LOGI(TAG, "音频通路 -> %s", enabled ? "开" : "关");
    return (ret_tx != ESP_OK) ? ret_tx : ret_rx;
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

/**
 * @brief 回声自检：发全 0 数据，把 DAC 实际收到的内容从 ASDOUT 读回来做统计。
 *
 * 判据：DAC 收到的是 0 → 回读应当几乎全 0（只有 1~2 LSB 噪声）。
 *       回读出现大量非 0 值 → codec 的 DSDIN 上传进来的是乱码。
 */
esp_err_t audio_diag_echo_zero(void)
{
    if (s_codec == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* ADCDAT_SEL=6：ASDOUT 输出 DACL+DACR，即 DAC 收到的数据 */
    esp_codec_dev_write_reg(s_codec, 0x44, 0x68);

    enum { N_SAMP = 512 };
    static int16_t zeros[N_SAMP];
    static uint8_t rx[N_SAMP * 4];
    memset(zeros, 0, sizeof(zeros));

    /* 先灌几块 0，让管线和 DMA 里都是 0 */
    for (int k = 0; k < 8; k++) {
        audio_write((const uint8_t *)zeros, sizeof(zeros), NULL, 1000);
    }
    memset(rx, 0, sizeof(rx));
    int ret = esp_codec_dev_read(s_codec, rx, sizeof(rx));
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "回声自检：读回失败 %d", ret);
        esp_codec_dev_write_reg(s_codec, 0x44, 0x08);
        return ESP_FAIL;
    }

    const int16_t *v = (const int16_t *)rx;
    const int n = (int)(sizeof(rx) / sizeof(int16_t));
    int nonzero = 0, vmin = 0, vmax = 0;
    int64_t sumsq = 0;
    for (int i = 0; i < n; i++) {
        if (v[i]) {
            nonzero++;
        }
        if (v[i] < vmin) {
            vmin = v[i];
        }
        if (v[i] > vmax) {
            vmax = v[i];
        }
        sumsq += (int64_t)v[i] * v[i];
    }
    ESP_LOGW(TAG, "回声自检(发全0)：%d 个样本中非0 = %d (%.1f%%)，min=%d max=%d rms=%d",
             n, nonzero, 100.0 * nonzero / n, vmin, vmax,
             (int)sqrt((double)(sumsq / n)));

    /* 恢复默认（ADC+ADC），避免影响录音通路 */
    esp_codec_dev_write_reg(s_codec, 0x44, 0x08);
    return ESP_OK;
}

esp_err_t audio_set_output_mute(bool mute)
{
    if (s_codec == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_codec_dev_set_out_mute(s_codec, mute) == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

/* ==========================================================================
 * 麦克风通路对照诊断（2026-11-25）
 *
 * ── 第一轮实测已经排除掉的 ──────────────────────────────────────────────
 * ① ALC / 自动静音 / 噪声门不是元凶：REG18=0x00、REG19=0x00、REG1A=0x00，
 *    这三项上电默认就是关的，F5 开关对比读数一模一样。
 * ② 模拟前端（PGA / LINSEL）不是元凶：PGAGAIN 扫 11 档、LINSEL 扫 4 档，
 *    输出纹丝不动（恒定 +1 / -2），连 1 LSB 的变化都没有。
 * ③ 位宽与帧格式是对的：REG09=REG0A=0x0C → WL=3(16bit)、FMT=0(I2S)，
 *    MCLK/BCLK/LRCK 使能位全开；读到的 +1/-2 恰好互为反码，
 *    说明 ASDOUT 送上来的就是一个 32 位周期 0x0001_FFFE。
 *
 * ── 剩下的可能 ──────────────────────────────────────────────────────────
 * A. ESP32 的 I2S RX 侧不对（引脚/采样点/DMA/声道顺序）
 * B. ES8311 内部时钟没对上（MCLK/LRCK 比例不在 256/384/512/768/1024 内，
 *    则 ADC 的采样时钟错，输出恒定；而 DAC 数字直通不依赖它，所以旧回环测不出来）
 * C. REG44 的 ADCDAT_SEL 编码与 Linux 表格不一致（导致我们一直没取到真 ADC 数据）
 *
 * F6~F10 就是为了把这三条一次分开。
 * ========================================================================== */

/* ES8311 寄存器与位定义（位定义以 Linux 内核驱动 sound/soc/codecs/es8311.h 为准） */
#define ES8311_REG_CLKMGR1   0x01 /* MCLK_SEL[7] MCLK_ON[5] BCLK_ON[4] CLKADC_ON[3] ... */
#define ES8311_REG_CLKMGR2   0x02 /* DIV_PRE[7:5] MULT_PRE[4:3] */
#define ES8311_REG_SDPIN     0x09 /* 串行数据输入格式 */
#define ES8311_REG_SDPOUT    0x0A /* 串行数据输出格式 */
#define ES8311_REG_SYS10     0x14 /* DMIC_ON[6] / LINSEL[5:4] / PGAGAIN[3:0] */
#define ES8311_REG_ADC3      0x17 /* ADC 数字音量[7:0] */
#define ES8311_REG_ADC4      0x18 /* ALC_EN[7] / AUTOMUTE_EN[6] / ALC_WINSIZE[3:0] */
#define ES8311_REG_ADC6      0x1A /* AUTOMUTE_WS[7:4] / 噪声门限 NG[3:0] */
#define ES8311_REG_GPIO      0x44 /* ADC2DAC_SEL[7] / ADCDAT_SEL[6:4] */

#define ES8311_ALC_EN_BIT      0x80 /* REG18 bit7：ALC 总开关 */
#define ES8311_AUTOMUTE_EN_BIT 0x40 /* REG18 bit6：自动静音开关 */
#define ES8311_NOISE_GATE_MASK 0x0F /* REG1A bit[3:0]：噪声门限 */
#define ES8311_ADCDAT_SEL_SHIFT 4   /* REG44 bit[6:4] */
#define ES8311_LINSEL_SHIFT    4     /* REG14 bit[5:4] */
#define ES8311_PGAGAIN_MAX     0x0A  /* REG14 bit[3:0] 的最大值 */
#define ES8311_DEFAULT_LINSEL  1     /* MIC1P-MIC1N 差分 */
#define ES8311_DEFAULT_PGAGAIN 0x0A  /* 托管组件上电写的值（REG14=0x1A） */
#define ES8311_DEFAULT_REG14   ((ES8311_DEFAULT_LINSEL << ES8311_LINSEL_SHIFT) | \
                                 ES8311_DEFAULT_PGAGAIN)

/* 诊断参数 */
#define DIAG_CAPTURE_PAIRS 8000 /* 每次采集 8000 对立体声帧 = 0.5 秒 */
#define DIAG_FLUSH_MS      300  /* 换配置后丢弃 DMA 环里旧数据的时长 */
#define DIAG_TONE_PEAK     800  /* F2 对照正弦峰值：远高于噪声底，又小到不会从喇叭漏回麦克风 */
#define DIAG_TONE_HZ       1000
#define DIAG_HIST_BINS     17   /* 直方图桶数：|v| = 0,1,2-3,4-7,... */
#define DIAG_RAMP_LEN      2048 /* 斜坡周期（样本数） */
#define DIAG_RAMP_STEP     16   /* 斜坡每样本增量 */

/* 诊断用的原始立体声缓冲：能同时看到 ASDOUT 两个槽的内容 */
static int16_t s_diag_rx[AUDIO_CHUNK_SAMPLES * AUDIO_CODEC_CHANNELS];

/* 1kHz 正弦查找表（256 点） */
static int16_t s_tone_table[256];
static bool s_tone_ready;

/* ALC / 自动静音 / 噪声门的原始寄存器值，用于恢复 */
static int s_r18_saved;
static int s_r1a_saved;
static bool s_auto_saved;

/**
 * @brief 直接读 N 对立体声样本到 s_diag_rx（不做声道选择）。
 */
static esp_err_t audio_read_raw(int pairs)
{
    if (pairs > AUDIO_CHUNK_SAMPLES) {
        pairs = AUDIO_CHUNK_SAMPLES;
    }
    int ret = esp_codec_dev_read(s_codec, s_diag_rx,
                                 pairs * AUDIO_CODEC_CHANNELS * (int)sizeof(int16_t));
    return ret == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

/**
 * @brief 把 I2S 接收脚切到指定 GPIO（运行时切换，用于定位问题在哪一侧）。
 *
 * GPIO12 = ES8311 的 ASDOUT（真实通路）；GPIO23 = ESP32 自己的 TX 输出脚（自环对照）。
 */
static void diag_set_rx_pin(gpio_num_t pin)
{
    i2s_std_gpio_config_t gpio_cfg = {
        .mclk = BSP_PIN_I2S_MCLK,
        .bclk = BSP_PIN_I2S_BCLK,
        .ws = BSP_PIN_I2S_LRCLK,
        .dout = BSP_PIN_I2S_DOUT,
        .din = pin,
        .invert_flags = {
            .mclk_inv = false,
            .bclk_inv = false,
            .ws_inv = false,
        },
    };
    /* reconfig 要求通道先处于 disabled 状态，否则返回 ESP_ERR_INVALID_STATE。 */
    esp_err_t ret = i2s_channel_disable(s_rx_chan);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "[诊断] 禁用 RX 通道失败：%s", esp_err_to_name(ret));
    }
    ret = i2s_channel_reconfig_std_gpio(s_rx_chan, &gpio_cfg);
    if (ret == ESP_OK) {
        ret = i2s_channel_enable(s_rx_chan);
    }
    ESP_LOGW(TAG, "[诊断] RX 输入脚切到 GPIO%d：%s", (int)pin,
             ret == ESP_OK ? "成功" : esp_err_to_name(ret));
}

/**
 * @brief 丢弃 I2S RX 的 DMA 环里残留的旧数据。
 *
 * 每次改完 codec 配置必须先冲一次，否则量到的是配置切换之前的样本。
 */
static void diag_flush_rx(int ms)
{
    int pairs = (AUDIO_SAMPLE_RATE / 1000) * ms; /* 16kHz → 16 对/ms */
    while (pairs > 0) {
        int n = pairs > AUDIO_CHUNK_SAMPLES ? AUDIO_CHUNK_SAMPLES : pairs;
        if (audio_read_raw(n) != ESP_OK) {
            return;
        }
        pairs -= n;
    }
}

/**
 * @brief 生成 1kHz 正弦查找表。
 */
static void diag_tone_init(void)
{
    if (s_tone_ready) {
        return;
    }
    for (int i = 0; i < 256; i++) {
        double a = 2.0 * 3.14159265358979 * i / 256.0;
        s_tone_table[i] = (int16_t)(DIAG_TONE_PEAK * sin(a));
    }
    s_tone_ready = true;
}

/**
 * @brief 往 s_tx_stereo 填一段 1kHz 正弦（左右槽同值）。
 *
 * 相位步进 = 采样率/频率 = 16，正好一个周期 16 个样本。
 */
static void diag_fill_tone(uint16_t *stereo, int pairs, int *phase)
{
    for (int i = 0; i < pairs; i++) {
        uint16_t v = (uint16_t)s_tone_table[*phase];
        stereo[i * 2] = v;
        stereo[i * 2 + 1] = v;
        *phase = (*phase + (AUDIO_SAMPLE_RATE / DIAG_TONE_HZ)) & 0xFF;
    }
}

/**
 * @brief 往 s_tx_stereo 填一段可自校验的斜坡（左右槽同值）。
 *
 * 第 i 个样本 = i*16，周期 2048 样本。相邻样本差值恒为 +16（回绕处除外），
 * 所以「读回值是否逐比特等于发送值」是一个没有歧义的判据。
 */
static void diag_fill_ramp(uint16_t *stereo, int pairs, int *phase)
{
    for (int i = 0; i < pairs; i++) {
        uint16_t v = (uint16_t)(((*phase + i) % DIAG_RAMP_LEN) * DIAG_RAMP_STEP);
        stereo[i * 2] = v;
        stereo[i * 2 + 1] = v;
    }
    *phase = (*phase + pairs) % DIAG_RAMP_LEN;
}

/**
 * @brief 一段采集的统计量（左右两槽各一份）。
 */
typedef struct {
    int32_t peak[2];
    int64_t sum[2];
    int64_t sumsq[2];
    uint32_t zc[2];
    int16_t prev[2];
    int32_t hist[2][DIAG_HIST_BINS];
    int distinct[2]; /* 第一块里出现过的不同取值个数，-1 = 还没算 */
    int pairs;
} diag_stat_t;

static void diag_stat_init(diag_stat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->distinct[0] = -1;
    st->distinct[1] = -1;
}

/**
 * @brief 把一段立体声数据并进统计量。
 */
static void diag_stat_add(diag_stat_t *st, const int16_t *stereo, int pairs)
{
    for (int c = 0; c < 2; c++) {
        for (int i = 0; i < pairs; i++) {
            int32_t v = stereo[i * 2 + c];
            int32_t mag = (v < 0) ? -v : v;
            if (mag > st->peak[c]) {
                st->peak[c] = mag;
            }
            st->sum[c] += v;
            st->sumsq[c] += (int64_t)v * v;
            if (st->pairs + i > 0 && ((st->prev[c] < 0) != (v < 0))) {
                st->zc[c]++;
            }
            st->prev[c] = (int16_t)v;

            /* 对数分桶：|v| = 0, 1, 2~3, 4~7, ... */
            int b = 0;
            while (mag > 0 && b < DIAG_HIST_BINS - 1) {
                mag >>= 1;
                b++;
            }
            st->hist[c][b]++;
        }
    }
    st->pairs += pairs;
}

/**
 * @brief 统计前若干个样本里出现了多少个不同的取值。
 *
 * 这是区分「ADC 输出是常量」和「有信号但很小」的关键：
 * 只有 1 个取值 → 采集通路根本没在采样；多个取值 → 通路在工作。
 */
static int diag_count_distinct(const int16_t *stereo, int pairs, int slot)
{
    int limit = pairs < 256 ? pairs : 256;
    int distinct = 0;
    for (int i = 0; i < limit; i++) {
        int dup = 0;
        for (int j = 0; j < i; j++) {
            if (stereo[j * 2 + slot] == stereo[i * 2 + slot]) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            distinct++;
        }
    }
    return distinct;
}

/**
 * @brief 打印统计结果。
 */
static void diag_stat_report(const diag_stat_t *st, const char *tag)
{
    for (int c = 0; c < 2; c++) {
        int n = st->pairs > 0 ? st->pairs : 1;
        int32_t rms = (int32_t)sqrt((double)st->sumsq[c] / n);
        int32_t dc = (int32_t)(st->sum[c] / n);
        uint32_t zcr = (uint32_t)((uint64_t)st->zc[c] * AUDIO_SAMPLE_RATE / n);
        ESP_LOGW(TAG, "[%s] 槽%d: 峰值 %ld, RMS %ld, DC %ld, 过零率 %lu Hz, 不同取值 %d",
                 tag, c, (long)st->peak[c], (long)rms, (long)dc,
                 (unsigned long)zcr, st->distinct[c]);
        for (int b = 0; b < DIAG_HIST_BINS; b++) {
            if (st->hist[c][b] == 0) {
                continue;
            }
            int lo = (b == 0) ? 0 : (1 << (b - 1));
            int hi = (1 << b) - 1;
            ESP_LOGW(TAG, "[%s]   槽%d |v| %d~%d : %ld", tag, c, lo, hi, (long)st->hist[c][b]);
        }
    }
}

/**
 * @brief 只读一段双槽数据并统计。
 */
static void diag_capture(const char *tag, int pairs)
{
    diag_stat_t st;
    diag_stat_init(&st);

    int done = 0;
    while (done < pairs) {
        int n = pairs - done;
        if (n > AUDIO_CHUNK_SAMPLES) {
            n = AUDIO_CHUNK_SAMPLES;
        }
        if (audio_read_raw(n) != ESP_OK) {
            ESP_LOGE(TAG, "[%s] 读取失败于 %d 对", tag, done);
            break;
        }
        if (st.distinct[0] < 0) {
            st.distinct[0] = diag_count_distinct(s_diag_rx, n, 0);
            st.distinct[1] = diag_count_distinct(s_diag_rx, n, 1);
        }
        diag_stat_add(&st, s_diag_rx, n);
        done += n;
    }
    diag_stat_report(&st, tag);
}

/**
 * @brief F0：把关键寄存器的实测值打出来。
 *
 * 上电默认值不该靠猜 —— 托管组件写了什么、芯片复位后是什么，运行时读一遍最准。
 */
static void diag_f0_dump_regs(void)
{
    static const uint8_t regs[] = {
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A,
        0x0D, 0x0E, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x44
    };
    ESP_LOGW(TAG, "[F0] ==== 关键寄存器实测值 ====");
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        int v = 0;
        if (esp_codec_dev_read_reg(s_codec, regs[i], &v) == ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "[F0] REG%02X = 0x%02X", regs[i], v);
        } else {
            ESP_LOGE(TAG, "[F0] REG%02X 读取失败", regs[i]);
        }
    }
}

/**
 * @brief 关掉 ES8311 的自动处理：ALC、自动静音、噪声门。
 */
static void diag_auto_gain_disable(void)
{
    if (!s_auto_saved) {
        esp_codec_dev_read_reg(s_codec, ES8311_REG_ADC4, &s_r18_saved);
        esp_codec_dev_read_reg(s_codec, ES8311_REG_ADC6, &s_r1a_saved);
        s_auto_saved = true;
    }
    int n18 = s_r18_saved & ~(ES8311_ALC_EN_BIT | ES8311_AUTOMUTE_EN_BIT);
    int n1a = s_r1a_saved & ~ES8311_NOISE_GATE_MASK;
    esp_codec_dev_write_reg(s_codec, ES8311_REG_ADC4, n18);
    esp_codec_dev_write_reg(s_codec, ES8311_REG_ADC6, n1a);
    ESP_LOGW(TAG, "[自动处理] 关：REG18 0x%02X→0x%02X, REG1A 0x%02X→0x%02X",
             s_r18_saved, n18, s_r1a_saved, n1a);
}

/**
 * @brief 恢复 ALC / 自动静音 / 噪声门到上电默认。
 */
static void diag_auto_gain_restore(void)
{
    if (!s_auto_saved) {
        return;
    }
    esp_codec_dev_write_reg(s_codec, ES8311_REG_ADC4, s_r18_saved);
    esp_codec_dev_write_reg(s_codec, ES8311_REG_ADC6, s_r1a_saved);
    ESP_LOGW(TAG, "[自动处理] 恢复：REG18=0x%02X, REG1A=0x%02X", s_r18_saved, s_r1a_saved);
}

/**
 * @brief F2：同一采集窗口里同时拿到「真实 ADC」和「已知良好的 DAC」。
 *
 * REG44 = 0x58 → ADCDAT_SEL=5 → 左槽 = 真实 ADC 数据，右槽 = DAC 数据。
 * 右槽正常而左槽为 0，就说明激励、槽位、传输、DSP、MUX 路由全都没问题，
 * 故障在 ADC 侧（麦克风器件 / PGA / 调制器 / 偏置 / MIC 脚焊接）。
 */
static void diag_f2_dual_slot(void)
{
    esp_codec_dev_write_reg(s_codec, ES8311_REG_GPIO, 0x58);
    vTaskDelay(pdMS_TO_TICKS(30));
    diag_flush_rx(DIAG_FLUSH_MS);

    diag_stat_t st;
    diag_stat_init(&st);

    int phase = 0;
    while (st.pairs < DIAG_CAPTURE_PAIRS) {
        int n = DIAG_CAPTURE_PAIRS - st.pairs;
        if (n > AUDIO_CHUNK_SAMPLES) {
            n = AUDIO_CHUNK_SAMPLES;
        }
        diag_fill_tone(s_tx_stereo, n, &phase);
        if (esp_codec_dev_write(s_codec, s_tx_stereo,
                                n * AUDIO_CODEC_CHANNELS * (int)sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "[F2 双槽对照] 写 DAC 失败");
            break;
        }
        if (audio_read_raw(n) != ESP_OK) {
            ESP_LOGE(TAG, "[F2 双槽对照] 读取失败");
            break;
        }
        if (st.distinct[0] < 0) {
            st.distinct[0] = diag_count_distinct(s_diag_rx, n, 0);
            st.distinct[1] = diag_count_distinct(s_diag_rx, n, 1);
        }
        diag_stat_add(&st, s_diag_rx, n);
    }
    diag_stat_report(&st, "F2 双槽对照");

    /* 别让这段正弦继续在喇叭里响，更别从喇叭漏回麦克风造成假信号 */
    esp_codec_dev_set_out_mute(s_codec, true);
}

/**
 * @brief F3：扫 LINSEL，看 ADC 的输入选择有没有起作用。
 */
static void diag_f3_linsel(void)
{
    esp_codec_dev_write_reg(s_codec, ES8311_REG_GPIO, 0x08);
    for (int sel = 0; sel <= 3; sel++) {
        int reg14 = (sel << ES8311_LINSEL_SHIFT) | ES8311_DEFAULT_PGAGAIN;
        esp_codec_dev_write_reg(s_codec, ES8311_REG_SYS10, reg14);
        int rb = 0;
        esp_codec_dev_read_reg(s_codec, ES8311_REG_SYS10, &rb);
        ESP_LOGW(TAG, "[F3] 写 REG14=0x%02X，读回 0x%02X", reg14, rb);
        vTaskDelay(pdMS_TO_TICKS(30));
        diag_flush_rx(DIAG_FLUSH_MS);

        char tag[40];
        snprintf(tag, sizeof(tag), "F3 LINSEL=%d(0x%02X)", sel, reg14);
        diag_capture(tag, DIAG_CAPTURE_PAIRS);
    }
}

/**
 * @brief F4：扫 PGAGAIN 全部 11 档。
 */
static void diag_f4_pga_gain(void)
{
    esp_codec_dev_write_reg(s_codec, ES8311_REG_GPIO, 0x08);
    for (int g = 0; g <= ES8311_PGAGAIN_MAX; g++) {
        int reg14 = (ES8311_DEFAULT_LINSEL << ES8311_LINSEL_SHIFT) | g;
        esp_codec_dev_write_reg(s_codec, ES8311_REG_SYS10, reg14);
        int rb = 0;
        esp_codec_dev_read_reg(s_codec, ES8311_REG_SYS10, &rb);
        ESP_LOGW(TAG, "[F4] 写 REG14=0x%02X，读回 0x%02X", reg14, rb);
        vTaskDelay(pdMS_TO_TICKS(30));
        diag_flush_rx(DIAG_FLUSH_MS);

        char tag[40];
        snprintf(tag, sizeof(tag), "F4 PGAGAIN=%d(0x%02X)", g, reg14);
        diag_capture(tag, DIAG_CAPTURE_PAIRS);
    }
}

/**
 * @brief F5：对比「自动处理开」与「自动处理关」的电平。
 */
static void diag_f5_alc_gate(void)
{
    diag_auto_gain_restore();
    vTaskDelay(pdMS_TO_TICKS(30));
    diag_flush_rx(DIAG_FLUSH_MS);
    diag_capture("F5 自动处理=开", DIAG_CAPTURE_PAIRS);

    diag_auto_gain_disable();
    vTaskDelay(pdMS_TO_TICKS(30));
    diag_flush_rx(DIAG_FLUSH_MS);
    diag_capture("F5 自动处理=关", DIAG_CAPTURE_PAIRS);
}

/**
 * @brief F6：打印 MCLK 的期望值与比例。
 *
 * 真实配置以 IDF 初始化时 I2S_IF 打的 INFO 日志为准（那是驱动自己算的）：
 *   STD: TX/RX, data_bit: 16, slot_bit: 16, ws_width: 16, slot_mode: STEREO,
 *        slot_mask: 0x3, sample_rate_hz: 16000, mclk_multiple: 256
 * PCNT 数 MCLK 会因引脚振铃把计数放大，不可信；app_main 里实测的那行只作旁证。
 */
static void diag_f6_print_i2s_config(void)
{
    ESP_LOGW(TAG, "[F6] 期望 MCLK = %d Hz × 256 = %d Hz，MCLK/LRCK 比例 256:1"
                  "（ES8311 从机只支持 256/384/512/768/1024）",
             AUDIO_SAMPLE_RATE, AUDIO_SAMPLE_RATE * 256);
}

/**
 * @brief 灌一段斜坡并立刻读回，统计两个槽各自「相邻样本差值恒为 +16」的比例与幅度跨度。
 *
 * 不能用「读回值 == 发送值」来判：写与读之间有 DMA 延迟，读到的往往是前几轮写进去的，
 * 相位对不上，绝对值自然不等（第一轮 F7 自环就是这么误判成 0% 的）。
 * 相邻差值是相位无关的判据：斜坡每步 +16，只有回绕处会出现 -32752。
 *
 * 幅度跨度（max-min）是更直观的判据：DAC 通道送出的斜坡跨度约 32752；
 * 真实 ADC 数据（哪怕只是底噪）跨度只有几十。两相对比就能认出哪个槽是 DAC。
 *
 * @param out_step0/out_step1  两槽里「相邻差合法」的样本数
 * @param out_span0/out_span1  两槽的幅度跨度
 * @param out_total            总样本数
 */
static void diag_ramp_probe(int *out_step0, int *out_step1,
                             int *out_span0, int *out_span1, int *out_total)
{
    enum { ROUNDS = 40, WARMUP = 6 };
    int step0 = 0, step1 = 0, total = 0;
    int32_t min0 = 32767, max0 = -32768, min1 = 32767, max1 = -32768;
    int phase = 0;

    for (int r = 0; r < ROUNDS; r++) {
        diag_fill_ramp(s_tx_stereo, AUDIO_CHUNK_SAMPLES, &phase);
        if (esp_codec_dev_write(s_codec, s_tx_stereo,
                                AUDIO_CHUNK_SAMPLES * AUDIO_CODEC_CHANNELS * (int)sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "[斜坡探针] 写失败");
            break;
        }
        if (audio_read_raw(AUDIO_CHUNK_SAMPLES) != ESP_OK) {
            ESP_LOGE(TAG, "[斜坡探针] 读失败");
            break;
        }
        if (r < WARMUP) {
            continue; /* 前几轮是 DMA 环里的残留，不参与统计 */
        }
        for (int i = 0; i < AUDIO_CHUNK_SAMPLES; i++) {
            int16_t v0 = s_diag_rx[i * 2];
            int16_t v1 = s_diag_rx[i * 2 + 1];
            if (v0 < min0) { min0 = v0; }
            if (v0 > max0) { max0 = v0; }
            if (v1 < min1) { min1 = v1; }
            if (v1 > max1) { max1 = v1; }
            if (i > 0) {
                int16_t d0 = (int16_t)(v0 - s_diag_rx[(i - 1) * 2]);
                int16_t d1 = (int16_t)(v1 - s_diag_rx[(i - 1) * 2 + 1]);
                if (d0 == DIAG_RAMP_STEP || d0 == (int16_t)(DIAG_RAMP_STEP - 32768)) {
                    step0++;
                }
                if (d1 == DIAG_RAMP_STEP || d1 == (int16_t)(DIAG_RAMP_STEP - 32768)) {
                    step1++;
                }
            }
            total++;
        }
    }

    *out_step0 = step0;
    *out_step1 = step1;
    *out_span0 = max0 - min0;
    *out_span1 = max1 - min1;
    *out_total = total;
}

/**
 * @brief F7：ESP32 侧 I2S 自环 —— 把这一轮的分水岭。
 *
 * RX 脚接到 ESP32 自己的 TX 输出脚（GPIO23，板上接 ES8311 的 DSDIN），
 * 于是「TX → RX 直连」，读回的必须与发送逐比特相同。
 *
 * 这一步把 ESP32 侧的 I2S 通路（RX 引脚、采样点、DMA、声道顺序）一次验干净：
 *   通 → ESP32 侧健康，问题在 ES8311（时钟/配置/ADC）；
 *   不通 → 问题在 ESP32 侧，跟 ES8311 和麦克风都无关。
 */
static void diag_f7_i2s_loopback(void)
{
    diag_set_rx_pin(BSP_PIN_I2S_DOUT);

    int st0 = 0, st1 = 0, sp0 = 0, sp1 = 0, total = 0;
    diag_flush_rx(DIAG_FLUSH_MS);
    diag_ramp_probe(&st0, &st1, &sp0, &sp1, &total);

    if (total > 0) {
        ESP_LOGW(TAG, "[F7 自环] 槽0 相邻差合法 %d/%d (%.1f%%) 跨度 %d | 槽1 %d/%d (%.1f%%) 跨度 %d",
                 st0, total, 100.0 * st0 / total, sp0,
                 st1, total, 100.0 * st1 / total, sp1);
        ESP_LOGW(TAG, "[F7 自环] 判据：某一槽步进合法率接近 100%% 且跨度接近 32752 → "
                      "ESP32 I2S 通路正常，问题在 ES8311 侧");
    } else {
        ESP_LOGE(TAG, "[F7 自环] 没能采到数据");
    }
    ESP_LOGW(TAG, "[F7 自环] 读回前 8 对：%d,%d / %d,%d",
             s_diag_rx[0], s_diag_rx[1], s_diag_rx[2], s_diag_rx[3]);

    diag_set_rx_pin(BSP_PIN_I2S_DIN);
    diag_flush_rx(DIAG_FLUSH_MS);
}

/**
 * @brief F8：扫 REG44 的全部候选值，灌斜坡看数据落在哪一槽。
 *
 * REG44 bit[6:4] 是 ADCDAT_SEL（ASDOUT 的数据源选择）。Linux 驱动的表格是
 * 「0=ADC+ADC 1=ADC+0 2=0+ADC 3=0+0 4=DACL+ADC 5=ADC+DACR 6=DACL+DACR」，
 * 但 F1 实测三档读数完全一样，说明这张表与本板对不上。
 *
 * 灌一段可自校验的斜坡（DAC 数据），哪一槽逐比特等于发送值，那一槽就是 DAC 通道；
 * 另一槽就是 ADC（或别的源）。这样就把 ADCDAT_SEL 的真实编码直接测出来。
 */
static void diag_f8_reg44_scan(void)
{
    /* bit[6:4] = ADCDAT_SEL（ASDOUT 的数据源），bit7 = ADC2DAC_SEL
       （把 ADC 的输出直接送进 DAC 的输入）。两组都扫：
         bit7=0 时 ASDOUT 上能看到我灌进 DAC 的数据；
         bit7=1 且 ADCDAT_SEL 选到 DACL 时，左槽变成 ADC 的数据 —— 这就把
         「ADC 通道本身有没有输出」与「MUX 路由」彻底分开。 */
    static const uint8_t vals[] = {
        0x08, 0x18, 0x28, 0x38, 0x48, 0x58, 0x68, 0x78,
        0x88, 0x98, 0xA8, 0xB8, 0xC8, 0xD8, 0xE8, 0xF8
    };
    ESP_LOGW(TAG, "[F8] ==== 扫 REG44（ADCDAT_SEL 编码）====");
    for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
        uint8_t v = vals[i];
        esp_codec_dev_write_reg(s_codec, ES8311_REG_GPIO, v);
        int rb = 0;
        esp_codec_dev_read_reg(s_codec, ES8311_REG_GPIO, &rb);
        vTaskDelay(pdMS_TO_TICKS(30));
        diag_flush_rx(DIAG_FLUSH_MS);

        int st0 = 0, st1 = 0, sp0 = 0, sp1 = 0, total = 0;
        diag_ramp_probe(&st0, &st1, &sp0, &sp1, &total);

        if (total > 0) {
            ESP_LOGW(TAG, "[F8] REG44=0x%02X（读回 0x%02X）槽0 步进 %.1f%% 跨度 %d | "
                          "槽1 步进 %.1f%% 跨度 %d",
                     v, rb, 100.0 * st0 / total, sp0, 100.0 * st1 / total, sp1);
        }
    }
    esp_codec_dev_write_reg(s_codec, ES8311_REG_GPIO, 0x08);
}

/**
 * @brief F9：切 MCLK 源，看 ES8311 内部时钟是不是没对上。
 *
 * 配置A（当前）：MCLK 由 ESP32 提供，REG01 bit7=0（外部 MCLK）。
 * 配置B：ES8311 用 BCLK 自己生成 MCLK，REG01 bit7=1、REG02=0x18。
 *
 * ES8311 从机模式的 MCLK/LRCK 比例只支持 256/384/512/768/1024。
 * 比例不对时 ADC 的采样时钟就是错的，输出恒定；而 DAC 的数字直通
 * 不经过 ADC 采样，所以旧回环测不出来 —— 这正是要区分的点。
 */
static void diag_f9_mclk_source(void)
{
    struct {
        int reg01;
        int reg02;
        const char *name;
    } cfgs[] = {
        {0x3F, 0x00, "外部MCLK(256Fs)"},
        {0xBF, 0x18, "内部MCLK(由BCLK生成)"},
    };

    for (size_t i = 0; i < sizeof(cfgs) / sizeof(cfgs[0]); i++) {
        esp_codec_dev_write_reg(s_codec, ES8311_REG_CLKMGR1, cfgs[i].reg01);
        esp_codec_dev_write_reg(s_codec, ES8311_REG_CLKMGR2, cfgs[i].reg02);
        int r1 = 0, r2 = 0;
        esp_codec_dev_read_reg(s_codec, ES8311_REG_CLKMGR1, &r1);
        esp_codec_dev_read_reg(s_codec, ES8311_REG_CLKMGR2, &r2);
        ESP_LOGW(TAG, "[F9] %s：写 REG01=0x%02X REG02=0x%02X，读回 0x%02X / 0x%02X",
                 cfgs[i].name, cfgs[i].reg01, cfgs[i].reg02, r1, r2);
        vTaskDelay(pdMS_TO_TICKS(50));
        diag_flush_rx(DIAG_FLUSH_MS);

        char tag[48];
        snprintf(tag, sizeof(tag), "F9 %s", cfgs[i].name);
        diag_capture(tag, DIAG_CAPTURE_PAIRS);
    }

    /* 恢复外部 MCLK */
    esp_codec_dev_write_reg(s_codec, ES8311_REG_CLKMGR1, 0x3F);
    esp_codec_dev_write_reg(s_codec, ES8311_REG_CLKMGR2, 0x00);
    vTaskDelay(pdMS_TO_TICKS(50));
    diag_flush_rx(DIAG_FLUSH_MS);
}

/**
 * @brief H1：扫 ADC 数字音量寄存器 REG17。
 *
 * REG17(0x17) 是 ADC 的数字音量（0~255），驱动上电写 0xBF。
 * 如果它的编码里带静音位（bit7 之类），ADC 可能一直被静音着 ——
 * 那就能解释「输出恒定」且「改 PGA / LINSEL 全都无效」这两个看似矛盾的现象。
 */
static void diag_h1_adc_volume(void)
{
    static const uint8_t vals[] = {0x00, 0x20, 0x40, 0x7F, 0xBF, 0xFF};
    ESP_LOGW(TAG, "[H1] ==== 扫 REG17（ADC 数字音量）====");
    for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
        esp_codec_dev_write_reg(s_codec, ES8311_REG_ADC3, vals[i]);
        int rb = 0;
        esp_codec_dev_read_reg(s_codec, ES8311_REG_ADC3, &rb);
        vTaskDelay(pdMS_TO_TICKS(30));
        diag_flush_rx(DIAG_FLUSH_MS);

        char tag[40];
        snprintf(tag, sizeof(tag), "H1 REG17=0x%02X(读回0x%02X)", vals[i], rb);
        diag_capture(tag, DIAG_CAPTURE_PAIRS);
    }
    esp_codec_dev_write_reg(s_codec, ES8311_REG_ADC3, 0xBF);
}

/**
 * @brief H2：扫串行输出端口寄存器 REG0A。
 *
 * REG0A(0x0A) 的位：bit[4:2] = 输出字长（0=24bit 1=20bit 2=18bit 3=16bit 4=32bit）、
 * bit6 = SDP 静音、bit7 = 未定义（Linux 驱动没给，可能与输出源选择有关）。
 *
 * 判据特别有意思：**如果把字长从 16 位改成 24 位后，ASDOUT 上从「恒定 +1/-2」
 * 变成了「在变化但明显错位」的数据，就证明 ES8311 的 ADC 一直在输出数据，
 * 问题是 ESP32 按 16 位采、而 ES8311 送的是 24 位。**
 */
static void diag_h2_output_port(void)
{
    static const uint8_t vals[] = {
        0x0C, /* 16bit, 静音位0, bit7=0 ← 当前配置 */
        0x08, /* 18bit */
        0x04, /* 20bit */
        0x00, /* 24bit */
        0x10, /* 32bit */
        0x4C, /* 16bit, 静音位=1 */
        0x8C, /* 16bit, bit7=1 */
        0xCC, /* 16bit, 静音位=1, bit7=1 */
    };
    ESP_LOGW(TAG, "[H2] ==== 扫 REG0A（串行输出端口）====");
    for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
        esp_codec_dev_write_reg(s_codec, ES8311_REG_SDPOUT, vals[i]);
        int rb = 0;
        esp_codec_dev_read_reg(s_codec, ES8311_REG_SDPOUT, &rb);
        vTaskDelay(pdMS_TO_TICKS(30));
        diag_flush_rx(DIAG_FLUSH_MS);

        char tag[44];
        snprintf(tag, sizeof(tag), "H2 REG0A=0x%02X(读回0x%02X)", vals[i], rb);
        diag_capture(tag, DIAG_CAPTURE_PAIRS);
    }
    esp_codec_dev_write_reg(s_codec, ES8311_REG_SDPOUT, 0x0C);
}

/**
 * @brief 读出时钟管理寄存器，看 ES8311 自动检测到了什么。
 */
static void diag_h4_dump_clock_regs(const char *tag)
{
    static const uint8_t regs[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    ESP_LOGW(TAG, "[H4 %s] 时钟寄存器：", tag);
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        int v = 0;
        if (esp_codec_dev_read_reg(s_codec, regs[i], &v) == ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "[H4 %s]   REG%02X = 0x%02X", tag, regs[i], v);
        }
    }
}

/**
 * @brief H3：完整重配 ES8311，MCLK 源可选，然后重新测量。
 *
 * 序列抄自 esp_codec_dev 的 es8311_open() + es8311_start()，
 * 只把 REG01 的 bit7（MCLK_SEL：0=外部 MCLK，1=ES8311 用 BCLK 自己生成）做成变量，
 * 其余一字不改，这样两种配置之间只有这一个变量。
 *
 * ES8311 从机模式只支持 MCLK/LRCK = 256/384/512/768/1024。
 * 比例不对时 ADC 的采样时钟就是错的 → 输出恒定；而 DAC 的数字直通不经过
 * ADC 采样，所以旧的回环测不出来。
 */
static void diag_h3_full_reconfig(bool use_mclk)
{
    const char *tag = use_mclk ? "外部MCLK" : "内部MCLK(BCLK生成)";
    ESP_LOGW(TAG, "[H3] ==== 完整重配：%s ====", tag);

    /* --- 抄自 es8311_open() --- */
    esp_codec_dev_write_reg(s_codec, 0x0D, 0xFA);
    esp_codec_dev_write_reg(s_codec, ES8311_REG_GPIO, 0x08);
    esp_codec_dev_write_reg(s_codec, ES8311_REG_GPIO, 0x08);
    esp_codec_dev_write_reg(s_codec, 0x01, 0x30);
    esp_codec_dev_write_reg(s_codec, 0x02, 0x00);
    esp_codec_dev_write_reg(s_codec, 0x03, 0x10);
    esp_codec_dev_write_reg(s_codec, 0x16, 0x24);
    esp_codec_dev_write_reg(s_codec, 0x04, 0x10);
    esp_codec_dev_write_reg(s_codec, 0x05, 0x00);
    esp_codec_dev_write_reg(s_codec, 0x0B, 0x00);
    esp_codec_dev_write_reg(s_codec, 0x0C, 0x00);
    esp_codec_dev_write_reg(s_codec, 0x10, 0x1F);
    esp_codec_dev_write_reg(s_codec, 0x11, 0x7F);
    esp_codec_dev_write_reg(s_codec, 0x00, 0x80); /* 复位 */
    vTaskDelay(pdMS_TO_TICKS(20));

    /* 从机模式：清 REG00 的 bit6（master/slave） */
    int reg00 = 0;
    esp_codec_dev_read_reg(s_codec, 0x00, &reg00);
    esp_codec_dev_write_reg(s_codec, 0x00, reg00 & 0xBF);

    /* MCLK 源 */
    esp_codec_dev_write_reg(s_codec, 0x01, use_mclk ? 0x3F : 0xBF);

    int reg06 = 0;
    esp_codec_dev_read_reg(s_codec, 0x06, &reg06);
    esp_codec_dev_write_reg(s_codec, 0x06, reg06 & ~0x20);

    esp_codec_dev_write_reg(s_codec, 0x13, 0x10);
    esp_codec_dev_write_reg(s_codec, 0x1B, 0x0A);
    esp_codec_dev_write_reg(s_codec, 0x1C, 0x6A);
    esp_codec_dev_write_reg(s_codec, ES8311_REG_GPIO, 0x08);

    /* --- 抄自 es8311_start() --- */
    int reg09 = 0, reg0a = 0;
    esp_codec_dev_read_reg(s_codec, ES8311_REG_SDPIN, &reg09);
    esp_codec_dev_read_reg(s_codec, ES8311_REG_SDPOUT, &reg0a);
    esp_codec_dev_write_reg(s_codec, ES8311_REG_SDPIN, reg09 & ~0xC0);
    esp_codec_dev_write_reg(s_codec, ES8311_REG_SDPOUT, reg0a & ~0xC0);

    esp_codec_dev_write_reg(s_codec, ES8311_REG_ADC3, 0xBF);
    esp_codec_dev_write_reg(s_codec, 0x0E, 0x02);
    esp_codec_dev_write_reg(s_codec, 0x12, 0x00);
    esp_codec_dev_write_reg(s_codec, ES8311_REG_SYS10, ES8311_DEFAULT_REG14);
    esp_codec_dev_write_reg(s_codec, 0x0D, 0x02); /* VMID 正常工作 */
    esp_codec_dev_write_reg(s_codec, 0x15, 0x40);
    esp_codec_dev_write_reg(s_codec, 0x37, 0x08);
    esp_codec_dev_write_reg(s_codec, 0x45, 0x00);

    vTaskDelay(pdMS_TO_TICKS(100));
    diag_h4_dump_clock_regs(tag);
    diag_flush_rx(DIAG_FLUSH_MS);

    char ctag[48];
    snprintf(ctag, sizeof(ctag), "H3 %s", tag);
    diag_capture(ctag, DIAG_CAPTURE_PAIRS);

    /* 同时用斜坡探针看 DAC 通道通不通（相位无关判据） */
    int st0 = 0, st1 = 0, sp0 = 0, sp1 = 0, total = 0;
    diag_ramp_probe(&st0, &st1, &sp0, &sp1, &total);
    if (total > 0) {
        ESP_LOGW(TAG, "[H3 %s] 斜坡：槽0 步进 %.1f%% 跨度 %d | 槽1 步进 %.1f%% 跨度 %d",
                 tag, 100.0 * st0 / total, sp0, 100.0 * st1 / total, sp1);
    }
}

/**
 * @brief H8：读 ES8311 的芯片 ID，确认对面确实是这颗片子。
 */
static void diag_h8_chip_id(void)
{
    int id1 = 0, id2 = 0, ver = 0;
    esp_codec_dev_read_reg(s_codec, 0xFD, &id1);
    esp_codec_dev_read_reg(s_codec, 0xFE, &id2);
    esp_codec_dev_read_reg(s_codec, 0xFF, &ver);
    ESP_LOGW(TAG, "[H8] 芯片 ID：REGFD=0x%02X（期望 0x83）REGFE=0x%02X（期望 0x11）REGFF=0x%02X",
             id1, id2, ver);
}

/**
 * @brief J1：把 I2S 接收脚接到各个时钟脚上，用 RX 去采样它们。
 *
 * 目的：判断 GPIO25(MCLK) / GPIO11(BCLK) / GPIO24(LRCK) 上到底有没有信号。
 * 判据很干脆：RX 采的是 16kHz，而 MCLK 是 4.096MHz 的方波，
 * 欠采样后得到的是 0 与满量程交替的 pattern —— **不同取值个数会很大**；
 * 如果那个脚上是静止电平，读出来就是恒定值（不同取值个数 = 1）。
 *
 * 这一步不需要示波器，也不需要改动任何硬件。
 */
static void diag_j1_clock_pins(void)
{
    struct {
        gpio_num_t pin;
        const char *name;
    } pins[] = {
        {BSP_PIN_I2S_MCLK,  "MCLK(GPIO25)"},
        {BSP_PIN_I2S_BCLK,  "BCLK(GPIO11)"},
        {BSP_PIN_I2S_LRCLK, "LRCK(GPIO24)"},
    };

    ESP_LOGW(TAG, "[J1] ==== 用 RX 采样各时钟脚 ====");
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        diag_set_rx_pin(pins[i].pin);
        vTaskDelay(pdMS_TO_TICKS(50));
        diag_flush_rx(DIAG_FLUSH_MS);

        char tag[40];
        snprintf(tag, sizeof(tag), "J1 %s", pins[i].name);
        diag_capture(tag, DIAG_CAPTURE_PAIRS);
    }
    diag_set_rx_pin(BSP_PIN_I2S_DIN);
    diag_flush_rx(DIAG_FLUSH_MS);
}

/**
 * @brief J4：扫 I2S 的 mclk_multiple，重新配置时钟后让 ES8311 重新锁定。
 *
 * ES8311 从机模式只支持 MCLK/LRCK = 256/384/512/768/1024。
 * 如果 ESP32-C5 输出的 MCLK 与 LRCK 的实际比例不在这个表里，
 * ES8311 的内部时钟树就锁不住 → 串行输出端口只吐固定 pattern，
 * 而寄存器读写（走 I2C，独立时钟）一切正常 —— 与实测现象完全一致。
 *
 * 只重配 TX 的时钟：全双工时 RX 是 slave，它的 BCLK/LRCK 由 TX 提供。
 */
static void diag_j4_mclk_multiple(void)
{
    static const i2s_mclk_multiple_t mults[] = {
        I2S_MCLK_MULTIPLE_256, I2S_MCLK_MULTIPLE_384, I2S_MCLK_MULTIPLE_512
    };

    ESP_LOGW(TAG, "[J4] ==== 扫 I2S mclk_multiple ====");
    for (size_t i = 0; i < sizeof(mults) / sizeof(mults[0]); i++) {
        i2s_std_clk_config_t clk = {
            .sample_rate_hz = AUDIO_SAMPLE_RATE,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = mults[i],
            .bclk_div = 8,
        };

        i2s_channel_disable(s_tx_chan);
        esp_err_t err = i2s_channel_reconfig_std_clock(s_tx_chan, &clk);
        i2s_channel_enable(s_tx_chan);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "[J4] mclk_multiple=%d 重配失败：%s", (int)mults[i], esp_err_to_name(err));
            continue;
        }
        ESP_LOGW(TAG, "[J4] mclk_multiple=%d（期望 MCLK %d Hz）",
                 (int)mults[i], AUDIO_SAMPLE_RATE * (int)mults[i]);
        vTaskDelay(pdMS_TO_TICKS(50));

        /* 让 ES8311 重新锁定时钟 */
        diag_h3_full_reconfig(true);

        char tag[48];
        snprintf(tag, sizeof(tag), "J4 mclk_multiple=%d", (int)mults[i]);
        diag_capture(tag, DIAG_CAPTURE_PAIRS);
    }

    /* 恢复 256 */
    i2s_std_clk_config_t clk = {
        .sample_rate_hz = AUDIO_SAMPLE_RATE,
        .clk_src = I2S_CLK_SRC_DEFAULT,
        .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        .bclk_div = 8,
    };
    i2s_channel_disable(s_tx_chan);
    i2s_channel_reconfig_std_clock(s_tx_chan, &clk);
    i2s_channel_enable(s_tx_chan);
    diag_h3_full_reconfig(true);
}

/**
 * @brief K1：注入测试 —— 用 GPIO4 输出 1kHz 方波到 MIC1P 节点，看 ADC 能不能采到。
 *
 * 这是唯一能把「ES8311 芯片的 ADC 通路」和「麦克风器件/线路」一刀切开的实验：
 *   采到 1kHz → ADC 通路（含 PGA、调制器、ASDOUT）是活的，
 *                问题在麦克风器件、它的地线或 C4/C5；
 *   仍然恒定  → ES8311 的 ADC 通路本身是死的，与麦克风无关。
 *
 * 硬件配合：
 *   - 从 **CN1.2（GPIO4，2.54mm 排针，好插）** 拉一根杜邦线到 C4 的任一端，串 1kΩ 电阻；
 *     CN1.1 就是 GND，可作回流；
 *   - 不用 GPIO5（那是功放 CTRL 脚，方波驱动它会让功放反复开关，
 *     3.3V 轨余量本来就小 —— 实测就是因此掉过线）；
 *   - 麦克风可以不拆 —— MEMS 麦的输出阻抗高（约 1kΩ），与注入源并联不冲突；
 *   - GPIO5 现在是功放使能脚，注入期间功放会跟着方波开关，无所谓。
 *
 * 判据用**过零率**：1kHz 信号每周期过零两次 → 过零率约 2000 Hz；
 * 恒定信号过零率是 0。PGA 临时降到 0dB，避免注入信号被放大后削顶。
 */
static void diag_k1_inject_once(const char *label, const char *where)
{

    /* PGA 降到 0dB、关掉自动处理，量到的才是真实电平 */
    esp_codec_dev_write_reg(s_codec, ES8311_REG_SYS10, 0x10);
    diag_auto_gain_disable();
    esp_codec_dev_write_reg(s_codec, ES8311_REG_GPIO, 0x08);
    vTaskDelay(pdMS_TO_TICKS(30));
    diag_flush_rx(DIAG_FLUSH_MS);

    /* 先提示要接到哪里，并留几秒给开发者对位置。
       提示必须在启动方波之前打印，否则基线就被自己的注入污染了。 */
    ESP_LOGW(TAG, "[K1] >>> 请把线接到 %s，4 秒后开始测量", where);
    vTaskDelay(pdMS_TO_TICKS(4000));

    /* 先测基线：没有注入时是什么样 */
    char tag[56];
    snprintf(tag, sizeof(tag), "K1 %s 基线", label);
    diag_capture(tag, DIAG_CAPTURE_PAIRS);

    /* GPIO4（CN1.2）改成 LEDC 输出 1kHz 方波。
       故意不用 GPIO5：那是功放 CTRL，方波驱动它会让功放不停开关，
       3.3V 轨只有 500mA 余量，实测因此掉过 USB。 */
    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_2,   /* 背光 PWM 占了 TIMER_0/CHANNEL_0，避开 */
        .freq_hz = 1000,
        .clk_cfg = LEDC_SLOW_CLK_XTAL, /* 40MHz XTAL 分频出 1kHz，整除、频率准 */
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "[K1] LEDC 定时器配置失败：%s", esp_err_to_name(err));
        return;
    }
    ledc_channel_config_t ch = {
        .gpio_num = BSP_PIN_TEMP_ADC,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_2,
        .timer_sel = LEDC_TIMER_2,
        .duty = 512, /* 50% 占空比 */
        .hpoint = 0,
    };
    err = ledc_channel_config(&ch);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "[K1] LEDC 通道配置失败：%s", esp_err_to_name(err));
        return;
    }
    ESP_LOGW(TAG, "[K1] %s：GPIO%d(CN1.2) 已输出 1kHz 方波", label, BSP_PIN_TEMP_ADC);
    vTaskDelay(pdMS_TO_TICKS(200));

    diag_flush_rx(DIAG_FLUSH_MS);
    snprintf(tag, sizeof(tag), "K1 %s 注入中", label);
    diag_capture(tag, DIAG_CAPTURE_PAIRS);

    /* 停掉方波，把 GPIO4 交还给温度采集（ADC1_CH3） */
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_2, 0);
    gpio_config_t tmp_io = {
        .pin_bit_mask = BIT64(BSP_PIN_TEMP_ADC),
        .mode = GPIO_MODE_INPUT,
    };
    gpio_config(&tmp_io);

    ESP_LOGW(TAG, "[K1] 判据：注入期间过零率应≈2000 Hz（1kHz 信号）；"
                  "若仍为 0 Hz，说明 ES8311 的 ADC 通路本身是死的");
}

/**
 * @brief K1 注入监测：反复输出 1kHz 方波并测量，直到调用者停止。
 *
 * 做成持续运行的，是因为注入线什么时候接上不好预判 ——
 * 开发者随时接上线，日志里下一轮就能看到结果，不用为了赶时间重启板子。
 *
 * 每轮都会打印「注入中」的过零率：1kHz → ≈2000 Hz；恒定 → 0 Hz。
 */
void audio_diag_inject_monitor(void)
{
    bool first = true;
    while (true) {
        if (first) {
            ESP_LOGW(TAG, "[K1] ==== 注入监测启动：GPIO%d(CN1.2) 输出 1kHz 方波 ====", BSP_PIN_TEMP_ADC);
            ESP_LOGW(TAG, "[K1] 从 CN1.2 拉线（串 1kΩ）到 C4 的任一端都行，两端轮流测：");
            ESP_LOGW(TAG, "[K1]   ① MICP 端（量到 0.61V 的那端）→ 测整条链路");
            ESP_LOGW(TAG, "[K1]   ② MIC1P 端（量到 1.63V 的那端）→ 只测 ES8311，绕过麦克风和 C4");
            first = false;
        }
        /* 两个注入点各测一次：
           MICP（C4 的麦克风侧）—— 测「麦克风 + C4 + ES8311」整条；
           MIC1P（C4 的芯片侧）—— 绕过麦克风和 C4，只测 ES8311 自身。
           两者的组合能直接区分「C4 虚焊开路」和「麦克风坏了」。 */
        diag_k1_inject_once("MICP侧", "C4 的麦克风侧（你量到 0.61V 的那端）");
        vTaskDelay(pdMS_TO_TICKS(1000));
        diag_k1_inject_once("MIC1P侧", "C4 的芯片侧（你量到 1.63V 的那端）");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/**
 * @brief 麦克风通路对照诊断：分步把故障定位到唯一一层。
 *
 * 详细判据见 audio.h 的说明与 components/audio/README.md。
 */
void audio_diag_mic_probe(void)
{
    if (s_codec == NULL) {
        ESP_LOGE(TAG, "诊断：codec 未初始化");
        return;
    }

    ESP_LOGW(TAG, "==================== 麦克风通路对照诊断开始 ====================");
    diag_tone_init();

    diag_f0_dump_regs();
    diag_f6_print_i2s_config();

    /* 之后所有实验都在「关掉 ALC/自动静音/噪声门」的前提下做 */
    diag_auto_gain_disable();

    diag_f7_i2s_loopback();   /* 分水岭：ESP32 侧还是 ES8311 侧 */
    diag_f8_reg44_scan();     /* ADCDAT_SEL 的真实编码 */
    diag_f2_dual_slot();      /* 双槽对照 */
    diag_f3_linsel();         /* 输入选择 */
    diag_f4_pga_gain();       /* 增益线性 */
    diag_f5_alc_gate();       /* 自动处理开关对比 */
    diag_f9_mclk_source();    /* MCLK 源切换 */

    diag_h8_chip_id();
    diag_h1_adc_volume();     /* ADC 数字音量/静音位 */
    diag_h2_output_port();    /* 串行输出端口：字长/静音位/bit7 */
    diag_h3_full_reconfig(true);  /* 完整重配：外部 MCLK */
    diag_h3_full_reconfig(false); /* 完整重配：ES8311 用 BCLK 自己生成 MCLK */
    diag_j1_clock_pins();         /* 各时钟脚到底有没有信号 */
    diag_j4_mclk_multiple();      /* 扫 MCLK/LRCK 比例 */

    /* 恢复驱动默认配置 */
    esp_codec_dev_write_reg(s_codec, ES8311_REG_GPIO, 0x08);
    esp_codec_dev_write_reg(s_codec, ES8311_REG_SYS10, ES8311_DEFAULT_REG14);
    diag_auto_gain_restore();
    esp_codec_dev_set_out_mute(s_codec, false);

    ESP_LOGW(TAG, "==================== 麦克风通路对照诊断结束 ====================");
}
