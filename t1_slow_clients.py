#!/usr/bin/env python3
"""T1 慢客户端干扰源：N 个并发"读得很慢"的连接。

用来对比两种写实现，在慢客户端拖累下的表现：
  - 旧实现（send 循环 + EAGAIN 忙等）：一条慢连接会把整个 IO 线程卡在 send 循环里，
    同 reactor 上的其他连接全部排不上队（队头阻塞）；
  - 新实现（写缓冲 + EPOLLOUT）：EAGAIN 就回事件循环，慢连接不会拖住别人。

用法：
  python3 t1_slow_clients.py <端口> <客户端数> <每次响应总字节> <持续秒数> [每 4KB 读完后睡眠毫秒]
示例：
  python3 t1_slow_clients.py 18080 40 1048576 12 50

每个客户端：连接 → 发 GET → 每读 4KB 睡 N 毫秒 → 收满一个响应再发下一个，直到时间结束。
结束时打印：完成的响应数、总接收字节。
"""

import socket
import sys
import threading
import time


def worker(port, expect_bytes, deadline, read_ms, out, idx):
    req = b"GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n"
    completed = 0
    total = 0
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        # 接收缓冲调小 + connect 之前设置，让接收窗口尽快关死，逼服务端 EAGAIN
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
        s.settimeout(0.2)
        s.connect(("127.0.0.1", port))
        while time.time() < deadline:
            s.sendall(req)
            got = 0
            while got < expect_bytes and time.time() < deadline:
                try:
                    data = s.recv(min(4096, expect_bytes - got))
                except socket.timeout:
                    continue
                if not data:
                    break
                got += len(data)
                total += len(data)
                # 关键：每读 4KB 就睡一下，制造"慢客户端"
                time.sleep(read_ms / 1000.0)
            if got >= expect_bytes:
                completed += 1
        s.close()
    except OSError:
        pass
    out[idx] = (completed, total)


def main():
    if len(sys.argv) < 5:
        print(__doc__)
        sys.exit(2)
    port = int(sys.argv[1])
    n = int(sys.argv[2])
    expect = int(sys.argv[3])
    duration = float(sys.argv[4])
    read_ms = float(sys.argv[5]) if len(sys.argv) > 5 else 50.0

    deadline = time.time() + duration
    out = [None] * n
    threads = []
    for i in range(n):
        t = threading.Thread(target=worker, args=(port, expect, deadline, read_ms, out, i))
        t.daemon = True
        t.start()
        threads.append(t)
    for t in threads:
        t.join()

    done = sum(x[0] for x in out if x)
    received = sum(x[1] for x in out if x)
    print(f"[slow-load] clients={n} duration={duration:.0f}s read_interval={read_ms:.0f}ms "
          f"完成响应={done} 总接收字节={received}")


if __name__ == "__main__":
    main()
