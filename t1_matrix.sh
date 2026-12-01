#!/usr/bin/env bash
# T1 三组同尺寸对照实验（Lead 定的验收口径）
#   A: 102B 响应 + 写缓冲版        → 和 T0 基线同尺寸比较，验证"不退化"（QPS 下降 < 10%）
#   B: 64KB 响应 + 旧实现          → 大响应基线（send_all 循环 + EAGAIN 忙等）
#   C: 64KB 响应 + 写缓冲/EPOLLOUT → 只比 B 多"写缓冲"这一项，差值才是简历数字
#
# 用法（在 ~/linux-learn 下）：
#   cmake --build build -j && bash t1_matrix.sh
set -u

cd "$(dirname "$0")" || exit 1

PORT=18080
DUR=10s
CONC="100 500"
THREADS=4

for bin in build/main_reactor build/main_reactor_legacy; do
    if [ ! -x "$bin" ]; then
        echo "!! 缺少二进制 $bin，先执行：cmake --build build -j"
        exit 1
    fi
done

wait_port() {
    local port=$1
    for _ in $(seq 1 50); do
        ss -ltn 2>/dev/null | grep -q ":${port} " && return 0
        sleep 0.2
    done
    return 1
}

stop_server() {
    pkill -f 'build/main_reactor' 2>/dev/null || true
    for _ in $(seq 1 20); do
        pgrep -f 'build/main_reactor' >/dev/null 2>&1 || return 0
        sleep 0.2
    done
}

run_group() {
    local label=$1 bin=$2 resp=$3
    echo
    echo "=================================================================="
    echo "组 ${label}: ${bin}  响应总长=${resp} 字节"
    echo "=================================================================="
    stop_server
    ulimit -n 65535 2>/dev/null || true

    ./"${bin}" "${PORT}" "${resp}" > "/tmp/t1_server_${label}.log" 2>&1 &
    local spid=$!
    if ! wait_port "${PORT}"; then
        echo "!! 服务没起来，服务端日志："
        cat "/tmp/t1_server_${label}.log"
        return 1
    fi
    echo "server pid=${spid}"
    echo "启动日志: $(head -1 "/tmp/t1_server_${label}.log")"
    echo "压测前 fd 数: $(ls /proc/${spid}/fd 2>/dev/null | wc -l)"

    # 用 /proc/<pid>/task/*/stat 的 utime+stime 累加，算整段压测的平均 CPU%
    local t1 t2 w1 w2 hz
    t1=$(cat /proc/${spid}/task/*/stat 2>/dev/null | awk '{s+=$14+$15} END{printf "%.0f", s}')
    w1=$(date +%s%N)
    CONCURRENCY="${CONC}" DURATION="${DUR}" THREADS="${THREADS}" bash bench.sh "${PORT}" 2>&1 \
        | tee "/tmp/t1_bench_${label}.log"
    t2=$(cat /proc/${spid}/task/*/stat 2>/dev/null | awk '{s+=$14+$15} END{printf "%.0f", s}')
    w2=$(date +%s%N)
    hz=$(getconf CLK_TCK)
    awk -v a="$t1" -v b="$t2" -v x="$w1" -v y="$w2" -v hz="${hz}" \
        'BEGIN{cpu=(b-a)/hz; wall=(y-x)/1e9; printf "组平均进程 CPU: %.1f%%（wall %.1f s，CPU %.1f 核秒）\n", cpu/wall*100, wall, cpu}'

    sleep 1
    echo "压测后 fd 数: $(ls /proc/${spid}/fd 2>/dev/null | wc -l)"
    stop_server
}

run_group A build/main_reactor        102
run_group B build/main_reactor_legacy 65536
run_group C build/main_reactor        65536

echo
echo "三组实验结束。bench 日志: /tmp/t1_bench_{A,B,C}.log ；服务端日志: /tmp/t1_server_{A,B,C}.log"
