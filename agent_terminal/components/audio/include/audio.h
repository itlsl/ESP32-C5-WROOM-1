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

#ifdef __cplusplus
}
#endif
