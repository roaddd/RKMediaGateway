#!/usr/bin/env python3
"""生成播放链路专用素材：48kHz、双声道、S16_LE、10秒，不录音、不启动播放。

仅用于验证声道、播放连续性及软件参考一致性，不代替 AEC 人声／双讲验收。
依赖 Python 3.6+ 标准库；默认保存到同目录 assets，拒绝覆盖已有文件。
"""
import argparse
import array
import hashlib
import math
from pathlib import Path
import sys
import wave


RATE = 48000
CHANNELS = 2
SECONDS = 10
AMPLITUDE = 3276  # 每声道峰值约 -20dBFS；从较低音箱音量开始，不能保证任何设备下的声压。
STEM = "playback_48k_stereo_10s"
# 起止时间、声道、起止频率；静音由未填写的区间产生。
SEGMENTS = (
    (0.5, 2.0, "left", 440.0, 440.0),
    (2.5, 4.0, "right", 660.0, 660.0),
    (4.5, 6.0, "both", 880.0, 880.0),
    (6.5, 9.5, "both", 300.0, 3000.0),
)


def make_pcm():
    """按已知时间段生成交错左右声道，各发声段加入20ms淡入淡出，避免硬切换爆音。"""
    samples = array.array("h", [0]) * (RATE * CHANNELS * SECONDS)
    first = 0
    count = 0
    slope = 0.0
    elapsed = 0.0
    envelope = 0.0
    value = 0
    fade_frames = RATE // 50

    for start, end, channel, f0, f1 in SEGMENTS:
        first = round(start * RATE)
        count = round((end - start) * RATE)
        slope = (f1 - f0) / (end - start)
        for index in range(count):
            elapsed = index / RATE
            envelope = min(1.0, index / fade_frames, (count - 1 - index) / fade_frames)
            # 线性扫频使用频率积分生成相位，不能直接把 f(t)*t 当作相位。
            value = round(AMPLITUDE * envelope * math.sin(2 * math.pi *
                          (f0 * elapsed + 0.5 * slope * elapsed * elapsed)))
            if channel in ("left", "both"):
                samples[(first + index) * CHANNELS] = value
            if channel in ("right", "both"):
                samples[(first + index) * CHANNELS + 1] = value
    if sys.byteorder != "little":
        samples.byteswap()
    return samples.tobytes()


def main():
    """创建可直接交给测试程序的裸PCM，以及采样内容完全相同的WAV试听版。"""
    parser = argparse.ArgumentParser(description=__doc__)
    args = None
    output = None
    pcm_path = None
    wav_path = None
    pcm = b""
    parser.add_argument("--output-dir", type=Path, default=Path(__file__).resolve().parent / "assets")
    args = parser.parse_args()
    output = args.output_dir
    pcm_path = output / (STEM + ".pcm")
    wav_path = output / (STEM + ".wav")
    if pcm_path.exists() or wav_path.exists():
        print("[ERROR] output already exists; choose a new --output-dir", file=sys.stderr)
        return 1
    try:
        pcm = make_pcm()
        output.mkdir(parents=True, exist_ok=True)
        with pcm_path.open("xb") as stream:
            stream.write(pcm)
        with wav_path.open("xb") as target:
            with wave.open(target, "wb") as stream:
                stream.setnchannels(CHANNELS)
                stream.setsampwidth(2)
                stream.setframerate(RATE)
                stream.writeframes(pcm)
        # 从成品文件回读，验证WAV没有改变PCM，而不是只相信生成流程返回成功。
        with wave.open(str(wav_path), "rb") as stream:
            if (stream.getnchannels(), stream.getsampwidth(), stream.getframerate(), stream.getnframes()) != (2, 2, RATE, RATE * SECONDS):
                raise ValueError("unexpected WAV format")
            if stream.readframes(RATE * SECONDS) != pcm:
                raise ValueError("WAV payload differs from PCM")
        for path in (pcm_path, wav_path):
            print("[OK]", str(path), "bytes=" + str(path.stat().st_size),
                  "sha256=" + hashlib.sha256(path.read_bytes()).hexdigest())
    except (OSError, ValueError, wave.Error) as error:
        print("[ERROR] fixture generation failed: " + str(error), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
