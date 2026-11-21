#!/usr/bin/env python3
"""对比「原始语音」与「麦克风录到的声音」，量化音频链路的还原度。

指标：
  1. 互相关：录到的信号与原声的最大归一化相关系数（0~1，越接近 1 越忠实）
  2. 频谱对比：原声 vs 录音的各频段能量占比
  3. 削顶率、直流偏置
"""
import sys
import wave

import numpy as np

RATE = 16000
SRC_PCM = "/home/itlsl/ESP32-C5-WROOM-1/agent_terminal/main/assets/voice_test.pcm"


def read_wav(path):
    with wave.open(path, "rb") as w:
        n = w.getnframes()
        raw = w.readframes(n)
    return np.frombuffer(raw, dtype="<i2").astype(np.float64)


def bands(x):
    n = min(x.size, 1 << 15)
    seg = x[:n] * np.hanning(n)
    spec = np.abs(np.fft.rfft(seg))
    freqs = np.fft.rfftfreq(n, 1.0 / RATE)
    total = spec.sum() + 1e-9
    out = []
    for lo, hi in [(0, 300), (300, 3400), (3400, 8000), (8000, RATE // 2)]:
        m = (freqs >= lo) & (freqs < hi)
        out.append(100.0 * spec[m].sum() / total)
    peak = np.max(spec)
    top = np.argsort(spec)[-6:][::-1]
    peaks = [(freqs[i], spec[i] / peak) for i in top]
    return out, peaks


def main():
    mic_path = sys.argv[1] if len(sys.argv) > 1 else "/tmp/mic_record.wav"
    mic = read_wav(mic_path)
    src = np.fromfile(SRC_PCM, dtype="<i2").astype(np.float64)

    print(f"原声 {src.size} 样本 ({src.size/RATE:.2f}s) / 录音 {mic.size} 样本 ({mic.size/RATE:.2f}s)")

    # 互相关：把录音与原声做归一化互相关，找最佳延迟
    a = mic - mic.mean()
    b = src[: min(src.size, mic.size + 8000)] - src[: min(src.size, mic.size + 8000)].mean()
    na = np.sqrt((a * a).sum()) + 1e-9
    nb = np.sqrt((b * b).sum()) + 1e-9
    # 用 FFT 做互相关
    n = 1 << int(np.ceil(np.log2(len(a) + len(b))))
    cc = np.fft.irfft(np.fft.rfft(a, n) * np.conj(np.fft.rfft(b, n)), n)
    cc = np.concatenate([cc[-len(a) + 1:], cc[: len(a)]])
    cc = np.concatenate([cc[-2000:], cc[:2000]])
    lag = int(np.argmax(cc)) - 2000
    best = float(cc.max()) / (na * nb)
    print(f"互相关：最佳延迟 {lag} 样本 ({lag/RATE*1000:.0f} ms)，归一化相关系数 = {best:.4f}")

    # 对齐后比较
    s0 = max(0, lag)
    m0 = max(0, -lag)
    n_cmp = min(src.size - s0, mic.size - m0)
    if n_cmp > RATE:
        s = src[s0:s0 + n_cmp]
        m = mic[m0:m0 + n_cmp]
        err = s - m
        snr = 10 * np.log10((s * s).sum() / ((err * err).sum() + 1e-9))
        print(f"对齐后 SNR ≈ {snr:.1f} dB（对齐不完美时会偏低）")

    sb, sp = bands(src)
    mb, mp = bands(mic)
    print("\n频段能量占比:")
    names = ["<300Hz    ", "300-3.4kHz", "3.4-8kHz  ", ">8kHz     "]
    for i, n in enumerate(names):
        print(f"  {n}  原声 {sb[i]:5.1f}%   录音 {mb[i]:5.1f}%")
    print(f"\n原声主峰: " + ", ".join(f"{f:.0f}Hz({a*100:.0f}%)" for f, a in sp))
    print(f"录音主峰: " + ", ".join(f"{f:.0f}Hz({a*100:.0f}%)" for f, a in mp))

    print(f"\n录音：峰值={int(np.max(np.abs(mic)))} RMS={np.sqrt((mic*mic).mean()):.1f} "
          f"直流={mic.mean():.1f} 削顶={int(np.sum(np.abs(mic)>=32700))} "
          f"({100*np.sum(np.abs(mic)>=32700)/mic.size:.2f}%)")


if __name__ == "__main__":
    main()
