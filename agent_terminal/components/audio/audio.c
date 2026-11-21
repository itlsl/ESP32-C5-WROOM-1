/**
 * @file audio.c
 * @brief 音频通路实现：ES8311 编解码器 + I2S 收发 + NS4150B 功放控制。
 *
 * 芯片由乐鑫托管组件 esp_codec_dev 驱动（ES8311 寄存器配置、ALC/PGA、音量曲线都在里面），
 * I2S 通道由本文件按原理图引脚创建。
 */
#include "audio.h"

#include <math.h>
#include <string.h>

#include "bsp.h"
#include "bsp_pins.h"
#include "driver/i2s_std.h"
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

/**
 * @brief 读一段 ADC 数据并统计（峰值/RMS/DC/过零率/不同取值个数/读取耗时）。
 *
 * 先「冲洗」一段再统计：I2S RX 的 DMA 环在通道启动瞬间就填满了数据，
 * 若不先丢掉，统计到的全是陈旧样本。冲洗时长取 500ms（16kHz 下 8000 样本）。
 */
static void audio_read_stats(const char *tag)
{
    enum { N = 2048, BUF = 64, FLUSH_SAMPLES = 8000 };
    int32_t peak = 0, dc_sum = 0;
    int64_t sumsq = 0;
    uint32_t zc = 0;
    int16_t prev = 0;
    int distinct = 0;
    int16_t first[BUF]; /* 前 BUF 个样本，用来判断取值是不是恒定 */
    int16_t chunk[BUF];
    int64_t t0, t1;
    int nsamp = 0;

    memset(first, 0, sizeof(first));

    t0 = esp_timer_get_time();
    while (nsamp < N + FLUSH_SAMPLES) {
        size_t rd = 0;
        if (audio_read((uint8_t *)chunk, sizeof(chunk), &rd, 1000) != ESP_OK || rd == 0) {
            ESP_LOGE(TAG, "%s: 读取失败于样本 %d", tag, nsamp);
            return;
        }
        int n = (int)(rd / sizeof(int16_t));
        for (int i = 0; i < n; i++) {
            int idx = nsamp + i;
            if (idx < FLUSH_SAMPLES) {
                continue; /* 冲洗期：丢掉陈旧数据 */
            }
            int32_t v = chunk[i];
            int32_t mag = (v < 0) ? -v : v;
            if (mag > peak) {
                peak = mag;
            }
            dc_sum += v;
            sumsq += (int64_t)v * v;
            if (idx > FLUSH_SAMPLES && ((prev < 0) != (v < 0))) {
                zc++;
            }
            if (idx - FLUSH_SAMPLES < BUF) {
                first[idx - FLUSH_SAMPLES] = v;
            }
            prev = v;
        }
        nsamp += n;
    }
    t1 = esp_timer_get_time();

    for (int i = 0; i < BUF; i++) {
        int dup = 0;
        for (int j = 0; j < i; j++) {
            if (first[j] == first[i]) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            distinct++;
        }
    }

    ESP_LOGW(TAG, "%s: 峰值 %ld, RMS %ld, DC %ld, 过零率 %lu Hz, 前%u样本不同取值 %d, 读 %d 样本耗 %lld ms",
             tag, (long)peak, (long)(int32_t)sqrt((double)sumsq / N),
             (long)(dc_sum / N), (unsigned long)(zc * AUDIO_SAMPLE_RATE / N),
             (unsigned)BUF, distinct, nsamp, (long long)((t1 - t0) / 1000));
}

/* 诊断用的原始立体声缓冲：能同时看到 ASDOUT 两个槽的内容 */
static int16_t s_diag_rx[AUDIO_CHUNK_SAMPLES * AUDIO_CODEC_CHANNELS];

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

/* 斜坡：第 i 个样本 = i*16（i 取 0..2047，值两两不同且都是 16 的倍数）。
   周期 2048 对 = 128ms。 */
#define RAMP_LEN 2048
#define RAMP_STEP 16

/**
 * @brief 交错写读回环：写一段斜坡到 DAC，立刻读回同样多的样本。
 *
 * RX 的 DMA 环只有 16×320 帧 = 5120 对 = 320ms。若「写满再读」，
 * 环里留下的是最早写进去的数据而不是刚写的，之前的测试就是这么误判的。
 * 这里每轮写 256 对（16ms）就立刻读 256 对，环永不溢出，读到的就是刚写的。
 *
 * 斜坡每 16 个 LSB 递增、周期 2048 对（128ms），所以两个判据都与相位无关：
 *   - 相邻样本差值恒为 +16 → 数字链路逐比特正确；
 *   - 每个样本都是 16 的倍数且 < 32768 → 排除常数、噪声、位错位。
 */
static void audio_diag_ramp_roundtrip(const char *tag, int *out_matched, int *out_total, int *out_bad_step)
{
    enum { PAIRS = 256, ROUNDS = 48, WARMUP = 8 };

    int matched = 0, total = 0, bad_step = 0;
    int phase = 0;
    int16_t prev = 0;
    bool have_prev = false;

    for (int r = 0; r < ROUNDS; r++) {
        for (int i = 0; i < PAIRS; i++) {
            int16_t v = (int16_t)(((phase + i) % RAMP_LEN) * RAMP_STEP);
            s_tx_stereo[i * 2] = v;
            s_tx_stereo[i * 2 + 1] = v;
        }
        if (esp_codec_dev_write(s_codec, s_tx_stereo,
                                PAIRS * AUDIO_CODEC_CHANNELS * (int)sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "[回环%s] 写入失败", tag);
            break;
        }
        phase = (phase + PAIRS) % RAMP_LEN;

        if (audio_read_raw(PAIRS) != ESP_OK) {
            ESP_LOGE(TAG, "[回环%s] 读取失败", tag);
            break;
        }
        if (r < WARMUP) {
            /* 前几轮读到的是 DMA 环里的残留数据，不参与统计 */
            continue;
        }
        for (int i = 0; i < PAIRS; i++) {
            int16_t v = s_diag_rx[i * 2];   /* 左槽 */
            if (v >= 0 && (v % RAMP_STEP) == 0 && (v / RAMP_STEP) < RAMP_LEN) {
                matched++;
            }
            if (have_prev) {
                /* 斜坡回绕处会出现一次大跳变，单独容忍 */
                int16_t d = (int16_t)(v - prev);
                if (d != RAMP_STEP && d != (int16_t)(RAMP_STEP - RAMP_LEN * RAMP_STEP)) {
                    bad_step++;
                }
            }
            prev = v;
            have_prev = true;
            total++;
        }
    }

    ESP_LOGW(TAG, "[回环%s] 前8帧 L=%d,%d,%d,%d,%d,%d,%d,%d",
             tag, s_diag_rx[0], s_diag_rx[2], s_diag_rx[4], s_diag_rx[6],
             s_diag_rx[8], s_diag_rx[10], s_diag_rx[12], s_diag_rx[14]);
    ESP_LOGW(TAG, "[回环%s] %d/%d 样本是合法斜坡值，差值异常 %d 个 -> %s",
             tag, matched, total, bad_step,
             (total > 0 && matched * 2 > total && bad_step * 64 <= total)
                 ? "数字通路正常" : "数字通路异常（读回的不是我发的数据）");

    *out_matched = matched;
    *out_total = total;
    *out_bad_step = bad_step;
}

/**
 * @brief 把 I2S 接收脚切到指定 GPIO（运行时切换，用于定位问题在哪一侧）。
 *
 * GPIO12 = ES8311 的 ASDOUT（真实通路）；GPIO23 = ESP32 自己的 TX 输出脚（自环对照）。
 */
static void audio_diag_set_rx_pin(gpio_num_t pin)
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
 * @brief 数字通路回环测试。
 *
 * REG44 的 ADCDAT_SEL=6（DACL + DACR）时，ASDOUT 上应出现 DAC 的数字数据。
 * 于是「写斜坡 → 读回来」就能验证 ESP32→ES8311→ASDOUT→ESP32 整条数字链路。
 *
 * 读写必须交错进行（见 audio_diag_ramp_roundtrip），否则 RX 的 DMA 环里
 * 留下的是早先写进去的数据，会误判成「数字通路异常」。
 */
static void audio_diag_loopback(const char *tag)
{
    /* REG44 ADCDAT_SEL=6 → DACL + DACR，两个槽都是 DAC 数据 */
    esp_codec_dev_write_reg(s_codec, 0x44, 0x68);
    vTaskDelay(pdMS_TO_TICKS(20));
    int r44 = 0;
    esp_codec_dev_read_reg(s_codec, 0x44, &r44);
    ESP_LOGW(TAG, "[回环%s] 写 REG44=0x68 后读回 0x%02x", tag, r44);

    int matched = 0, total = 0, bad_step = 0;
    audio_diag_ramp_roundtrip(tag, &matched, &total, &bad_step);
}

/**
 * @brief 麦克风通路诊断（见 audio.h 的说明）。
 *
 * 第一步（数字侧）：把 RX 脚分别接到 GPIO12（ES8311 的 ASDOUT）和 GPIO23
 *   （ESP32 自己的 TX 输出脚）各跑一次回环。
 *   - GPIO23 上读回斜坡 → ESP32 的 I2S 收发通路健康；
 *   - GPIO12 上读不回斜坡 → 问题在 ES8311 侧（ASDOUT 没送出数据）。
 *
 * 第二步（模拟侧）：切换 REG14 的 LINSEL 看 ADC 输出是否变化。
 *   本板 ES8311 只有 MIC1P/MIC1N 两个模拟输入脚（MIC2 不存在），
 *   若切到 LINSEL=10（不存在的脚）输出仍完全一样，说明 ADC 核心没有在采样。
 */
void audio_diag_mic_probe(void)
{
    if (s_codec == NULL) {
        ESP_LOGE(TAG, "诊断：codec 未初始化");
        return;
    }

    ESP_LOGW(TAG, "==== 麦克风通路诊断开始 ====");

    audio_diag_set_rx_pin(BSP_PIN_I2S_DIN);
    audio_diag_loopback("RX=GPIO12 ASDOUT");

    audio_diag_set_rx_pin(BSP_PIN_I2S_DOUT);
    audio_diag_loopback("RX=GPIO23 自环对照");

    /* 恢复 RX 脚与 REG44 */
    audio_diag_set_rx_pin(BSP_PIN_I2S_DIN);
    esp_codec_dev_write_reg(s_codec, 0x44, 0x08);

    /* LINSEL 取值：0=无选择, 1=MIC1P-MIC1N, 2=MIC2P-MIC2N, 3=两对都选。
       PGAGAIN 固定 30dB（=0b1010）。 */
    esp_codec_dev_write_reg(s_codec, 0x14, 0x1A); /* LINSEL=01 MIC1P-MIC1N */
    vTaskDelay(pdMS_TO_TICKS(20));
    audio_read_stats("[LINSEL=01] MIC1P-MIC1N");

    esp_codec_dev_write_reg(s_codec, 0x14, 0x2A); /* LINSEL=10 MIC2P-MIC2N（本板无此脚） */
    vTaskDelay(pdMS_TO_TICKS(20));
    audio_read_stats("[LINSEL=10] MIC2（不存在的脚）");

    esp_codec_dev_write_reg(s_codec, 0x14, 0x0A); /* LINSEL=00 无输入选择 */
    vTaskDelay(pdMS_TO_TICKS(20));
    audio_read_stats("[LINSEL=00] 无输入选择");

    /* 恢复驱动默认：LINSEL=01，PGAGAIN=30dB */
    esp_codec_dev_write_reg(s_codec, 0x14, 0x1A);

    ESP_LOGW(TAG, "==== 麦克风通路诊断结束 ====");
}
