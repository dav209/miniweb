# labs —— 网络编程基础实验

学习《Linux 网络编程》时写的独立小实验，每个验证一个具体机制。
不属于 MiniWeb 项目本体，保留是为了记录学习路径。

| 文件 | 验证什么 |
|---|---|
| `backlog_test.c` | `listen()` 的 backlog 参数：连接队列打满时新连接的行为 |
| `no_reuse.c` | 不设 `SO_REUSEADDR` 时，服务端重启会因 TIME_WAIT 报 `Address already in use` |
| `byte_order.c` | 主机字节序 vs 网络字节序，`htons` / `htonl` 的意义 |
| `echo_client.c` | 最小 TCP 客户端：socket → connect → send/recv |
| `file_server.c` | 用 `sendfile()` 做零拷贝文件传输，`strace` 可见只有一次系统调用 |
