#!/usr/bin/env bash
# T2 验收：启动服务 → 跑 python 用例 → 检查 fd → 收尾
# 用法（在 ~/linux-learn 下）：bash t2_accept.sh
set -u

cd "$(dirname "$0")" || exit 1
PORT=18080
BIN=build/main_reactor

[ -x "$BIN" ] || { echo "!! 缺少 $BIN，先执行：cmake --build build -j"; exit 1; }

pkill -f 'build/main_reactor' 2>/dev/null || true
sleep 0.3
ulimit -n 65535 2>/dev/null || true

./"$BIN" "$PORT" > /tmp/t2_accept_server.log 2>&1 &
spid=$!
for _ in $(seq 1 50); do
    ss -ltn 2>/dev/null | grep -q ":$PORT " && break
    sleep 0.2
done
echo "== 启动日志 =="
head -3 /tmp/t2_accept_server.log
echo "server pid=$spid  fd=$(ls /proc/$spid/fd 2>/dev/null | wc -l)"
echo

python3 t2_accept.py "$PORT"
rc=$?

sleep 1
echo
echo "验收后 fd=$(ls /proc/$spid/fd 2>/dev/null | wc -l)（基线 13，前后应一致）"
pkill -f 'build/main_reactor' 2>/dev/null || true
exit "$rc"
