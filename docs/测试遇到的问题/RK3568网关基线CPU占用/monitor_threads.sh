#!/bin/sh
# 在 RK3568 上从 /proc 持续采样全部网关线程，结束时输出平均 CPU 排名。
# 依赖 BusyBox 常见命令。CPU 与 monitor_board.sh 一样使用单核为 100% 的口径。

export LC_ALL=C

usage() {
    cat <<'EOF'
用法: sh monitor_threads.sh [选项]
  --pid PID         默认查找唯一的 all_services 进程
  --interval 秒     采样间隔，默认 1
  --duration 秒     采样时长，默认 60
  --top 个数         汇总表保留的前几名，默认 10
  --output-dir 目录  存档根目录，默认 ./rk3568-thread-results
EOF
}

fail() {
    printf '%s\n' "$*" >&2
    exit 2
}

pid=
interval=1
duration=60
top_count=10
output_root=./rk3568-thread-results
while [ "$#" -gt 0 ]; do
    case "$1" in
        -h|--help) usage; exit 0 ;;
        --output-dir)
            [ "$#" -ge 2 ] && [ -n "$2" ] || fail "$1 缺少目录"
            output_root=$2
            ;;
        --pid|--interval|--duration|--top)
            [ "$#" -ge 2 ] || fail "$1 缺少参数"
            case "$2" in
                ''|0*|*[!0-9]*) fail "$1 需要正整数" ;;
            esac
            [ "$2" -gt 0 ] 2>/dev/null || fail "$1 需要正整数"
            case "$1" in
                --pid) pid=$2 ;;
                --interval) interval=$2 ;;
                --duration) duration=$2 ;;
                --top) top_count=$2 ;;
            esac
            ;;
        *) fail "未知参数 $1" ;;
    esac
    shift 2
done

if [ -z "$pid" ]; then
    command -v pidof >/dev/null 2>&1 || fail "缺少 pidof，请用 --pid 指定进程"
    set -- $(pidof all_services 2>/dev/null)
    [ "$#" -eq 1 ] || fail "需要一个 all_services 进程，请用 --pid 指定要采集的进程"
    pid=$1
fi
proc_dir=/proc/$pid
[ -r "$proc_dir/stat" ] || fail "无法读取 PID $pid 的进程信息"

# 用一次 awk 读取系统和线程计数。stat 的 comm 可能含空格或括号，
# 取最后一个右括号后面的字段，避免把名字的一部分当作计数。
snapshot() {
    awk '
        function read_stat(path,    line, tail) {
            if ((getline line < path) <= 0) { close(path); return 0 }
            close(path)
            tail = line
            if (!sub(/^.*\) /, "", tail) || split(tail, fields, " ") < 20)
                return 0
            name = substr(line, 1, length(line) - length(tail) - 2)
            sub(/^[0-9]+ \(/, "", name)
            gsub(/[[:cntrl:]]/, " ", name)
            tid = line + 0
            return fields[20] ~ /^[0-9]+$/
        }
        BEGIN {
            if ((getline line < "/proc/uptime") <= 0) exit 1
            close("/proc/uptime")
            uptime = line + 0
            while ((getline line < "/proc/stat") > 0) {
                count = split(line, cpu, " ")
                if (cpu[1] == "cpu")
                    for (i = 2; i <= 9 && i <= count; i++) total += cpu[i]
                if (cpu[1] ~ /^cpu[0-9]+$/) cores++
                else if (cores) break
            }
            close("/proc/stat")
            if (!cores || !total || !read_stat(ARGV[1]) || fields[1] == "Z")
                exit 1
            printf "system\t%.2f\t%.0f\t%d\t%s\n", uptime, total, cores, fields[20]
            for (i = 2; i < ARGC; i++)
                if (read_stat(ARGV[i]))
                    printf "thread\t%d\t%s\t%.0f\t%s\n", tid, fields[20], fields[12] + fields[13], name
        }
    ' "$proc_dir/stat" "$proc_dir"/task/*/stat
}

# 用 TID 和线程启动 tick 匹配两次快照。新建、退出或复用 TID 的线程
# 缺少有效差值的区间跳过该线程，后续有两个有效快照时可继续记录。
write_interval() {
    awk -F '\t' -v time="$1" -v start="$start_uptime" '
        FILENAME == ARGV[1] {
            if ($1 == "system") {
                old_uptime = $2; old_total = $3; old_cores = $4; process_start = $5
            } else {
                ticks[$2 SUBSEP $3] = $4
            }
            next
        }
        $1 == "system" {
            if ($5 != process_start) exit 2
            elapsed = $2 - start
            seconds = $2 - old_uptime
            if ($4 == old_cores && seconds > 0)
                one_core_ticks = ($3 - old_total) / $4
            next
        }
        $1 == "thread" && one_core_ticks > 0 {
            key = $2 SUBSEP $3
            if (key in ticks && $4 >= ticks[key])
                printf "%s\t%.2f\t%.2f\t%s\t%s\t%.2f\t%s\n",
                    time, elapsed, seconds, $2, $3, 100 * ($4 - ticks[key]) / one_core_ticks, $5
        }
    ' "$previous" "$current" >>"$samples"
}

# 按采样区间时长加权，避免采样间隔略有波动时改变平均值。
# 汇总保留有效采样次数和覆盖时长，便于辨认短时存活的线程。
write_summary() {
    printf 'rank\tavg_cpu_one_core_pct\tpeak_cpu_one_core_pct\ttid\tstart_ticks\tsamples\tcovered_s\tthread_name\n' \
        >"$summary" || return 1
    tab=$(printf '\t')
    awk -F '\t' '
        NR > 1 {
            key = $4 SUBSEP $5
            weighted_cpu[key] += $6 * $3
            duration[key] += $3
            counts[key]++
            if ($6 > peak[key]) peak[key] = $6
            name[key] = $7
        }
        END {
            for (key in counts) {
                split(key, id, SUBSEP)
                printf "%.2f\t%.2f\t%s\t%s\t%d\t%.2f\t%s\n",
                    weighted_cpu[key] / duration[key], peak[key], id[1], id[2], counts[key], duration[key], name[key]
            }
        }
    ' "$samples" | sort -t "$tab" -k1,1nr -k2,2nr -k3,3n |
        awk -v limit="$top_count" 'NR <= limit { printf "%d\t%s\n", NR, $0 }' >>"$summary"
}

run_dir=$output_root/$(date '+%Y%m%d-%H%M%S')-$$
mkdir -p "$output_root" && mkdir "$run_dir" || exit 2
samples=$run_dir/thread_samples.tsv
summary=$run_dir/thread_top.tsv
previous=$run_dir/.threads_before
current=$run_dir/.threads_after
printf 'time\telapsed_s\tinterval_s\ttid\tstart_ticks\tcpu_one_core_pct\tthread_name\n' >"$samples" || exit 2
printf '线程采样结果 %s\n' "$run_dir"

finish() {
    status=$?
    trap - 0
    rm -f "$previous" "$current"
    if write_summary; then
        printf '线程 CPU 排名 %s\n' "$summary"
    else
        printf '无法写入线程 CPU 排名 %s\n' "$summary" >&2
        status=1
    fi
    exit "$status"
}
trap finish 0
trap 'exit 0' INT TERM HUP

snapshot >"$previous" || fail "无法建立 PID $pid 的线程采样基准"
read -r label start_uptime rest <"$previous"
while :; do
    sleep "$interval"
    if ! snapshot >"$current"; then
        printf '进程已退出或无法继续读取 PID %s，结束采样。\n' "$pid" >&2
        exit 1
    fi
    write_interval "$(date '+%Y-%m-%dT%H:%M:%S%z')" || fail "PID $pid 已变化或无法写入采样文件"
    read -r label uptime rest <"$current"
    if [ "$(( ${uptime%%.*} - ${start_uptime%%.*} ))" -ge "$duration" ]; then
        break
    fi
    swap=$previous
    previous=$current
    current=$swap
done
