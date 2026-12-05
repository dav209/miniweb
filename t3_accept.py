#!/usr/bin/env python3
"""T3 新增功能验收：HEAD 支持、PUT/DELETE → 405 + Allow、未知方法 → 501、keep-alive 兼容。

用法：python3 t3_accept.py [端口，默认 18080]
前提：main_reactor 已在该端口启动（默认 GET / 固定 body = "Hello MiniWeb"）。
全部用例裸 socket 直连，不经过代理。
"""

import socket
import sys

HOST = "127.0.0.1"
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18080
FIXED_BODY = b"Hello MiniWeb"
RESULTS = []


class CaseFail(Exception):
    pass


def open_conn():
    s = socket.create_connection((HOST, PORT), timeout=3)
    s.settimeout(3)
    return s


def read_head(sock, buf):
    """只读到响应头结束（不读 body）——HEAD 用例专用。"""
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
    return status, headers, buf


def read_response(sock, buf):
    status, headers, buf = read_head(sock, buf)
    if "content-length" not in headers:
        raise CaseFail("响应缺少 Content-Length")
    cl = int(headers["content-length"])
    while len(buf) < cl:
        data = sock.recv(65536)
        if not data:
            raise CaseFail("还没收到完整 body 连接就被关闭")
        buf += data
    return status, headers, buf[:cl], buf[cl:]


def req(path, method="GET"):
    return (f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n"
            f"Connection: keep-alive\r\n\r\n").encode()


def run(name, fn):
    try:
        ok = bool(fn())
        RESULTS.append((name, ok, ""))
        print(("PASS  " if ok else "FAIL  ") + name)
    except Exception as exc:   # noqa: BLE001
        RESULTS.append((name, False, str(exc)))
        print(f"FAIL  {name}  ({exc})")


# ---------- 用例 ----------

def case_head_root():
    s = open_conn()
    buf = b""
    s.sendall(req("/", "HEAD"))
    status, headers, buf = read_head(s, buf)
    ok_head = (status == 200
               and headers.get("content-length") == str(len(FIXED_BODY))
               and headers.get("connection", "").lower() == "keep-alive")
    # HEAD 不能有 body：紧接着在同一连接上发 GET，如果服务端给 HEAD 发了 body，
    # 这些字节会污染下一次响应的解析，下面的 read_response 会直接失败
    s.sendall(req("/"))
    st2, _, body, buf = read_response(s, buf)
    s.close()
    return ok_head and st2 == 200 and body == FIXED_BODY


def case_head_404():
    s = open_conn()
    s.sendall(req("/nope", "HEAD"))
    status, headers, _ = read_head(s, b"")
    s.close()
    return status == 404 and headers.get("content-length") is not None


def case_put_405():
    s = open_conn()
    buf = b""
    s.sendall(req("/", "PUT"))
    status, headers, body, buf = read_response(s, buf)
    allow = headers.get("allow", "")
    ok = (status == 405
          and "GET" in allow and "POST" in allow and "HEAD" in allow
          and headers.get("connection", "").lower() == "keep-alive")
    # 405 之后连接仍可复用（keep-alive 没被破坏）
    s.sendall(req("/"))
    st2, _, body2, buf = read_response(s, buf)
    s.close()
    return ok and st2 == 200 and body2 == FIXED_BODY


def case_delete_405():
    s = open_conn()
    s.sendall(req("/echo", "DELETE"))
    status, headers, _, _ = read_response(s, b"")
    s.close()
    return status == 405 and headers.get("allow", "") == "GET, POST, HEAD"


def case_patch_501():
    s = open_conn()
    s.sendall(req("/", "PATCH"))
    status, _, _, _ = read_response(s, b"")
    s.close()
    return status == 501


CASES = [
    ("HEAD / → 200 + Content-Length + 无 body", case_head_root),
    ("HEAD /nope → 404（无 body）", case_head_404),
    ("PUT / → 405 + Allow: GET, POST, HEAD", case_put_405),
    ("DELETE /echo → 405 + Allow", case_delete_405),
    ("PATCH / → 501（未知方法）", case_patch_501),
]


def main():
    print(f"T3 验收：{HOST}:{PORT}")
    for name, fn in CASES:
        run(name, fn)
    passed = sum(1 for _, ok, _ in RESULTS if ok)
    print(f"\n结果：{passed}/{len(RESULTS)} 通过")
    sys.exit(0 if passed == len(RESULTS) else 1)


if __name__ == "__main__":
    main()
