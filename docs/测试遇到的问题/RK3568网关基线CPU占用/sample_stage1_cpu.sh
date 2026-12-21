#!/bin/sh
# 在运行中的 RK3568 上复采优化后的空载 CPU。先采 /proc，再顺序采主线程和全进程 perf。
# 将本脚本与 monitor_board.sh、monitor_threads.sh 放在同一目录，从程序部署目录运行。

set -eu
export LC_ALL=C

fail() {
    printf '%s\n' "$*" >&2
    exit 1
}

[ "$#" -ge 3 ] && [ "$#" -le 4 ] ||
    fail '用法: sh sample_stage1_cpu.sh PID 配置文件 调试工具 [结果根目录]'
pid=$1
config=$2
debug_tool=$3
output_root=${4:-./cpu-results}
case "$pid" in
    ''|0|*[!0-9]*) fail 'PID 必须是单个运行中的进程号' ;;
esac
[ -r "$config" ] && [ -x "$debug_tool" ] || fail '配置文件不可读或调试工具不可执行'
command -v perf >/dev/null 2>&1 || fail '板端缺少 perf'
script_dir=$(CDPATH='' cd "$(dirname "$0")" && pwd)
for sampler in monitor_board.sh monitor_threads.sh; do
    [ -r "$script_dir/$sampler" ] || fail "缺少 $script_dir/$sampler"
done

# 记录进程的启动 tick，用来识别测试过程中退出或被复用的 PID。
process_identity() {
    awk '{ sub(/^.*\) /, ""); if (NF >= 20 && $1 != "Z") print $20; else exit 1 }' \
        "/proc/$pid/stat"
}
start_tick=$(process_identity) || fail "进程 $pid 未运行"
confirm_process() {
    current_tick=$(process_identity) || fail "进程 $pid 已退出"
    [ "$current_tick" = "$start_tick" ] || fail "进程 $pid 已变更"
}

# 保持历史基线的条件，停止独立的 SDK 3A 进程由部署者操作。
if pidof rkaiq_3A_server >/dev/null 2>&1; then
    fail 'rkaiq_3A_server 正在运行，与之前的 perf 基线条件不同'
fi
run=$output_root/stage1-after-$(date '+%Y%m%d-%H%M%S')-$$
mkdir -p "$output_root"
mkdir "$run"
printf '%s\n' "$pid" >"$run/pid"
sha256sum "/proc/$pid/exe" "$config" >"$run/version.sha256"
perf --version >"$run/perf-version.txt"
uname -r >"$run/kernel.txt"
printf '采集目录 %s\n' "$run"

snapshot_status() {
    confirm_process
    "$debug_tool" getFps >"$run/fps.$1.txt"
    pacer=$("$debug_tool" getPacer)
    printf '%s\n' "$pacer" | awk -F= '/^output[0-9]+_total_client_count=/ { print }' >"$run/pacer.$1.txt"
    [ -s "$run/pacer.$1.txt" ] || fail 'getPacer 未返回 RTSP 客户端数量'
    if grep -Eq '=([1-9][0-9]*)$' "$run/pacer.$1.txt"; then
        fail "检测到 RTSP 客户端，当前结果不能用作空载对照（$1）"
    fi
    status_text=$("$debug_tool" getStatus)
    printf '%s\n' "$status_text" | sed -n '/AUDIO_ENCODERS/,/OUTPUT_QUEUES/p' >"$run/audio.$1.txt"
}

snapshot_status before
# 两份脚本观察同一个时间窗口。只需要 /proc 资源数据，传入设备节点让日志跟随分支跳过。
printf '%s\n' '正在采样进程和线程 CPU（60 秒）'
sh "$script_dir/monitor_board.sh" --pid "$pid" --duration 60 --log /dev/null --output-dir "$run/process" &
process_job=$!
threads_rc=0
sh "$script_dir/monitor_threads.sh" --pid "$pid" --duration 60 --top 100 --output-dir "$run/threads" || threads_rc=$?
wait "$process_job" || fail '进程 CPU 采集失败'
[ "$threads_rc" -eq 0 ] || fail '线程 CPU 采集失败'
snapshot_status after-proc

record_perf() {
    name=$1
    scope=$2
    confirm_process
    printf '正在采集 %s perf（60 秒，99 Hz）\n' "$name"
    perf record -e cpu-clock -F 99 -g "$scope" "$pid" \
        -o "$run/$name.perf" -- sleep 60 >"$run/$name.record.log" 2>&1 || {
        cat "$run/$name.record.log" >&2
        fail "$name perf 采样失败"
    }
    perf report -i "$run/$name.perf" --stdio --sort comm,dso,symbol >"$run/$name.report.txt"
    perf script -i "$run/$name.perf" >"$run/$name.stacks.txt"
}

record_perf gateway-main-after -t
snapshot_status after-main-perf
record_perf gateway-all-after -p
snapshot_status after-all-perf

# 进程平均值按实际采样间隔加权，主线程用 PID 匹配，其余同名线程单独统计。
{
    awk -F, 'NR > 1 {
        if ($5 != "" && $2 > previous) {
            seconds = $2 - previous
            total += $5 * seconds
            duration += seconds
        }
        previous = $2
    }
    END { if (duration > 0) printf "process_avg_one_core=%.2f%%\n", total / duration; else exit 1 }' \
        "$run/process/"*/resources.csv
    awk -F '\t' -v pid="$pid" 'NR > 1 && ($4 == pid || $8 == "enc-audio") {
        printf "%s tid=%s avg_one_core=%.2f%% peak_one_core=%.2f%%\n", ($4 == pid ? "main" : $8), $4, $2, $3
    }' "$run/threads/"*/thread_top.tsv
} >"$run/cpu-summary.txt"
cat "$run/cpu-summary.txt"
printf '采集完成 %s\n' "$run"
