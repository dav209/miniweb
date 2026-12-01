#!/usr/bin/env python3
"""T1 慢客户端验收：验证 1MB 响应按 Content-Length 完整送达、不丢字节。

用法：python3 t1_slow_client.py [端口=18080] [响应总长=1048576]

模拟的"慢"有两层：
  1) 把接收缓冲调小（SO_RCVBUF=16KB，必须在 connect 之前设）→ 接收窗口很小；
  2) 收到请求后先不读 0.5s，再每 4KB 睡 2ms → 服务端 send() 必然先 EAGAIN。
这样服务端只能走"写缓冲 + EPOLLOUT 事件驱动"才能把 1MB 发完；
如果它还是 T0 的忙等/或者丢了 EPOLLOUT 注册，这里就会收到残缺数据或超时。
"""

import socket
import sys
import time


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 18080
    expect_total = int(sys.argv[2]) if len(sys.argv) > 2 else 1048576

    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
    s.connect(("127.0.0.1", port))
    s.sendall(b"GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n")

    # 先不读，逼服务端把发送缓冲填满、send 返回 EAGAIN
    time.sleep(0.5)

    data = b""
    while b"\r\n\r\n" not in data:
        chunk = s.recv(4096)
        if not chunk:
            print("FAIL: 响应头还没收全，对端就关闭了")
            sys.exit(1)
        data += chunk

    head_end = data.find(b"\r\n\r\n") + 4
    head = data[:head_end]
    body = data[head_end:]

    content_length = None
    for line in head.split(b"\r\n"):
        if line.lower().startswith(b"content-length:"):
            content_length = int(line.split(b":", 1)[1].strip())
    if content_length is None:
        print("FAIL: 响应头里没有 Content-Length")
        sys.exit(1)

    expected = head_end + content_length
    if expected != expect_total:
        print(f"FAIL: 头+Content-Length 推出来的总长 {expected} != 命令行预期 {expect_total}")
        sys.exit(1)

    # 慢读：每 4KB 睡 2ms
    received = len(body)
    while received < content_length:
        time.sleep(0.002)
        chunk = s.recv(4096)
        if not chunk:
            break
        received += len(chunk)
    total_received = received + head_end
    s.close()

    print(f"Content-Length={content_length}  头部字节={head_end}  预期总长={expect_total}")
    print(f"实收 body={received}  实收总字节={total_received}")

    if received == content_length and total_received == expected:
        print("SLOW CLIENT OK: 1MB 响应完整、无丢失")
        sys.exit(0)
    print("FAIL: 数据不完整（body 或总长不符）")
    sys.exit(1)


if __name__ == "__main__":
    main()
