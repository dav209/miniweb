#!/usr/bin/env bash
# 逐级加压压测 MiniWeb，输出 QPS / P99 / 平均延迟 / Socket errors
#
# 用法：
#   bash bench.sh [端口]                                    # 默认 18080，默认并发 100 500
#   CONCURRENCY="100 500" DURATION=10s THREADS=4 bash bench.sh 18080
#
# 相比 T0 版的三处改动（Lead 要求的验收口径）：
#   1) 不再把 wrk 的 stderr 丢掉（T0 的 2>/dev/null 导致"零错误"没有证据）；
#   2) wrk 只在错误数 > 0 时才打印 "Socket errors" 行，因此"没有该行"就是零错误，
#      脚本会在表格里显式写成 0，方便 Lead 对照；
#   3) 默认并发只跑 100/500：wrk -t4 在本机 20 逻辑核上，c>=1000 时客户端自己先饱和，
#      那两档数字不作为对外口径。
set -u

PORT="${1:-18080}"
URL="http://127.0.0.1:${PORT}/"
THREADS="${THREADS:-4}"
DURATION="${DURATION:-10s}"
CONCURRENCY="${CONCURRENCY:-100 500}"

ulimit -n 65535 2>/dev/null || true

echo "目标: $URL   线程数: $THREADS   每轮时长: $DURATION   并发档: $CONCURRENCY"
printf '%-8s %-14s %-12s %-12s %-28s\n' "并发" "QPS" "P99" "平均延迟" "Socket errors"

for c in $CONCURRENCY; do
  if command -v wrk >/dev/null 2>&1; then
    out=$(wrk -t"$THREADS" -c"$c" -d"$DURATION" --latency "$URL" 2>&1)
    qps=$(echo "$out" | awk '/Requests\/sec/ {print $2; exit}')
    p99=$(echo "$out" | awk '/^ *99%/ {print $2; exit}')
    avg=$(echo "$out" | awk '/^ *Latency/ {print $2; exit}')
    errs=$(echo "$out" | awk '/Socket errors/ {sub(/^ *Socket errors: */, ""); print; exit}')
    [ -n "$errs" ] || errs="0（wrk 未输出错误行）"
    non2xx=$(echo "$out" | awk '/Non-2xx/ {print $3; exit}')
    printf '%-8s %-14s %-12s %-12s %-28s\n' "$c" "${qps:-NA}" "${p99:-NA}" "${avg:-NA}" "$errs"
    if [ -n "$non2xx" ]; then
      echo "  !! 非 2xx/3xx 响应: $non2xx"
    fi
  else
    # 兜底：没装 wrk 时用 ab（ab 拿不到 P99，G1 验收必须用 wrk）
    out=$(ab -k -n 20000 -c "$c" -t 10 "$URL" 2>&1)
    qps=$(echo "$out" | awk '/Requests per second/ {print $4; exit}')
    avg=$(echo "$out" | awk '/Time per request/ && /\(mean\)/ {print $4; exit}')
    failed=$(echo "$out" | awk '/Failed requests/ {print $3; exit}')
    [ -n "$failed" ] || failed="0"
    printf '%-8s %-14s %-12s %-12s %-28s\n' "$c" "${qps:-NA}" "NA" "${avg:-NA}" "ab Failed=$failed（缺 wrk，无 P99）"
  fi
done

echo
echo "说明：Socket errors 列出现 connect/read/write/timeout 数字即非零，G1 要求全部为 0。"
