#!/usr/bin/env python3
"""T2 验收：HTTP 解析 + 路由 + keep-alive + 半包/粘包 + P1 半关闭。

用法：python3 t2_accept.py [端口，默认 18080]
前提：main_reactor 已在该端口启动（默认固定响应 body = "Hello MiniWeb"）。
全部用例都用裸 socket 直连，不经过任何 HTTP 代理，测的是服务器真实行为。
"""

import socket
import sys
import time

HOST = "127.0.0.1"
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18080
FIXED_BODY = b"Hello MiniWeb"   # 默认 102B 固定响应的 body
RESULTS = []


class CaseFail(Exception):
    pass


def open_conn():
    s = socket.create_connection((HOST, PORT), timeout=3)
    s.settimeout(3)
    return s


def read_response(sock, buf):
    """从 buf + socket 里读一个完整响应（按 Content-Length），返回 (status, headers, body, 剩余buf)。"""
    while b"\r\n\r\n" not in buf:
        data = sock.recv(65536)
        if not data:
            raise CaseFail("还没收到完整响应头连接就被关闭")
        buf += data
    head, buf = buf.split(b"\r\n\r\n", 1)
    lines = head.split(b"\r\n")
    parts = lines[0].split(b" ")
    if len(parts) < 2 or not parts[0].startswith(b"HTTP/1."):
        raise CaseFail(f"非法状态行: {lines[0]!r}")
    status = int(parts[1])
    headers = {}
    for line in lines[1:]:
        if b":" in line:
            k, v = line.split(b":", 1)
            headers[k.strip().lower().decode()] = v.strip().decode()
    if "content-length" not in headers:
        raise CaseFail("响应缺少 Content-Length")
    cl = int(headers["content-length"])
    while len(buf) < cl:
        data = sock.recv(65536)
        if not data:
            raise CaseFail("还没收到完整 body 连接就被关闭")
        buf += data
    return status, headers, buf[:cl], buf[cl:]


def build_request(path, method="GET", body=b"", close=False):
    head = f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n"
    if method == "POST":
        head += f"Content-Length: {len(body)}\r\n"
    if close:
        head += "Connection: close\r\n"
    else:
        head += "Connection: keep-alive\r\n"
    head += "\r\n"
    return head.encode() + body


def run(name, fn):
    try:
        ok = bool(fn())
        RESULTS.append((name, ok, ""))
        print(("PASS  " if ok else "FAIL  ") + name)
    except Exception as exc:   # noqa: BLE001 - 用例失败要打印原因而不是崩掉
        RESULTS.append((name, False, str(exc)))
        print(f"FAIL  {name}  ({exc})")


# ---------- 用例 ----------

def case_get_root():
    s = open_conn()
    s.sendall(build_request("/"))
    st, headers, body, _ = read_response(s, b"")
    s.close()
    return (st == 200
            and body == FIXED_BODY
            and headers.get("content-length") == str(len(FIXED_BODY))
            and headers.get("content-type") == "text/plain"
            and headers.get("connection", "").lower() == "keep-alive")


def case_404():
    s = open_conn()
    s.sendall(build_request("/no-such-path"))
    st, _, _, _ = read_response(s, b"")
    s.close()
    return st == 404


def case_post_echo_3kb():
    payload = b"a" * 3000
    s = open_conn()
    s.sendall(build_request("/echo", method="POST", body=payload))
    st, headers, body, _ = read_response(s, b"")
    s.close()
    return (st == 200
            and body == payload
            and headers.get("content-length") == "3000")


def case_keepalive_5():
    s = open_conn()
    buf = b""
    ok = True
    for _ in range(5):
        s.sendall(build_request("/"))
        st, _, body, buf = read_response(s, buf)
        ok = ok and st == 200 and body == FIXED_BODY
    s.close()
    return ok


def case_half_packet():
    raw = build_request("/")
    s = open_conn()
    s.sendall(raw[:12])       # 只发 12 字节就停（半包）
    time.sleep(0.1)
    s.sendall(raw[12:])
    st, _, body, _ = read_response(s, b"")
    s.close()
    return st == 200 and body == FIXED_BODY


def case_pipelined():
    s = open_conn()
    s.sendall(build_request("/") + build_request("/"))   # 粘包：两个完整请求一次发
    st1, _, b1, buf = read_response(s, b"")
    st2, _, b2, _ = read_response(s, buf)
    s.close()
    return st1 == 200 and st2 == 200 and b1 == FIXED_BODY and b2 == FIXED_BODY


def case_bad_request():
    s = open_conn()
    s.sendall(b"GARBAGE\r\n\r\n")   # 没有请求行结构 → 400
    st, _, _, _ = read_response(s, b"")
    s.close()
    return st == 400


def case_413():
    s = open_conn()
    # 只发请求头：声明 9MB body（> 协议层 8MB 上限），服务器应当直接 413，不需要真发 body
    s.sendall(b"POST /echo HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 9000000\r\n\r\n")
    st, _, _, _ = read_response(s, b"")
    s.close()
    return st == 413


def case_half_close_p1():
    s = open_conn()
    s.sendall(build_request("/"))
    s.shutdown(socket.SHUT_WR)      # P1：发完请求就关写端，服务器必须仍把响应发完
    st, _, body, _ = read_response(s, b"")
    eof = False
    try:
        eof = (s.recv(1) == b"")    # 响应发完后服务器才关闭
    except OSError:
        eof = False
    s.close()
    return st == 200 and body == FIXED_BODY and eof


CASES = [
    ("GET / → 200 + 正确 Content-Length", case_get_root),
    ("GET /no-such-path → 404", case_404),
    ("POST /echo 回显 3KB body", case_post_echo_3kb),
    ("keep-alive 单连接连续 5 个请求", case_keepalive_5),
    ("半包：同一请求分两次 send", case_half_packet),
    ("粘包：一次 send 两个完整请求", case_pipelined),
    ("非法请求 → 400", case_bad_request),
    ("Content-Length 超限 → 413", case_413),
    ("P1 半关闭：响应完整后才关闭", case_half_close_p1),
]


def main():
    print(f"T2 验收：{HOST}:{PORT}")
    for name, fn in CASES:
        run(name, fn)
    passed = sum(1 for _, ok, _ in RESULTS if ok)
    print(f"\n结果：{passed}/{len(RESULTS)} 通过")
    sys.exit(0 if passed == len(RESULTS) else 1)


if __name__ == "__main__":
    main()
