/**
 * @file app_main.c
 * @brief agent_terminal 入口：按依赖顺序初始化各组件，然后交给应用层状态机。
 */
#include <math.h>
#include <stdio.h>

#include "agent.h"
#include "app.h"
#include "audio.h"
#include "bsp.h"
#include "bsp_pins.h"
#include "display.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "llm.h"
#include "net.h"
#include "relay.h"
#include "sensor.h"
#include "taskmgr.h"
#include "ui.h"
#include "web.h"

static const char *TAG = "app_main";

/* 上一次启动是不是棕断复位（9）。棕断后跳过播放阶段，避免无限崩溃循环。 */
static bool s_prev_brownout;

/* ------------------------------------------------------------ 音频自检 */

/* 嵌入的测试语音：小智的中文提示音，16kHz / 16bit / 单声道 PCM */
extern const uint8_t voice_test_pcm_start[] asm("_binary_voice_test_pcm_start");
extern const uint8_t voice_test_pcm_end[]   asm("_binary_voice_test_pcm_end");

#define SELFTEST_CHUNK_SAMPLES 320                        /* 20ms @16kHz */
#define SELFTEST_REC_BYTES (1 * 16000 * 2)                /* 每次录 1 秒 */

/* 是否把录音 hex dump 到串口。32KB 数据在 115200 下要灌 64KB 文本、耗时约 6 秒，
   会把串口占满、拖慢其它任务。调麦克风时打开，用来还原 WAV 试听；
   平时听音测试关掉。 */
#define SELFTEST_DUMP_PCM 1

/* 电平超过此阈值才转储 PCM。低于它说明麦克风没收到声音，
   转储出来只是一片常数，浪费串口带宽也没意义。 */
#define SELFTEST_IDLE_CHUNKS 25

/* PCM 只转储一次：每轮录音都会往串口灌 64KB 文本（1 秒 = 32KB 原始），
   反复转储会把日志冲垮。 */
static bool s_pcm_dumped;


/**
 * @brief 把二进制数据按 hex 打到串口，供电脑端还原成 WAV 做客观分析。
 *
 * 用 hex 而不是原始字节：串口链路（以及日志缓冲）可能对控制字符做处理，
 * hex 是纯 ASCII，解析时容错最好。解析格式：
 *   === PCM BEGIN <字节数> ===
 *   <偏移> <hex>        ← 每行 64 字节，行首偏移用于校验有无丢行
 *   === PCM END ===
 */
static void dump_hex(const uint8_t *data, size_t len)
{
    static const char hexd[] = "0123456789abcdef";
    char line[160]; /* 6 位偏移 + 空格 + 128 个 hex 字符 */

    printf("=== PCM BEGIN %u ===\n", (unsigned)len);
    for (size_t off = 0; off < len; off += 64) {
        size_t n = len - off;
        if (n > 64) {
            n = 64;
        }
        int pos = snprintf(line, sizeof(line), "%06x ", (unsigned)off);
        for (size_t i = 0; i < n; i++) {
            line[pos + i * 2] = hexd[data[off + i] >> 4];
            line[pos + i * 2 + 1] = hexd[data[off + i] & 0x0F];
        }
        fwrite(line, 1, (size_t)(pos + (int)n * 2), stdout);
        fputc('\n', stdout);
    }
    printf("=== PCM END ===\n");
    fflush(stdout);
}


/**
 * @brief 独立的播放任务：不停地播小智语音。
 *
 * 播放必须和录麦分开跑：之前在一个循环里「写 20ms → 读 20ms」，
 * 读操作会占住 CPU，TX 队列一旦欠载，DAC 收到的就是断帧，喇叭里只有噪声。
 * 播放任务优先级更高，保证 TX 一直有数据可发。
 */
static void __attribute__((unused)) playback_task(void *arg)
{
    (void)arg;
    static int16_t tone[SELFTEST_CHUNK_SAMPLES];
    memset(tone, 0, sizeof(tone)); /* 全程只喂零数据，不提任何内容 */

    vTaskDelay(pdMS_TO_TICKS(1500));
    while (true) {
        /* 这一段只回答一个问题：沙沙声是 DAC 出来的，还是功放自己出来的？
           DAC 硬静音（REG31 静音位）时如果沙沙照旧 → 与 DAC 无关，是功放/电源。 */

        ESP_LOGW(TAG, "===== 静音段 15 秒：DAC 未静音，数据全 0 =====");
        audio_set_output_mute(false);
        audio_set_output_volume(AUDIO_DEFAULT_OUT_VOL);
        for (int i = 0; i < 750; i++) { /* 750 × 20ms = 15s */
            size_t w = 0;
            audio_write((const uint8_t *)tone, sizeof(tone), &w, 1000);
        }

        ESP_LOGW(TAG, "===== 静音段 15 秒：DAC 硬静音（REG31 静音位）=====");
        audio_set_output_mute(true);
        for (int i = 0; i < 750; i++) { /* 750 × 20ms = 15s */
            size_t w = 0;
            audio_write((const uint8_t *)tone, sizeof(tone), &w, 1000);
        }
    }
}

/**
 * @brief 音频自检循环：录麦 → 播小智语音并同步录音 → hex dump 录音。
 *
 * 目的有两个：
 * 1. 让人直接听喇叭，判断音质干不干净；
 * 2. 把麦克风录到的 PCM 倒回电脑做客观分析（频谱 / RMS / 削顶 / 直流），
 *    不靠耳朵也能判断输出链路有没有 PWM 载波泄漏和失真。
 *
 * 循环执行，方便电脑端被动抓串口。
 */

/**
 * @brief 诊断任务：跑完麦克风通路诊断后阻塞住，让录音任务独占后续时间。
 */
static volatile bool s_diag_done;

static void __attribute__((unused)) audio_diag_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    ESP_LOGW(TAG, "===== 麦克风通路对照诊断开始，全程约 20 秒 =====");
    audio_diag_mic_probe();
    s_diag_done = true;
    ESP_LOGW(TAG, "===== 诊断结束，进入注入监测（把线接到 C4 麦克风侧即可）=====");
    audio_diag_inject_monitor();
}

static void __attribute__((unused)) audio_selftest_task(void *arg)
{
    (void)arg;
    /* 等诊断任务跑完：两者都读同一个 I2S RX 通道，并发会互相抢数据。 */
    while (!s_diag_done) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    vTaskDelay(pdMS_TO_TICKS(1500));

    int16_t chunk[SELFTEST_CHUNK_SAMPLES];
    uint8_t *rec = heap_caps_malloc(SELFTEST_REC_BYTES, MALLOC_CAP_INTERNAL);
    if (rec == NULL) {
        ESP_LOGE(TAG, "自检：录音缓冲分配失败");
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "自检：录音缓冲 %u 字节，剩余堆 %u", (unsigned)SELFTEST_REC_BYTES,
             (unsigned)esp_get_free_heap_size());

    while (true) {
        ESP_LOGW(TAG, "===== 开始录音 %u 字节（请对着麦克风说话）=====", (unsigned)SELFTEST_REC_BYTES);
        size_t rec_len = 0;
        while (rec_len + sizeof(chunk) <= SELFTEST_REC_BYTES) {
            size_t read = 0;
            if (audio_read(rec + rec_len, sizeof(chunk), &read, 1000) != ESP_OK) {
                ESP_LOGE(TAG, "自检：audio_read 失败（已录 %u 字节）", (unsigned)rec_len);
                break;
            }
            rec_len += read;
        }

        const size_t nsamp = rec_len / sizeof(int16_t);
        const int16_t *s = (const int16_t *)rec;
        int32_t peak = 0;
        int64_t sum = 0, sumsq = 0;
        uint32_t zero_cross = 0;
        for (size_t i = 0; i < nsamp; i++) {
            int32_t v = s[i];
            int32_t mag = (v < 0) ? -v : v;
            if (mag > peak) {
                peak = mag;
            }
            sum += v;
            sumsq += (int64_t)v * v;
            if (i > 0 && ((s[i - 1] < 0) != (v < 0))) {
                zero_cross++;
            }
        }
        int32_t dc = nsamp ? (int32_t)(sum / (int64_t)nsamp) : 0;
        int32_t rms = nsamp ? (int32_t)sqrt((double)sumsq / (double)nsamp) : 0;
        uint32_t zcr = nsamp ? (uint32_t)(zero_cross * AUDIO_SAMPLE_RATE / nsamp) : 0;

        ESP_LOGW(TAG, "自检[录麦]：%u 字节 / %u 样本，峰值 %ld，RMS %ld，DC %ld，过零率 %lu Hz（t=%lld ms）",
                 (unsigned)rec_len, (unsigned)nsamp, (long)peak, (long)rms, (long)dc,
                 (unsigned long)zcr, (long long)(esp_timer_get_time() / 1000));
        if (rec_len == 0) {
            ESP_LOGE(TAG, "自检：完全没有读到数据");
        } else if (peak <= 8) {
            ESP_LOGW(TAG, "自检：电平极低（峰值 <= 8 LSB），麦克风没有有效信号");
        } else if (peak >= 32000) {
            ESP_LOGW(TAG, "自检：接近削顶（峰值 >= 32000），需要降低输入增益");
        } else {
            ESP_LOGI(TAG, "自检：录音电平正常");
        }

#if SELFTEST_DUMP_PCM
        /* 电平再低也要转储 —— 恰恰是「读到一片常数」时最需要看到原始数据。
           只转储第一轮，避免把串口冲垮。 */
        if (!s_pcm_dumped && rec_len > 0) {
            s_pcm_dumped = true;
            ESP_LOGW(TAG, "自检：转储 PCM（%u 字节），峰值 %ld，RMS %ld，供电脑端做频谱分析",
                     (unsigned)rec_len, (long)peak, (long)rms);
            dump_hex(rec, rec_len);
        }
#endif

        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/**
 * @brief 用 PCNT 硬件计数器测某个 GPIO 上的实际方波频率（Hz）。
 *
 * 用来验证 I2S 的三根时钟线（MCLK/BCLK/LRCK）到底跑在多少 Hz —— 不需要示波器。
 * 引脚本来就是 I2S 的输出，这里把它同时打开输入通路，用 PCNT 边沿计数，
 * 不会影响原来的输出电平。
 */
static uint32_t measure_freq_hz(gpio_num_t pin, uint32_t ms, int *out_count)
{
    /* 只打开输入缓冲。千万别用 gpio_set_direction(GPIO_MODE_INPUT_OUTPUT)：
       它内部调 gpio_output_enable() → gpio_hal_matrix_out_default()，
       会把脚从 I2S/LEDC 这类外设手里抢回来（变回普通 GPIO 输出），
       此后脚上就是静止电平，测出来恒为 0。 */
    gpio_input_enable(pin);

    /* PCNT 的计数器是 16 位的：硬件的 high_limit 只能到 32767，
       填更大的值配置直接失效、计不出来（会得到 0）。
       真正要靠 flags.accum_count —— 计数到达上限时「累加」而不是清零，
       否则几毫秒内沿数超过上限后读到的只是回绕余数，频率会算成几倍的错值。 */
    pcnt_unit_config_t ucfg = {
        .high_limit = 32767,
        .low_limit = -32768,
        .flags.accum_count = 1,
    };
    pcnt_unit_handle_t unit = NULL;
    esp_err_t err = pcnt_new_unit(&ucfg, &unit);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PCNT 建单元失败: %d", err);
        return 0;
    }
    pcnt_chan_config_t ccfg = { .edge_gpio_num = pin, .level_gpio_num = -1 };
    pcnt_channel_handle_t ch = NULL;
    err = pcnt_new_channel(unit, &ccfg, &ch);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PCNT 建通道失败: %d", err);
        pcnt_del_unit(unit);
        return 0;
    }
    /* 加毛刺滤波：引脚上的振铃会被当成多个边沿，导致读数偏大（MCLK 实测偏 1.4 倍就是这个）。
       40ns 对 4MHz（周期 244ns）足够安全。 */
    pcnt_glitch_filter_config_t filter = { .max_glitch_ns = 40 };
    pcnt_unit_set_glitch_filter(unit, &filter);
    pcnt_channel_set_edge_action(ch, PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_HOLD);
    pcnt_channel_set_level_action(ch, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_KEEP);
    pcnt_unit_enable(unit);
    pcnt_unit_clear_count(unit);
    pcnt_unit_start(unit);
    /* 用 esp_timer 量真实经过时间：vTaskDelay 会超时不少（实测 20ms 实际睡到 36ms），
       按标称时长算会让频率整体偏大，必须用实测时间差做分母。 */
    int64_t t0 = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(ms));
    int64_t t1 = esp_timer_get_time();
    pcnt_unit_stop(unit);

    int c = 0;
    pcnt_unit_get_count(unit, &c);
    pcnt_del_channel(ch);
    pcnt_del_unit(unit);

    if (out_count) {
        *out_count = c;
    }
    int64_t dt_us = t1 - t0;
    if (dt_us <= 0) {
        return 0;
    }
    return (uint32_t)((int64_t)c * 1000000 / dt_us);
}

/* 原先这里有个 PCNT 自检：用 LEDC 在 GPIO4 上注入 100kHz 方波，验证 measure_freq_hz()
   本身准不准。GPIO4 现在是 CN1 上的 NTC 温度传感器输入（ADC1_CH3），
   LEDC 输出会把分压电压覆盖成方波，ADC 只能读到 0V/3.3V —— 自检已删除。 */


/**
 * @brief 打印 I2S 三根时钟线的实测频率，并与期望值对比。
 */
static void log_i2s_clock_truth(void)
{
    int c = 0;
    /* 每次测量时长按「计数不超过 PCNT 上限 65000」来选：MCLK 最快，测 2ms。
       注意 MCLK 引脚有振铃会被数出多个沿，这行只能当旁证；
       权威值是 IDF 初始化时 I2S_IF 打的 INFO 日志（sample_rate_hz × mclk_multiple）。 */
    uint32_t mclk = measure_freq_hz(BSP_PIN_I2S_MCLK, 2, &c);
    ESP_LOGW(TAG, "实测 MCLK(GPIO%d) = %" PRIu32 " Hz（期望 4096000 = 16000×256，"
                  "以 I2S_IF 的 INFO 日志为准）", BSP_PIN_I2S_MCLK, mclk);
    uint32_t bclk = measure_freq_hz(BSP_PIN_I2S_BCLK, 20, &c);
    ESP_LOGW(TAG, "实测 BCLK(GPIO%d) = %" PRIu32 " Hz（期望 512000）", BSP_PIN_I2S_BCLK, bclk);
    uint32_t lrck = measure_freq_hz(BSP_PIN_I2S_LRCLK, 500, &c);
    ESP_LOGW(TAG, "实测 LRCK(GPIO%d) = %" PRIu32 " Hz（期望 16000，500ms 计 %d 个沿）",
             BSP_PIN_I2S_LRCLK, lrck, c);
}

void app_main(void)
{
    /* 让 I2S 驱动把内部算出来的 sclk/mclk/bclk 真实值打出来，
       排查音频时不用示波器也能核对时钟。 */
    esp_log_level_set("i2s_std", ESP_LOG_DEBUG);

    ESP_LOGI(TAG, "==== agent_terminal 启动 ====");
    s_prev_brownout = (esp_reset_reason() == ESP_RST_BROWNOUT);
    ESP_LOGI(TAG, "复位原因 %d（9=棕断）%s", (int)esp_reset_reason(),
             s_prev_brownout ? " → 跳过播放阶段" : "");

    /* 板级：LED、按键、共享 I2C 总线 */
    ESP_ERROR_CHECK(bsp_init());

    /* 显示屏：排在音频之前，先把屏幕通路验证掉 */
    if (display_init() == ESP_OK) {
        ESP_LOGI(TAG, "显示屏初始化完成");
    } else {
        ESP_LOGE(TAG, "显示屏初始化失败，继续启动以便观察日志");
    }

    /* 音频：ES8311 + I2S + 功放使能。
     *
     * 音频是可选外设，失败不能拖垮整机：ES8311 不应答时这里 abort 会让芯片
     * 反复复位（表现为屏幕一闪一闪），继电器 / Web / 模型全都用不了。
     * 2026-12-01：这块板上 ES8311 完全不应答（I2C 读写全失败），改成失败即跳过。 */
    if (audio_init() == ESP_OK) {
        audio_dump_regs(); /* 把 ES8311 实际寄存器状态打出来，对照数据手册核对 */
        log_i2s_clock_truth(); /* 实测 MCLK/BCLK/LRCK 频率，排除时钟问题 */
    } else {
        ESP_LOGE(TAG, "音频初始化失败，跳过音频功能（其余功能照常启动）");
    }
    /* 调试麦克风期间只跑录音，排除播放干扰：
       - audio_diag_echo_zero() 会改写 REG44 并占用 TX，关闭；
       - playback_task 会持续占用 TX，关闭。 */
    // audio_diag_echo_zero();
    // xTaskCreate(playback_task, "playback", 4096, NULL, 5, NULL);
    /* 诊断单独放一个任务：app_main 的栈只有 3584 字节，跑不动诊断里的缓冲区。
     *
     * 2026-11-27：麦克风芯片已损毁（等新板子回来再开发麦克风），这两个诊断任务
     * 常驻的代价是 **40KB 堆**（自检的 1 秒录音缓冲 32KB + 两个任务栈 8KB），
     * 而且 inject_monitor 是死循环，一直在刷日志。
     * 堆被吃掉后 PSA 的密钥库就放不下公钥 → TLS 握手时
     * `mbedtls_x509_crt_parse_der()` 报 -141（PSA_ERROR_STORAGE_FAILURE），
     * 页面表现为「连不上模型服务」。要调麦克风时把下面两行放回来。 */
    // xTaskCreate(audio_diag_task, "audio_diag", 4096, NULL, 5, NULL);
    // xTaskCreate(audio_selftest_task, "audio_selftest", 4096, NULL, 5, NULL);

    /* 外设 */
    ESP_ERROR_CHECK(sensor_init());
    ESP_ERROR_CHECK(relay_init());

    /* 屏幕交给 UI 任务：仪表盘页 10 秒（温度每 3 秒刷新）与小智页 3 秒轮播。
     * 放在外设初始化之后，任务第一帧就能读到真实的继电器状态。 */
    ESP_ERROR_CHECK(ui_start());

    /* 网络：APSTA（配网热点 + 手机热点）+ 本地 Web。
     *
     * 供电注意：WiFi 射频校准（phy_init）的瞬时电流尖峰会压塌 3.3V 轨导致棕断复位，
     * 已通过 sdkconfig 的 CONFIG_ESP_PHY_RF_CAL_NONE 跳过运行时校准来规避
     * （eFuse 里有出厂 RF 数据）。若要改回 PARTIAL/FULL，必须先补足供电余量。 */
    vTaskDelay(pdMS_TO_TICKS(500));
    ESP_ERROR_CHECK(net_init());
    ESP_ERROR_CHECK(net_start());

    /* 任务模块：定时/条件/流程三类任务 + 调度器。
     * 放在 net_init 之后 —— 任务表存在 NVS 里，NVS 要先初始化好。
     * 时间源由 net 的 SNTP 提供（没校过时 net_time_now() 返回 -1，
     * 那时定时任务建不了，条件任务不受影响）。 */
    ESP_ERROR_CHECK(task_init());
    task_set_now_cb(net_time_now);

    /* 智能体：模型客户端 + 会话编排。
     * 放在 net_init 之后 —— API Key 存在 NVS 里，NVS 要先初始化好。
     * 没有配 Key 也能启动，只是聊天那边会提示先配置。 */
    ESP_ERROR_CHECK(llm_init());
    ESP_ERROR_CHECK(agent_init());

    ESP_ERROR_CHECK(web_start());

    /* 背光：R15 已换成 5.1Ω，满占空比约 60mA（屏的 IF 规格内），
     * 之前「0Ω 短接 → 200~300mA 压塌 3.3V 轨」的顾虑已解除。 */
    ESP_ERROR_CHECK(display_backlight_set(true));

    /* 应用状态机 */
    ESP_ERROR_CHECK(app_init());

    bsp_led_set(true);

    /* 临时：背光 PWM 自检 —— 逐档点亮 5% → 10% → 默认占空比，扫 3 轮，最后停在默认占空比。
       排查用，正式固件不需要；R15 换 5.1Ω 后已经可以全量程扫了。 */
    // static const uint8_t duties[] = {5, 10, BSP_BACKLIGHT_DEFAULT_DUTY};
    // for (int round = 0; round < 3; round++) {
    //     for (int i = 0; i < 3; i++) {
    //         ESP_ERROR_CHECK(bsp_backlight_set_duty(duties[i]));
    //         vTaskDelay(pdMS_TO_TICKS(600));
    //     }
    // }
    // ESP_ERROR_CHECK(bsp_backlight_set_duty(BSP_BACKLIGHT_DEFAULT_DUTY));

    ESP_LOGI(TAG, "==== 初始化完成 ====");
}
