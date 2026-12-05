#!/usr/bin/env bash
# T3 Step 2 证据 B：sleep(1ms) 业务下，线程池版 vs 内联版（IO 线程做业务）的吞吐对比
# 用法（在 ~/linux-learn 下）：bash t3_bench.sh
set -u

cd "$(dirname "$0")" || exit 1
PORT=18080
BIZ_US=1000        # 业务模拟耗时 1ms（Lead 指定）
CONC="100 500"
REPS=2

run_label() {
    local bin=$1 label=$2 sleep_us=$3
    [ -x "$bin" ] || { echo "!! 缺少 $bin，先编译"; return 1; }
    pkill -f 'build/main_reactor' 2>/dev/null || true
    sleep 0.3
    ulimit -n 65535 2>/dev/null || true
    ./"$bin" "$PORT" 102 "$sleep_us" > "/tmp/t3_bench_${label}.log" 2>&1 &
    local spid=$!
    for _ in $(seq 1 50); do
        ss -ltn 2>/dev/null | grep -q ":$PORT " && break
        sleep 0.2
    done
    echo
    echo "==================== [$label] 业务 sleep=${sleep_us}us ===================="
    sed -n '1,6p' "/tmp/t3_bench_${label}.log" | sed 's/^/  /'
    echo "  pid=$spid  线程数=$(ls /proc/$spid/task 2>/dev/null | wc -l)  fd=$(ls /proc/$spid/fd 2>/dev/null | wc -l)"

    local r c
    for r in $(seq 1 "$REPS"); do
        for c in $CONC; do
            local out qps p99 avg errs
            out=$(wrk -t4 -c"$c" -d10s --latency "http://127.0.0.1:${PORT}/" 2>&1)
            qps=$(echo "$out" | awk '/Requests\/sec/ {print $2; exit}')
            p99=$(echo "$out" | awk '/^ *99%/ {print $2; exit}')
            avg=$(echo "$out" | awk '/^ *Latency/ {print $2; exit}')
            errs=$(echo "$out" | awk '/Socket errors/ {sub(/^ *Socket errors: */, ""); print; exit}')
            [ -n "$errs" ] || errs="0"
            printf '  %s 轮%s c=%-4s QPS=%-12s P99=%-10s avg=%-10s errors=%s\n' \
                "$label" "$r" "$c" "$qps" "$p99" "$avg" "$errs"
        done
    done

    sleep 1
    echo "  压测后 fd=$(ls /proc/$spid/fd 2>/dev/null | wc -l)  线程数=$(ls /proc/$spid/task 2>/dev/null | wc -l)"
    echo "  == 服务端统计（parsed / sent / pool_submitted / completed / rejected）=="
    grep -E '^\[STAT\]' "/tmp/t3_bench_${label}.log" | tail -4 | sed 's/^/  /'
    pkill -f 'build/main_reactor' 2>/dev/null || true
    sleep 0.3
}

run_label build/main_reactor        threadpool_1ms "$BIZ_US"
run_label build/main_reactor_inline inline_1ms     "$BIZ_US"
run_label build/main_reactor        threadpool_0us 0

echo
echo "对比要点："
echo "  1) threadpool_1ms vs inline_1ms：同样 1ms 业务，线程池版 QPS 越高 → IO 线程没被业务拖死；"
echo "  2) threadpool_0us：T3 自身的最大吞吐（业务不耗时），作为参照；"
echo "  3) inline_1ms 预期吞吐 ≈ 4 个 IO 线程 / 1ms ≈ 4k QPS（被 sleep 卡死）。"
