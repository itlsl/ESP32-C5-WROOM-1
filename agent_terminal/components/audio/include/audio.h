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

/**
 * @brief 麦克风通路对照诊断：分五步把故障定位到唯一一层（结论直接打在日志里）。
 *
 * REG44(0x44) 是数字 MUX，bit[6:4] = ADCDAT_SEL 决定 ASDOUT 上跑的是什么：
 *   0 = ADC+ADC   1 = ADC+0   2 = 0+ADC   3 = 0+0
 *   4 = DACL+ADC  5 = ADC+DACR  6 = DACL+DACR
 * 注意 0x68(ADCDAT_SEL=6) 是「DAC 输入 → ASDOUT」的数字直通，**绕过整个 ADC 调制器**，
 * 用它做回环证明不了麦克风通路。真实 ADC 数据必须用 0x08 或 0x58 才引得到 ASDOUT。
 *
 * - F0 关键寄存器实测值（0x0D/0x0E/0x14~0x1C/0x44）—— 上电默认值不靠猜，运行时读一遍。
 * - F1 扫 ADCDAT_SEL(0/1/2)：找出真实 ADC 数据落在 ASDOUT 的哪个槽。
 * - F2（核心）REG44=0x58 双槽对照：左槽是麦克风的真实 ADC 数据，右槽是自己灌进 DAC 的
 *   已知信号。**右槽正常而左槽为 0 → 故障锁定 ADC 侧**（麦克风器件/PGA/调制器/偏置），
 *   激励、槽位、传输、DSP、MUX 路由全部被排除。
 * - F3 扫 LINSEL(0~3)：四档输出完全一样 → PGA/MIC 级可疑；某档明显有信号 → 那档可用。
 * - F4 扫 PGAGAIN(0~0x0A)：RMS 随档位单调上升 → PGA 正常，顺带反推驱动的 dB 映射。
 * - F5 对比 ALC/自动静音/噪声门 开与关：关掉后电平抬升 → 是自动处理在压，纯软件问题。
 *
 * 每次采集都报「不同取值个数」：只有 1 个取值说明 ADC 输出是常量（通路没在采样），
 * 而不是「声音太小」。直方图给出幅度分布。
 */
void audio_diag_mic_probe(void);

/**
 * @brief K1 注入监测（阻塞循环）：GPIO5 输出 1kHz 方波，反复测量 ADC 能不能采到。
 *
 * 把线（串 1kΩ）从 GPIO5 接到 C4 的麦克风侧（MICP 节点），麦克风不用拆。
 * 判据是过零率：1kHz → ≈2000 Hz（ADC 通路是活的，问题在麦克风）；
 * 恒定 → 0 Hz（ES8311 的 ADC 通路本身是死的）。
 */
void audio_diag_inject_monitor(void);

#ifdef __cplusplus
}
#endif
