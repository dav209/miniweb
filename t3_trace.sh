#!/usr/bin/env bash
# T3 Step 2 证据 A：线程证据（业务在 worker、发送在 IO）+ 线程数
# 用法（在 ~/linux-learn 下）：bash t3_trace.sh
set -u

cd "$(dirname "$0")" || exit 1
PORT=18080
BIN=build/main_reactor

[ -x "$BIN" ] || { echo "!! 缺少 $BIN，先执行：cmake --build build -j"; exit 1; }

pkill -f 'build/main_reactor' 2>/dev/null || true
sleep 0.3
ulimit -n 65535 2>/dev/null || true

# MINIWEB_TRACE=1 打开有限条数的线程日志（默认关闭，不污染压测热路径）
MINIWEB_TRACE=1 ./"$BIN" "$PORT" > /tmp/t3_trace.log 2>&1 &
spid=$!
for _ in $(seq 1 50); do
    ss -ltn 2>/dev/null | grep -q ":$PORT " && break
    sleep 0.2
done

echo "== 启动日志（线程池 / 线程数）=="
head -8 /tmp/t3_trace.log
echo "进程线程数=$(ls /proc/$spid/task 2>/dev/null | wc -l)  fd=$(ls /proc/$spid/fd 2>/dev/null | wc -l)"
echo

# 发几个不同类型的请求，让 trace 打出 BIZ / SEND 行
curl --noproxy '*' -sS -o /dev/null http://127.0.0.1:18080/
curl --noproxy '*' -sS -o /dev/null -X POST -d 'x=1' http://127.0.0.1:18080/echo
curl --noproxy '*' -sS -o /dev/null -I http://127.0.0.1:18080/
curl --noproxy '*' -sS -o /dev/null http://127.0.0.1:18080/nope
sleep 0.5

echo "== 线程日志（IO = reactor 线程；BIZ = 业务线程；SEND = 发送线程）=="
grep -E '^\[(IO|BIZ|SEND)' /tmp/t3_trace.log | head -24
echo
echo "== 线程 id 汇总（BIZ 与 SEND 应不在 IO 列表里）=="
echo -n "IO   线程 id: "; grep '^\[IO' /tmp/t3_trace.log | sed -n 's/.*tid=\([0-9]*\).*/\1/p' | sort -u | tr '\n' ' '; echo
echo -n "BIZ  线程 id: "; grep '^\[BIZ' /tmp/t3_trace.log | sed -n 's/.*tid=\([0-9]*\).*/\1/p' | sort -u | tr '\n' ' '; echo
echo -n "SEND 线程 id: "; grep '^\[SEND' /tmp/t3_trace.log | sed -n 's/.*tid=\([0-9]*\).*/\1/p' | sort -u | tr '\n' ' '; echo

pkill -f 'build/main_reactor' 2>/dev/null || true
sleep 0.3
