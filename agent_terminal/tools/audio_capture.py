#!/usr/bin/env python3
"""抓 ESP32 串口里的 PCM hex dump，还原成 WAV 并做客观分析。

用法：
    python3 tools/audio_capture.py [秒数] [输出wav路径]

板子每隔几秒会打印一次：
    === PCM BEGIN <字节数> ===
    <若干行纯 hex>
    === PCM END ===
脚本被动读 /dev/ttyACM0，把最后一个完整 dump 存成 WAV，并打印统计。
"""
import re
import sys
import time
import wave

import numpy as np

PORT = "/dev/ttyACM0"
RATE = 16000


def parse_dumps(text):
    """从串口文本里抠出所有 PCM dump。"""
    out = []
    for m in re.finditer(
        r"=== PCM BEGIN (\d+) ===\s*(.*?)\s*=== PCM END ===", text, re.S
    ):
        want = int(m.group(1))
        hexlines = [ln.strip() for ln in m.group(2).splitlines()]
        hexlines = [ln for ln in hexlines if ln and re.fullmatch(r"[0-9a-fA-F]+", ln)]
        data = bytes.fromhex("".join(hexlines))
        out.append((want, data[:want]))
    return out


def analyze(data, label):
    x = np.frombuffer(data, dtype="<i2").astype(np.float64)
    if x.size == 0:
        print(f"[{label}] 空数据")
        return
    peak = int(np.max(np.abs(x)))
    rms = float(np.sqrt(np.mean(x**2)))
    dc = float(np.mean(x))
    clipped = int(np.sum(np.abs(x) >= 32700))
    # 频谱
    n = min(x.size, 1 << 15)
    seg = x[:n] * np.hanning(n)
    spec = np.abs(np.fft.rfft(seg))
    freqs = np.fft.rfftfreq(n, 1.0 / RATE)
    total = spec.sum() + 1e-9
    top = np.argsort(spec)[-8:][::-1]
    bands = [(0, 300), (300, 3400), (3400, 8000), (8000, RATE // 2)]
    band_pct = []
    for lo, hi in bands:
        m = (freqs >= lo) & (freqs < hi)
        band_pct.append(100.0 * spec[m].sum() / total)

    print(f"[{label}] 样本 {x.size}（{x.size / RATE:.2f}s）")
    print(f"  峰值={peak}  RMS={rms:.1f}  直流={dc:.1f}  削顶样本={clipped}")
    print(f"  频段能量占比: <300Hz {band_pct[0]:.1f}% | 300-3.4k {band_pct[1]:.1f}% "
          f"| 3.4-8k {band_pct[2]:.1f}% | >8k {band_pct[3]:.1f}%")
    print("  主峰: " + ", ".join(f"{freqs[i]:.0f}Hz" for i in top if spec[i] > total * 0.01))


def main():
    seconds = int(sys.argv[1]) if len(sys.argv) > 1 else 30
    out_wav = sys.argv[2] if len(sys.argv) > 2 else "/tmp/mic_record.wav"

    import serial

    ser = serial.Serial(PORT, 115200, timeout=0.2)
    buf = []
    deadline = time.time() + seconds
    while time.time() < deadline:
        chunk = ser.read(4096)
        if chunk:
            buf.append(chunk.decode("utf-8", errors="replace"))
    ser.close()

    text = "".join(buf)
    with open("/tmp/serial_capture.log", "w") as f:
        f.write(text)

    dumps = parse_dumps(text)
    print(f"抓了 {seconds}s，解析到 {len(dumps)} 个 PCM dump")
    if not dumps:
        print("没有完整 dump，原始日志在 /tmp/serial_capture.log")
        return 1

    want, data = dumps[-1]
    with wave.open(out_wav, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(data)
    print(f"已保存 {out_wav}（{len(data)} 字节）")

    analyze(data, "麦克风录音")
    return 0


if __name__ == "__main__":
    sys.exit(main())
