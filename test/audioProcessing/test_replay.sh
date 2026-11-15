#!/bin/sh
# 离线文件工具黑盒测试：兼容开发板 BusyBox，不需要 Python 或音频硬件。
# 用法：LD_LIBRARY_PATH=/path/to/apm/lib sh test_replay.sh /absolute/path/audio_processing_replay_test
set -eu

program=${1:-}
workspace=
if [ -z "$program" ] || [ ! -x "$program" ]; then
    echo '[ERROR] provide an executable audio_processing_replay_test path' >&2
    exit 1
fi
workspace=$(mktemp -d "${TMPDIR:-/tmp}/rkmgw-apm-replay.XXXXXX")

# 仅清理本脚本明确创建的文件，绝不递归删除用户目录或使用宽泛通配符。
cleanup()
{
    rm -f "$workspace/capture.pcm" "$workspace/render.pcm" "$workspace/short.pcm" \
        "$workspace/bypass.pcm" "$workspace/aec.pcm" "$workspace/partial.pcm" \
        "$workspace/mismatch.pcm" "$workspace/existing.pcm" "$workspace/invalid.pcm" "$workspace/tool.log"
    rmdir "$workspace" 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

# 200 ms 单声道采集和双声道参考；前几个采样非零，避免全静音使直通检查失去意义。
dd if=/dev/zero of="$workspace/capture.pcm" bs=1920 count=10 2>/dev/null
dd if=/dev/zero of="$workspace/render.pcm" bs=3840 count=10 2>/dev/null
printf '\001\002\003\004\005\006\007\010' |
    dd of="$workspace/capture.pcm" conv=notrunc 2>/dev/null

"$program" "$workspace/capture.pcm" "$workspace/render.pcm" "$workspace/bypass.pcm" \
    48000 1 2 40 0 >"$workspace/tool.log" 2>&1
cmp "$workspace/capture.pcm" "$workspace/bypass.pcm"
grep 'capture_frames=10 aec_frames=0' "$workspace/tool.log"
echo '[OK] offline disabled output is bit-exact'

"$program" "$workspace/capture.pcm" "$workspace/render.pcm" "$workspace/aec.pcm" \
    48000 1 2 40 1 >"$workspace/tool.log" 2>&1
test "$(wc -c <"$workspace/aec.pcm")" -eq 19200
grep 'capture_frames=10 aec_frames=10' "$workspace/tool.log"
echo '[OK] offline enabled output preserves sample count'

# 不足 20 ms 的尾数据不能被静默丢弃。
printf '\001' >>"$workspace/capture.pcm"
if "$program" "$workspace/capture.pcm" "$workspace/render.pcm" "$workspace/partial.pcm" \
    48000 1 2 40 0 >"$workspace/tool.log" 2>&1; then
    echo '[ERROR] partial frame was accepted' >&2
    exit 1
fi
grep 'partial 20 ms frame' "$workspace/tool.log"
echo '[OK] partial frame rejected'

# 用较短采集文件与原参考对照；不用上一用例的损坏尾数据。
dd if="$workspace/capture.pcm" of="$workspace/short.pcm" bs=1920 count=9 2>/dev/null
if "$program" "$workspace/short.pcm" "$workspace/render.pcm" "$workspace/mismatch.pcm" \
    48000 1 2 40 0 >"$workspace/tool.log" 2>&1; then
    echo '[ERROR] mismatched durations were accepted' >&2
    exit 1
fi
grep 'durations differ' "$workspace/tool.log"
echo '[OK] mismatched durations rejected'

printf 'keep existing file' >"$workspace/existing.pcm"
if "$program" "$workspace/capture.pcm" "$workspace/render.pcm" "$workspace/existing.pcm" \
    48000 1 2 40 0 >"$workspace/tool.log" 2>&1; then
    echo '[ERROR] existing output was overwritten' >&2
    exit 1
fi
test "$(cat "$workspace/existing.pcm")" = 'keep existing file'
echo '[OK] existing output preserved'

if "$program" "$workspace/capture.pcm" "$workspace/render.pcm" "$workspace/invalid.pcm" \
    48000 1 2 40 2 >"$workspace/tool.log" 2>&1; then
    echo '[ERROR] invalid switch was accepted' >&2
    exit 1
fi
grep 'invalid AEC config' "$workspace/tool.log"
echo '[OK] invalid switch rejected'
echo '[OK] all 6 offline replay contracts passed; acoustic quality NOT validated'
