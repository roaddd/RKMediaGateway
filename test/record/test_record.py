"""Linux host regression for the recorder via real H.264, HEVC and raw AAC packets."""

import json
import os
import re
import subprocess
import tempfile
import time
from pathlib import Path


def run(*args, **kwargs):
    if kwargs.pop("capture_output", False):
        kwargs["stdout"] = subprocess.PIPE
        kwargs["stderr"] = subprocess.PIPE
    return subprocess.run(args, check=True, **kwargs)


def packets(video, audio, hevc=False):
    """Return timestamped Annex-B access units and AAC frames without ADTS."""
    aud = rb"\x46\x01" if hevc else rb"\x09"
    starts = [m.start() for m in re.finditer(rb"\x00\x00(?:\x00)?\x01" + aud, video)]
    ends = starts[1:] + [len(video)]
    assert len(starts) == 60, len(starts)
    result = [
        (i * 100_000, "V", video[start:end])
        for i, (start, end) in enumerate(zip(starts, ends))
    ]
    pos = index = 0
    while pos < len(audio):
        assert audio[pos] == 0xFF and audio[pos + 1] & 0xF0 == 0xF0
        frame_size = ((audio[pos + 3] & 3) << 11) | (audio[pos + 4] << 3)
        frame_size |= audio[pos + 5] >> 5
        header_size = 7 if audio[pos + 1] & 1 else 9
        result.append(
            (index * 1024 * 1_000_000 // 48_000, "A", audio[pos + header_size:pos + frame_size])
        )
        pos += frame_size
        index += 1
    return sorted(result, key=lambda packet: (packet[0], packet[1] != "V"))


def verify(path, expected_frames=None, codec="h264"):
    """Use an independent demuxer and decoder to verify both tracks."""
    probe = run("ffprobe", "-v", "error", "-count_frames", "-show_streams",
                "-select_streams", "v:0", "-of", "json", path, capture_output=True)
    stream = json.loads(probe.stdout)["streams"][0]
    assert stream["codec_name"] == codec, stream
    assert stream["codec_tag_string"] == ("hvc1" if codec == "hevc" else "avc1"), stream
    if expected_frames is not None:
        assert int(stream["nb_read_frames"]) == expected_frames, stream
    run("ffmpeg", "-v", "error", "-xerror", "-i", path,
        "-map", "0:v:0", "-map", "0:a:0", "-f", "null", "-")


def write_fixture(path, video, audio, hevc=False):
    """保存由 AUD 分隔的访问单元和 AAC 帧，供生产录像接口消费。"""
    with path.open("wb") as output:
        for pts, kind, data in packets(video, audio, hevc):
            output.write(f"{kind} {pts} {len(data)}\n".encode())
            output.write(data)


def test_hevc(root, driver, audio):
    """用独立 HEVC 编码器生成输入，验证每个切片都能独立解码。"""
    video = run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x120:rate=10",
                "-t", "6", "-c:v", "libx265", "-pix_fmt", "yuv420p", "-bf", "0",
                "-x265-params",
                "keyint=10:min-keyint=10:scenecut=0:open-gop=0:bframes=0:aud=1:repeat-headers=1:pools=1:frame-threads=1",
                "-f", "hevc", "-", capture_output=True).stdout
    fixture = root / "feed_hevc"
    write_fixture(fixture, video, audio, hevc=True)
    target = root / "hevc"
    run(driver, fixture, target, "0", "0", env={**os.environ, "RKMEDIA_RECORD_FIXTURE_CODEC": "hevc"})
    files = sorted(target.glob("*/*.mp4"))
    assert len(files) == 3, files
    for file in files:
        verify(file, 20, "hevc")
    print("PASS: three independent hvc1 + AAC segments decoded all 60 HEVC frames")


def test(root):
    repo = Path(__file__).resolve().parents[2]
    fixture = root / "feed"
    driver = root / "record_fixture"
    run("cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-pthread",
        "-I", repo / "bussiness/record/inc", "-I", repo / "bussiness/mediaCore/inc",
        "-I", repo / "bussiness/audioEncoder/inc", "-I", repo / "thirdparty/logger/inc",
        repo / "test/record/record_fixture.c", repo / "test/ipcam/testLogger.c",
        repo / "bussiness/record/src/record.c", repo / "bussiness/record/src/fmp4Muxer.c",
        repo / "bussiness/record/src/recordStorage.c",
        repo / "bussiness/mediaCore/src/mediaPacket.c",
        repo / "bussiness/mediaCore/src/mediaHevc.c", "-o", driver)
    video = run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x120:rate=10",
                "-t", "6", "-c:v", "libx264", "-bf", "0",
                "-x264-params", "keyint=10:min-keyint=10:scenecut=0:aud=1:repeat-headers=1",
                "-f", "h264", "-", capture_output=True).stdout
    audio = run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=sample_rate=48000",
                "-t", "6", "-c:a", "aac", "-ac", "1", "-f", "adts", "-",
                capture_output=True).stdout
    write_fixture(fixture, video, audio)
    test_hevc(root, driver, audio)

    normal = root / "normal"
    run(driver, fixture, normal, "0", "0")
    files = sorted(normal.glob("*/*.mp4"))
    assert len(files) == 3, files
    for file in files:
        verify(file, 20)
    print("PASS: all 60 video frames survived rotation and dual-track decode")

    limited = root / "limited"
    limited.mkdir()
    unrelated = limited / "keep.mp4"
    unrelated.write_bytes(b"keep")
    quota = max(file.stat().st_size for file in files) + 8192
    run(driver, fixture, limited, str(quota), "0")
    retained = list(limited.glob("*/*.mp4"))
    assert 0 < len(retained) < 3 and sum(file.stat().st_size for file in retained) <= quota
    assert unrelated.read_bytes() == b"keep"
    verify(sorted(retained)[-1], 20)
    print("PASS: quota retained recent footage and preserved unrelated files")

    detached_mount = root / "detached"
    detached_mount.mkdir()
    unwritable_target = detached_mount / "record"
    run(driver, fixture, unwritable_target, "0", "0", detached_mount)
    assert not unwritable_target.exists()
    print("PASS: an unmounted target never fell back to the containing volume")

    interrupted = root / "interrupted"
    with subprocess.Popen([driver, fixture, interrupted, "0", "15"]) as proc:
        deadline = time.monotonic() + 8
        active = None
        while time.monotonic() < deadline and proc.poll() is None:
            active = next((p for p in interrupted.glob("*/*.tmp") if p.stat().st_size > 4096), None)
            if active:
                break
            time.sleep(0.02)
        assert active and proc.poll() is None
        proc.kill()
        proc.wait(timeout=5)
    with active.open("ab") as output:
        output.write(b"\x00\x00\x00\x20moofcut")
    recovery_input = root / "recover"
    recovery_input.write_bytes(b"V 0 5\n\x00\x00\x01\x09\xf0")
    run(driver, recovery_input, interrupted, "0", "0")
    recovered = active.with_suffix(".mp4")
    assert not active.exists()
    verify(recovered, 10)
    print("PASS: SIGKILL and partial tail recovered the first complete fragment")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        test(Path(temp))
