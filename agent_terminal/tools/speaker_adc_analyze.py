#!/usr/bin/env python3
"""分析 ESP32 用 ADC 采到的喇叭端波形。

用法：
    python3 tools/speaker_adc_analyze.py [串口日志文件]

日志里要能看到：
    ADC[喇叭]：4096 点，采样率 xxxxx Hz，最小 xx 最大 xx，RMS xx
    === ADC BEGIN 4096 ===
    <每行 32 个 4 位十六进制样本>
    === ADC END ===

输出：
  - 峰峰值 / 直流 / RMS
  - 频谱主峰（判断是语音的谐波结构，还是残留的 PWM 方波）
  - 音频频段 vs 高频段的能量占比
"""
import re
import sys

import numpy as np


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "/tmp/serial_capture.log"
    text = open(path, errors="replace").read()

    m = re.search(r"采样率\s+([\d.]+)\s*Hz.*?最小\s+(-?\d+)\s+最大\s+(-?\d+).*?RMS\s+([\d.]+)", text)
    rate = float(m.group(1)) if m else 0.0
    if m:
        print(f"固件报告：采样率 {rate:.0f} Hz，最小 {m.group(2)} 最大 {m.group(3)} RMS {m.group(4)}")

    blocks = re.findall(r"=== ADC BEGIN (\d+) ===\s*(.*?)\s*=== ADC END ===", text, re.S)
    if not blocks:
        print("没找到 ADC dump，先跑 audio_capture.py 抓串口")
        return 1

    want, body = blocks[-1]
    vals = []
    for ln in body.splitlines():
        ln = ln.strip()
        if not ln:
            continue
        for tok in ln.split():
            if len(tok) == 4:
                vals.append(int(tok, 16))
    raw = np.array(vals[: int(want)], dtype=np.float64)
    if raw.size < 64:
        print("ADC 样本太少")
        return 1

    print(f"取到 {raw.size} 个样本，0..4095 满量程")
    print(f"  峰峰值 = {raw.max() - raw.min():.0f}  直流 = {raw.mean():.1f}  RMS = {np.sqrt((raw**2).mean()):.1f}")

    x = raw - raw.mean()
    n = x.size
    win = np.hanning(n)
    spec = np.abs(np.fft.rfft(x * win))
    freqs = np.fft.rfftfreq(n, 1.0 / rate) if rate > 0 else np.arange(spec.size)

    total = spec.sum() + 1e-9
    mx = spec.max()
    top = np.argsort(spec)[-10:][::-1]
    print("\n频谱主峰：")
    for i in top:
        if spec[i] > mx * 0.02:
            print(f"  {freqs[i]:9.0f} Hz   相对 {100*spec[i]/mx:5.1f}%")

    # 音频频段 vs 之外
    for lo, hi, name in [(0, 300, "<300Hz"), (300, 3400, "300-3.4k(语音)"),
                         (3400, 8000, "3.4-8k"), (8000, rate / 2, ">8k")]:
        if rate <= 0:
            break
        msk = (freqs >= lo) & (freqs < hi)
        if msk.any():
            print(f"  {name:<12} 能量占比 {100*spec[msk].sum()/total:5.1f}%")

    # 波形前 2ms 的形状（判断是不是方波）
    print("\n前 40 个样本：", " ".join(str(int(v)) for v in raw[:40]))


if __name__ == "__main__":
    sys.exit(main())
