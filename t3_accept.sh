#!/usr/bin/env bash
# T3 Step 1 验收：启动服务 → T2 回归用例 + T3 新用例 → fd/线程数 → 收尾
# 用法（在 ~/linux-learn 下）：bash t3_accept.sh
set -u

cd "$(dirname "$0")" || exit 1
PORT=18080
BIN=build/main_reactor

[ -x "$BIN" ] || { echo "!! 缺少 $BIN，先执行：cmake --build build -j"; exit 1; }

pkill -f 'build/main_reactor' 2>/dev/null || true
sleep 0.3
ulimit -n 65535 2>/dev/null || true

./"$BIN" "$PORT" > /tmp/t3_accept_server.log 2>&1 &
spid=$!
for _ in $(seq 1 50); do
    ss -ltn 2>/dev/null | grep -q ":$PORT " && break
    sleep 0.2
done
echo "== 启动日志 =="
head -6 /tmp/t3_accept_server.log
echo "server pid=$spid  fd=$(ls /proc/$spid/fd 2>/dev/null | wc -l)  线程数=$(ls /proc/$spid/task 2>/dev/null | wc -l)"
echo

echo "===== T2 回归用例（9 项）====="
python3 t2_accept.py "$PORT"
rc1=$?
echo
echo "===== T3 新用例（HEAD / 405+Allow / 501）====="
python3 t3_accept.py "$PORT"
rc2=$?

sleep 1
echo
echo "验收后 fd=$(ls /proc/$spid/fd 2>/dev/null | wc -l)（基线 13）"
echo "验收后线程数=$(ls /proc/$spid/task 2>/dev/null | wc -l)（预期 1 main + 4 IO + workers）"
pkill -f 'build/main_reactor' 2>/dev/null || true

if [ "$rc1" -eq 0 ] && [ "$rc2" -eq 0 ]; then
    exit 0
fi
exit 1
