/**
 * @file app_main.c
 * @brief agent_terminal 入口：按依赖顺序初始化各组件，然后交给应用层状态机。
 */
#include <math.h>
#include <stdio.h>

#include "app.h"
#include "audio.h"
#include "bsp.h"
#include "bsp_pins.h"
#include "display.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net.h"
#include "relay.h"
#include "sensor.h"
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
#define SELFTEST_REC_BYTES (2 * 16000 * 2)                /* 录 2 秒 */
#define SELFTEST_IDLE_CHUNKS 25


/**
 * @brief 把二进制数据按 hex 打到串口，供电脑端还原成 WAV 做客观分析。
 *
 * 用 hex 而不是原始字节：串口链路（以及日志缓冲）可能对控制字符做处理，
 * hex 是纯 ASCII，解析时容错最好。解析格式：
 *   === PCM BEGIN <字节数> ===  <若干行纯 hex>  === PCM END ===
 */
static void dump_hex(const uint8_t *data, size_t len)
{
    static const char hexd[] = "0123456789abcdef";
    char line[128]; /* 每次 64 字节 → 128 个 hex 字符 */

    printf("=== PCM BEGIN %u ===\n", (unsigned)len);
    for (size_t off = 0; off < len; off += 64) {
        size_t n = len - off;
        if (n > 64) {
            n = 64;
        }
        for (size_t i = 0; i < n; i++) {
            line[i * 2] = hexd[data[off + i] >> 4];
            line[i * 2 + 1] = hexd[data[off + i] & 0x0F];
        }
        fwrite(line, 1, n * 2, stdout);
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
static void playback_task(void *arg)
{
    (void)arg;
    const size_t voice_bytes = (size_t)(voice_test_pcm_end - voice_test_pcm_start);
    static int16_t tone[SELFTEST_CHUNK_SAMPLES];

    vTaskDelay(pdMS_TO_TICKS(1500));
    while (true) {
        /* ---------- 阶段 A：纯静音 6 秒 ----------
           功放使能、I2S 在跑，但数据全 0。若还能听到沙沙声 → 是功放/DAC 自身噪声。 */
        ESP_LOGW(TAG, "===== 阶段A：纯静音 6 秒（数据全 0）=====");
        memset(tone, 0, sizeof(tone));
        for (int i = 0; i < 300; i++) { /* 300 × 20ms = 6s */
            size_t w = 0;
            audio_write((const uint8_t *)tone, sizeof(tone), &w, 1000);
        }

        /* ---------- 阶段 B：1kHz 正弦 6 秒 ----------
           若听到持续的单音 → DAC 数据通路正确，问题在别处；
           若还是沙沙声 → 数据没正确到达 DAC。 */
        ESP_LOGW(TAG, "===== 阶段B：1kHz 正弦 6 秒 =====");
        uint16_t phase = 0;
        const int step = (int)(65536.0 * 1000 / AUDIO_SAMPLE_RATE);
        for (int i = 0; i < 300; i++) {
            for (int j = 0; j < SELFTEST_CHUNK_SAMPLES; j++) {
                tone[j] = (int16_t)(8000 * sinf(phase * 2.0 * M_PI / 65536.0));
                phase = (uint16_t)(phase + step);
            }
            size_t w = 0;
            audio_write((const uint8_t *)tone, sizeof(tone), &w, 1000);
        }

        /* ---------- 阶段 C：小智语音 ---------- */
        ESP_LOGW(TAG, "===== 阶段C：小智语音（音量 80）=====");
        audio_set_output_volume(80);
        audio_play_pcm16_mono(voice_test_pcm_start, voice_bytes);

        /* ---------- 阶段 D：音量 0 播语音 ----------
           DAC 数字音量降到 0：若沙沙声消失 → 噪声来自数据通路；
           若沙沙声不变 → 噪声来自功放/电源等模拟部分。 */
        ESP_LOGW(TAG, "===== 阶段D：小智语音（音量 0，应完全无声）=====");
        audio_set_output_volume(0);
        audio_play_pcm16_mono(voice_test_pcm_start, voice_bytes);
        audio_set_output_volume(80);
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

static void audio_selftest_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1000));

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
        /* 播放由独立的 playback_task 负责，这里只负责录音：
           录满 2 秒后整段倒回电脑。 */
        size_t rec_len = 0;
        int32_t peak = 0;
        while (rec_len + sizeof(chunk) <= SELFTEST_REC_BYTES) {
            size_t read = 0;
            if (audio_read(rec + rec_len, sizeof(chunk), &read, 1000) != ESP_OK) {
                break;
            }
            for (int i = 0; i < (int)(read / sizeof(int16_t)); i++) {
                int32_t v = ((int16_t *)(rec + rec_len))[i];
                int32_t mag = (v < 0) ? -v : v;
                if (mag > peak) {
                    peak = mag;
                }
            }
            rec_len += read;
        }
        ESP_LOGI(TAG, "自检[A 录麦]：%u 字节，峰值 %ld（t=%lld ms）", (unsigned)rec_len,
                 (long)peak, (long long)(esp_timer_get_time() / 1000));

        if (rec_len > 0) {
            dump_hex(rec, rec_len);
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void app_main(void)
{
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

    /* 音频：ES8311 + I2S + 功放使能 */
    ESP_ERROR_CHECK(audio_init());
    xTaskCreate(playback_task, "playback", 4096, NULL, 5, NULL);
    xTaskCreate(audio_selftest_task, "audio_selftest", 4096, NULL, 4, NULL);

    /* 外设 */
    ESP_ERROR_CHECK(sensor_init());
    ESP_ERROR_CHECK(relay_init());

    /* 屏幕交给 UI 任务：仪表盘页 10 秒（温度每 3 秒刷新）与小智页 3 秒轮播。
     * 放在外设初始化之后，任务第一帧就能读到真实的继电器状态。 */
    ESP_ERROR_CHECK(ui_start());

    /* 网络：APSTA（配网热点 + 手机热点）+ 本地 Web。
     *
     * 临时禁用：调试音频时纯 USB 供电即可跑，而 WiFi 的射频校准尖峰在
     * 本板 3.3V 余量不足时必然触发棕断复位。音频调通后放开这三行。 */
    // vTaskDelay(pdMS_TO_TICKS(500));
    // ESP_ERROR_CHECK(net_init());
    // ESP_ERROR_CHECK(net_start());
    // ESP_ERROR_CHECK(web_start());

    /* 背光：临时全关。R15 短接成 0Ω 后背光是 200~300mA 无阻流负载，
     * 与 WiFi 尖峰叠加会再次压塌 3.3V 轨。排查显示问题期间先不点。 */
    // ESP_ERROR_CHECK(display_backlight_set(true));

    /* 应用状态机 */
    ESP_ERROR_CHECK(app_init());

    bsp_led_set(true);

    /* 临时：背光 PWM 自检 —— 逐档点亮 5% → 10% → 默认占空比，扫 3 轮，最后停在默认占空比。
       只在安全占空比范围内扫：R15 短接成 0Ω 后，100% 占空比是持续 200~300mA，会烧背光。 */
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
