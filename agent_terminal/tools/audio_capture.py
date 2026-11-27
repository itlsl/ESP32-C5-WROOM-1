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
    # 不同取值个数：只有 1 个说明 ADC 输出是常量（采集通路没在采样），
    # 而不是「声音太小」。这是区分「通路死了」和「电平低」的关键判据。
    distinct = int(np.unique(x).size)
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
    print(f"  不同取值个数={distinct}"
          f"{'   ← 只有 1 个：ADC 输出是常量，采集通路没在采样' if distinct == 1 else ''}")
    # 幅度直方图（对数分桶，与固件里的口径一致）
    mag = np.abs(x).astype(np.int64)
    buckets = []
    for b in range(17):
        lo = 0 if b == 0 else (1 << (b - 1))
        hi = (1 << b) - 1
        cnt = int(np.sum((mag >= lo) & (mag <= hi)))
        if cnt:
            buckets.append(f"|v| {lo}~{hi}: {cnt}")
    print("  幅度直方图: " + ("; ".join(buckets) if buckets else "（空）"))
    print(f"  频段能量占比: <300Hz {band_pct[0]:.1f}% | 300-3.4k {band_pct[1]:.1f}% "
          f"| 3.4-8k {band_pct[2]:.1f}% | >8k {band_pct[3]:.1f}%")
    print("  主峰: " + ", ".join(f"{freqs[i]:.0f}Hz" for i in top if spec[i] > total * 0.01))


def read_log_file(path):
    """从已有的串口日志文件里分析（配合 tmux 抓日志用，不占串口）。"""
    text = open(path, errors="replace").read()
    dumps = parse_dumps(text)
    print(f"日志 {path}：解析到 {len(dumps)} 个 PCM dump")
    if not dumps:
        print("没有完整 dump，检查日志里有没有 '=== PCM BEGIN' / '=== PCM END ==='")
        return 1
    want, data = dumps[-1]
    out_wav = sys.argv[2] if len(sys.argv) > 2 else "/tmp/mic_record.wav"
    with wave.open(out_wav, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(data)
    print(f"已保存 {out_wav}（{len(data)} 字节）")
    analyze(data, "麦克风录音")
    return 0


def main():
    # --file <日志>  从已有日志分析，不抢串口
    if len(sys.argv) >= 2 and sys.argv[1] == "--file":
        return read_log_file(sys.argv[2])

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
