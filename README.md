# MiniWeb

基于 `epoll` 多 Reactor 的 C++17 并发 HTTP/1.1 服务器，从零实现（无 boost / libevent / muduo 等网络库，也不使用第三方 HTTP 库）。

## 特性

- **主从 Reactor**：主线程 `accept4` + 轮询分发，4 个 IO 线程各自持有独立 `epoll`，连接用 `EPOLLET` 边沿触发。
- **HTTP/1.1 增量解析**：请求行 → 头部 → body 的状态机，支持半包/粘包、keep-alive、`Content-Length`；`GET` / `POST` / `HEAD` 支持，`PUT` / `DELETE` 返回 405 + `Allow`；错误码 400/404/405/411/413/501/505。
- **每连接读写缓冲**：写缓冲 + `EPOLLOUT` 按需注册/注销，`send()` 部分写（partial write）不丢数据；慢客户端不再空转烧 CPU、也不阻塞同 reactor 的其他连接。
- **线程池业务隔离**：IO 线程只做"收/解析/发送"，业务（路由、拼响应）丢给线程池；worker **不直接写 socket**，通过 `eventfd` 把响应字节投回该连接的宿主 IO 线程串行发送。
- **连接生命周期**：`shared_ptr` 管理 + `closed` 标记 + 事件批末释放，worker 持有连接期间不会悬空、不漏 fd。

## 架构

```text
┌──────────────────────────────────────────────────────────────┐
│                          main thread                         │
│  socket/bind/listen                    epoll_wait(listen_fd) │
│  accept4() ── round-robin ──► 4 个 SubReactor                 │
└───────────────────────────┬──────────────────────────────────┘
                            │ add_client(fd)，连接表 shared_ptr
      ┌─────────────────────┼─────────────────────┐
      ▼                     ▼                     ▼
┌─────────────┐       ┌─────────────┐       ┌─────────────┐
│ IO 线程 #0  │       │ IO 线程 #1  │  ...  │ IO 线程 #3  │
│ epoll + ET  │       │ epoll + ET  │       │ epoll + ET  │
│ 读/解析     │       │ 读/解析     │       │ 读/解析     │
│ 写缓冲+OUT  │       │ 写缓冲+OUT  │       │ 写缓冲+OUT  │
└──────┬──────┘       └──────┬──────┘       └──────┬──────┘
       │  完整请求，同一连接 in-flight=1 保响应顺序 │
       ▼                     ▼                     ▼
┌─────────────────────────────────────────────────────────────┐
│              ThreadPool（2 × 逻辑核数）                      │
│              业务：路由 / 生成响应字节（不碰 socket）        │
└───────────────────────────┬─────────────────────────────────┘
                            │ post_response()：响应字节入宿主
                            │ reactor 队列 + write(eventfd) 唤醒
                            ▼
┌─────────────────────────────────────────────────────────────┐
│ 宿主 IO 线程被 eventfd 唤醒 → 串行 append 写缓冲 → send()    │
│ 写不完时返回 EAGAIN → MOD 加 EPOLLOUT → 可写后继续           │
└─────────────────────────────────────────────────────────────┘
```

## 编译运行

```bash
cmake -B build
cmake --build build -j
./build/main_reactor 18080
```

参数：`./build/main_reactor <port> [response_bytes=102] [biz_sleep_us=0]`

- `response_bytes`：`GET /` 固定响应的总字节数，默认 102；
- `biz_sleep_us`：业务中模拟的耗时，单位微秒，默认 0，压测时可模拟耗时业务。

另有三个由同一份源码通过编译宏生成的可执行文件，供对照测试：

- `build/main_reactor`：正式实现（写缓冲 + 线程池）；
- `build/main_reactor_inline`：业务在 IO 线程内联执行，用于对照；
- `build/main_reactor_legacy`：旧 `send_all` 忙等写路径，用于对照。

快速验证：

```bash
curl --noproxy '*' -i  http://127.0.0.1:18080/           # 200 + 固定响应
curl --noproxy '*' -I  http://127.0.0.1:18080/           # HEAD
curl --noproxy '*' -X POST -d 'a=1&b=2' http://127.0.0.1:18080/echo   # 回显
curl --noproxy '*' -i  http://127.0.0.1:18080/nope       # 404
```

> 若本机设置了 `http_proxy`，curl 请加 `--noproxy '*'`，否则请求可能被代理转发。

### 路由

| 方法与路径 | 响应 |
|---|---|
| `GET /` | `200` + 固定响应，`Content-Length` 正确 |
| `HEAD /` | `200` + 同样的头，不发 body |
| `POST /echo` | `200` + 原样回显请求体 |
| `PUT` / `DELETE` | `405 Method Not Allowed` + `Allow: GET, POST, HEAD` |
| 其他 GET 路径 | `404 Not Found` |
| 其他未知方法 | `501 Not Implemented` |
| 非法请求 / 超限 body / 超载 | `400` / `413` / `503` |

## 目录结构

```text
linux-learn/
├── CMakeLists.txt
├── README.md
├── main_reactor.cpp      # 主线程：listen / accept / 分发
├── SubReactor.hpp        # IO 线程：epoll 事件循环、解析、写缓冲、eventfd 回投
├── HttpParser.hpp        # HTTP/1.1 增量解析状态机
├── Conn.hpp              # 每连接状态：缓冲 / 解析器 / 生命周期 / 在途任务
├── Buffer.hpp            # 可扩容读写缓冲：读指针复位、×2 扩容
├── ThreadPool.hpp        # 固定大小线程池：有界队列 + 统计计数
├── bench.sh              # 逐级加压压测
├── t1_matrix.sh          # T1 写缓冲 A/B/C 对照实验
├── t1_slow_client.py     # T1 1MB 慢客户端完整性校验
├── t1_slow_clients.py    # T1 慢客户端干扰源
├── t2_accept.py / .sh    # T2 解析/路由验收
├── t3_accept.py / .sh    # T3 功能验收与回归
├── t3_trace.sh           # 线程证据：业务在 worker、发送在 IO 线程
├── t3_bench.sh           # T3 压测对比：线程池 vs 内联
├── .gitignore
├── labs/                 # 课程实验代码，非本项目
└── .vscode/
```

## 压测数据

**测试环境**：Ubuntu 24.04 (WSL2)，20 逻辑核，g++ 13.3，4 个 IO 线程；`wrk -t4 -d10s --latency`，HTTP keep-alive，loopback。数据为多轮实测的中位数或逐轮值；WSL 宿主机偶发停顿会影响单次 P99。更高并发档位未列入，因为 `wrk -t4` 客户端本身会先饱和。

### 表 1：T0 基线（固定 200 响应，无写缓冲、无线程池）

| 并发 | QPS | P99 | 平均延迟 |
|---|---|---|---|
| 100 | 155,727 | 1.55 ms | 0.62 ms |
| 500 | 209,909 | 7.18 ms | 2.23 ms |

### 表 2：T1 写缓冲 + EPOLLOUT

102B 同尺寸对照，同机、同 wrk 参数，3 轮中位数：

| 并发 | T0 | T1 写缓冲版 | 变化 |
|---|---|---|---|
| 100 | 155,727 | 157,833 | +1.4% |
| 500 | 209,909 | 205,292 | −2.2% |

慢客户端场景（1MB 响应）：

| 指标 | 旧实现 | 新实现 |
|---|---|---|
| 单条慢客户端：服务端 CPU | 85.0% | **0.0%** |
| 单条慢客户端：1MB 数据完整性 | 完整 | 完整 |
| 40 个 80KB/s 慢读者干扰下 wrk c=40 的 QPS | **0** | **849.77** |
| 40 个慢读者 12s 内收到数据 | 4.34 MB | **36.67 MB** |

写缓冲的价值不在快速客户端吞吐，而在慢客户端不再拖死同 reactor 的其他连接。

### 表 3：T3 线程池与内联实现的对照（业务耗时 1ms）

| 配置 | 并发 | QPS | P99 |
|---|---|---|---|
| 线程池 + 1ms 业务 | 100 | 36,264 / 35,823 | 3.03 / 3.12 ms |
| 内联业务 + 1ms | 100 | 3,644 / 3,626 | 28.29 ms |
| 线程池 + 1ms 业务 | 500 | 33,030 / 35,685 | 717 / 14.31 ms¹ |
| 内联业务 + 1ms | 500 | 3,285 / 3,670 | 949 / 139 ms¹ |

¹ 该轮为 WSL 宿主停顿造成的单次尖峰，同配置重跑恢复到约 14ms；两组均 `Socket errors = 0`。

同样 1ms 业务，线程池版吞吐约为内联实现的 10 倍，P99 从 28ms 降到 3ms。绝对 QPS 依赖机器，比较时看相对倍数。

### 表 4：纯转发吞吐与线程池成本

| 版本 | 102B、零业务耗时 c=100 | c=500 |
|---|---|---|
| T1/T2 架构（业务在 IO 线程） | ~158,000 | ~205,000 |
| T3（线程池 + eventfd） | ~65,000（67,296 / 63,246） | ~69,000 |

线程池每请求要经过 worker 唤醒和 eventfd 唤醒两次线程切换，纯转发场景最大吞吐从约 15.8 万/20.5 万降到约 6.5 万/6.9 万，约 −6 成。这是明确的取舍：用吞吐换业务隔离，收益只在有耗时业务时体现。

## 不支持的 / 已知限制

- **不支持 `Transfer-Encoding: chunked`**：返回 `501`。当前只做 `Content-Length` 一条路径，避免长度歧义和请求走私。
- **没有静态文件服务**：只有 `GET /` 固定响应和 `/echo`；静态文件、大文件发送未实现，需要先支持流式发送。
- **不支持 HTTP/2、HTTPS/TLS**：只做 HTTP/1.1 明文。
- **单条响应上限 1MB**（写缓冲高水位）：超过会断开连接；`POST /echo` 的 body 超过约 1MB 返回 `413`。
- **请求体上限 8MB**：超过返回 `413`。
- **pipelining 只保证正确、不做并行**：同一连接 `in-flight=1`，粘包中的多个请求串行处理，响应顺序正确但不追求吞吐。
- **4 个 IO 线程固定**，未做配置化；worker 数 = 2 × 逻辑核数，上限 64。
- **没有空闲连接超时/清理**：慢速大 body 可能长期占内存，计划中。
- **没有异步日志**：当前使用 `printf` 和调试 trace，计划中。
- **没有优雅退出**：`Ctrl-C` 直接终止，未做 SIGINT 处理与线程 join，计划中。

## 设计取舍

- **ET 必须读干净**：`EPOLLET` 下必须 `recv` 到 `EAGAIN`，否则剩余数据不会再触发事件。
- **EPOLLOUT 按需**：只在写缓冲非空（`send` 返回 `EAGAIN`）时 `MOD` 加，写空立刻注销；常驻会让 `epoll_wait` 空转。
- **写缓冲上限 1MB**：对端长期不读属异常，主动断开而不是无限堆内存；更大响应留待流式发送。
- **线程数 2N**：业务含等待，属 IO 密集型，2N 合适；纯 CPU 密集应改 N+1。20 核上 40 个 worker 对等待型业务是合理 oversubscription，对 CPU 型则不合适。
- **单连接串行**：`in-flight=1` + 每连接 `pending_reqs` 队列，用一点吞吐换响应顺序正确。
- **Conn 用 `shared_ptr`**：worker 任务持有连接时，IO 线程关闭连接会立即归还 fd，但对象存活到最后一个任务释放；配合 `closed` 标记安全丢弃迟到任务。

## 验收脚本

| 脚本 | 用途 |
|---|---|
| `bash bench.sh 18080` | 逐级加压，默认 c=100/500，每档 10s，输出 QPS/P99/平均延迟/Socket errors |
| `bash t1_matrix.sh` | T1 写缓冲 A/B/C 三组同尺寸对照 |
| `python3 t1_slow_client.py 18080 1048576` | 1MB 慢客户端完整性与 CPU 校验 |
| `python3 t1_slow_clients.py 18080 40 1048576 12 50` | 40 路慢读者干扰源 |
| `bash t2_accept.sh` | T2 解析/路由 9 项回归 |
| `bash t3_accept.sh` | T3 功能验收与回归 |
| `bash t3_trace.sh` | 打印线程 id，验证业务在 worker、发送在 IO 线程 |
| `bash t3_bench.sh` | 1ms 业务下线程池与内联的压测对比 |

## Roadmap

- [x] T0 编译验证 + 基线压测
- [x] T1 写缓冲 + EPOLLOUT 事件驱动
- [x] T2 HTTP/1.1 解析状态机 + 路由 + 半关闭
- [x] T3 线程池 + eventfd 跨线程投递 + `shared_ptr` 生命周期
- [ ] T4 定时器清理空闲连接
- [ ] T5 异步日志
- [ ] T6 单元测试 + 构建/文档完善
- [ ] T7 优雅退出
- [ ] T8 压测数据汇总
- [ ] 流式发送（大文件/静态文件）、chunked
