/**
 * @file audio.h
 * @brief 音频通路：麦克风采集(ES8311 ADC) 与 扬声器播放(ES8311 DAC → NS4150B)。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 采样参数：16kHz / 单声道 / 16bit，语音识别与合成的常用档位 */
#define AUDIO_SAMPLE_RATE 16000
#define AUDIO_CHANNELS 1
#define AUDIO_BITS_PER_SAMPLE 16
#define AUDIO_SAMPLE_BYTES (AUDIO_CHANNELS * AUDIO_BITS_PER_SAMPLE / 8)

/* 默认输出音量（0~100）。100 对应 DAC 寄存器 0xBF = 0dB。
   本板满量程 PCM 从 DAC 到喇叭约 0.98 Vrms（8Ω 上 0.12W），远低于 NS4150B 的
   3W/4Ω 能力，留有约 4.6dB 余量，所以默认直接给 100；嫌吵再往下调。 */
#define AUDIO_DEFAULT_OUT_VOL 100

/* 诊断开关：ES8311 内部数字回声自测（默认关闭，排查完要改回 0）。
 * 打开后 REG44 的 ADCDAT_SEL 设为 6，ASDOUT 直接输出 DAC 收到的数字数据，
 * 于是 ESP32 可以把「发给 codec 的数据」原样读回来，验证 codec 的 I2S 接收、
 * 字长与位对齐是否正确。配合 playback_task 发锯齿波，任何位错位都一目了然。
 * 详细说明见 audio.c。 */
#define AUDIO_DIAG_CODEC_ECHO 0

/** 初始化音频通路（ES8311 寄存器配置 + I2S 收发通道 + 功放使能）。 */
esp_err_t audio_init(void);

/** 打开 / 关闭音频通路（含麦克风采集与扬声器播放）。 */
esp_err_t audio_set_enabled(bool enabled);

/** 读取麦克风 PCM 数据，返回实际读到的字节数。 */
esp_err_t audio_read(uint8_t *buf, size_t len, size_t *out_read, uint32_t timeout_ms);

/** 写入扬声器 PCM 数据，返回实际写出的字节数。 */
esp_err_t audio_write(const uint8_t *buf, size_t len, size_t *out_written, uint32_t timeout_ms);

/** 播放一段 16bit 单声道 PCM（采样率必须是 AUDIO_SAMPLE_RATE），阻塞直到播完。 */
esp_err_t audio_play_pcm16_mono(const uint8_t *pcm, size_t bytes);

/** 把 ES8311 的全部寄存器打到日志里，用于排查模拟通路。 */
void audio_dump_regs(void);

/** 设置麦克风输入音量（ES8311 ADC 数字音量，0~100 对应 -30dB~+30dB）。 */
esp_err_t audio_set_input_volume(int volume);

/** 设置扬声器音量（ES8311 DAC 数字音量，0~100 对应 -30dB~+30dB）。 */
esp_err_t audio_set_output_volume(int volume);

/** 回声自检：发全 0 数据，统计 DAC 实际收到的内容。 */
esp_err_t audio_diag_echo_zero(void);

/** 硬静音 DAC（写 REG31 的 DAC 静音位，比音量 0 更彻底，用于区分噪声来源）。 */
esp_err_t audio_set_output_mute(bool mute);

/** 麦克风通路三段式诊断（见 audio.c 实现）：
 *  1. DAC 斜坡回环 —— 验证 ESP32→ES8311→ASDOUT→ESP32 数字通路是否逐比特正确；
 *  2. ADC 正常读数 —— 记录 MIC1P-MIC1N 差分输入下的输出统计；
 *  3. ADC 无输入选择 —— 若输出与第 2 步完全一致，说明 ADC 通路本身是死的，
 *     与麦克风/模拟前端无关。
 * 结论直接打在日志里。 */
void audio_diag_mic_probe(void);

#ifdef __cplusplus
}
#endif
