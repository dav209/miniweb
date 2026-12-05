#pragma once

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Conn.hpp"
#include "ThreadPool.hpp"

// ===== 编译期开关 =====
// MINIWEB_USE_WRITEBUF：1 = 写缓冲 + EPOLLOUT；0 = 旧 send_all 忙等（B/C 对照实验用）
#ifndef MINIWEB_USE_WRITEBUF
#define MINIWEB_USE_WRITEBUF 1
#endif
static constexpr bool kUseWriteBuf = (MINIWEB_USE_WRITEBUF != 0);

// MINIWEB_INLINE_BIZ：1 = 对照组：业务直接在 IO 线程里执行（含 sleep 模拟耗时），
// 用来量化"IO 线程做业务"的吞吐塌方；0 = T3 正式实现（业务进线程池）
#ifndef MINIWEB_INLINE_BIZ
#define MINIWEB_INLINE_BIZ 0
#endif
static constexpr bool kInlineBiz = (MINIWEB_INLINE_BIZ != 0);

// 单次 recv 的目标大小
static constexpr std::size_t kRecvChunk = 64 * 1024;
// 读缓冲高水位：未解析的请求字节上限（解析器会把 body 搬进自己的缓冲，这里只是兜底保护）
static constexpr std::size_t kReadHighWater = 1024 * 1024;
// 写缓冲高水位：Lead 的 P2 明确 T2 先保持 1MB 不动（本轮同样不做大文件/大响应）。
// 已知限制：单条响应（头 + body）不能超过 1MB，超过时连接会被主动断开；
// 大响应/静态大文件要等后续任务改成"流式发送（分块 + EPOLLOUT）"再放开。
static constexpr std::size_t kWriteHighWater = 1024 * 1024;
// echo 的响应体也要塞进写缓冲：协议层请求体上限是 8MB（超过 413），
// 但 1MB 写缓冲装不下超过约 1MB 的回显响应，所以再设一道上限；超过时按 413 处理。
static constexpr std::size_t kMaxEchoBody = kWriteHighWater - 1024;

// 单连接最多积压多少个"已解析、还没交给 worker"的请求（粘包/流水线极端场景的背压）
static constexpr std::size_t kMaxPendingRequests = 16;
// 每处理多少个请求打印一次统计（证明任务零丢失、队列没打满）
static constexpr std::uint64_t kStatsInterval = 1000;
// trace 日志最多打多少条（避免热路径刷屏）
static constexpr int kTraceLimit = 10;

// 连接在 epoll 上的基础事件：ET 读 + 对端半关闭通知。
// EPOLLOUT 不在这里：它只在写缓冲非空时临时加上（常驻会导致 epoll_wait 空转烧 CPU）
static constexpr uint32_t kBaseEvents = EPOLLIN | EPOLLET | EPOLLRDHUP;

// worker → IO 线程的"发送任务"：只带响应字节，不带 socket 操作。
// worker 永远不直接调用 send()，而是把任务塞回宿主 reactor 的队列，由 IO 线程串行写
//（多线程写同一个 fd 会乱序/交错，这是 T3 的核心约束）。
struct SendTask {
    std::shared_ptr<Conn> conn;
    std::string data;
    bool close_after = false;
};

class SubReactor {
public:
    SubReactor(std::shared_ptr<const std::string> fixed_body,
               ThreadPool* pool,
               int biz_sleep_us,
               int reactor_index,
               bool trace)
        : fixed_body_(std::move(fixed_body)),
          pool_(pool),
          biz_sleep_us_(biz_sleep_us),
          index_(reactor_index),
          trace_(trace) {
        epfd_ = epoll_create1(0);
        event_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (epfd_ == -1 || event_fd_ == -1) {
            perror("SubReactor: epoll_create1/eventfd");
            return;
        }
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        // data.ptr == nullptr 标记"这是本 reactor 的唤醒事件"（T3 里由 worker 线程写 eventfd 触发）
        ev.data.ptr = nullptr;
        if (epoll_ctl(epfd_, EPOLL_CTL_ADD, event_fd_, &ev) == -1) {
            perror("SubReactor: epoll_ctl ADD eventfd");
        }
    }

    ~SubReactor() {
        if (event_fd_ >= 0) close(event_fd_);
        if (epfd_ >= 0) close(epfd_);
    }

    SubReactor(const SubReactor&) = delete;
    SubReactor& operator=(const SubReactor&) = delete;

    // 由主线程 accept 后调用（跨线程），把新连接交给本 reactor
    void add_client(int client_fd) {
        auto conn = std::make_shared<Conn>(client_fd, now_ms());
        conn->owner = this;
        Conn* raw = conn.get();

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.data.ptr = raw;
        ev.events = kBaseEvents;

        // 先把 Conn 放进连接表，再 epoll_ctl ADD：
        // 这样本线程收到事件时一定能查到并持有这个 Conn，不会出现"事件先到、对象还没入表"的空窗
        {
            std::lock_guard<std::mutex> lk(conns_mu_);
            conns_.emplace(client_fd, conn);
        }
        if (epoll_ctl(epfd_, EPOLL_CTL_ADD, client_fd, &ev) == -1) {
            perror("epoll_ctl ADD client");
            // ADD 失败说明这个 fd 不会产生事件：直接从表里摘掉，shared_ptr 析构时 close(fd)
            std::lock_guard<std::mutex> lk(conns_mu_);
            conns_.erase(client_fd);
        }
    }

    // worker 线程调用：把算好的响应字节投递回本 reactor，由 IO 线程串行写 socket
    void post_response(std::shared_ptr<Conn> conn, std::string data, bool close_after) {
        {
            std::lock_guard<std::mutex> lk(out_mu_);
            out_tasks_.push_back(SendTask{std::move(conn), std::move(data), close_after});
        }
        uint64_t one = 1;
        const ssize_t w = write(event_fd_, &one, sizeof(one));
        (void)w;   // eventfd 非阻塞；写失败只可能是计数溢出/reactor 已停，忽略即可
    }

    void loop() {
        if (trace_) {
            printf("[IO  ] reactor=%d tid=%lu 启动\n", index_, thread_id());
            fflush(stdout);
        }
        struct epoll_event events[1024];
        while (true) {
            const int nfds = epoll_wait(epfd_, events, 1024, -1);
            if (nfds == -1) {
                if (errno == EINTR) continue;
                perror("epoll_wait");
                break;
            }
            for (int i = 0; i < nfds; ++i) {
                const uint32_t ev = events[i].events;

                // 唤醒事件：worker 线程投递了发送任务，先读 eventfd 再消费任务队列
                if (events[i].data.ptr == nullptr) {
                    drain_eventfd();
                    process_out_tasks();
                    continue;
                }

                Conn* conn = static_cast<Conn*>(events[i].data.ptr);
                if (conn->closed) continue;   // 同一批事件里可能已被关闭（retired_ 保证指针有效）

                if (ev & EPOLLERR) {
                    close_conn(conn);
                    continue;
                }
                // P1 半关闭：对端发 FIN 只打标记，等响应发完再关
                if (ev & (EPOLLHUP | EPOLLRDHUP)) conn->peer_closed = true;

                bool alive = true;
                if (ev & (EPOLLIN | EPOLLRDHUP)) alive = on_readable(conn);
                if (alive && (ev & (EPOLLOUT | EPOLLHUP))) alive = on_writable(conn);
                // 兜底：对端已关、没有待发数据、也没有在途任务/待处理请求时才回收
                if (alive && conn->peer_closed && conn->wbuf.readable() == 0 && !conn->want_write &&
                    !conn->in_flight && conn->pending_reqs.empty()) {
                    close_conn(conn);
                }
            }
            // 这一批事件处理完再释放已关闭连接的 shared_ptr：
            // 防止本轮 events[] 里残留的同一 fd 事件解引用到已释放的 Conn（stale data.ptr）。
            retired_.clear();
        }
    }

private:
    enum class FlushResult { kDone, kBlocked, kError };

    static unsigned long thread_id() {
        return static_cast<unsigned long>(
            std::hash<std::thread::id>{}(std::this_thread::get_id()));
    }

    void drain_eventfd() {
        uint64_t val;
        while (read(event_fd_, &val, sizeof(val)) > 0) {
        }
    }

    std::shared_ptr<Conn> find_shared(int fd) {
        std::lock_guard<std::mutex> lk(conns_mu_);
        const auto it = conns_.find(fd);
        if (it == conns_.end()) return nullptr;
        return it->second;
    }

    // 关闭连接（IO 线程）：标记 closed → 摘 epoll → close(fd) → 摘连接表，
    // 对象本身放进 retired_，等本批事件处理完再释放；worker 手里的 shared_ptr 继续保活到任务被丢弃为止。
    void close_conn(Conn* conn) {
        if (conn == nullptr || conn->closed) return;
        conn->closed = true;
        conn->pending_reqs.clear();   // 还没交给 worker 的请求作废
        const int fd = conn->fd;
        if (fd >= 0) {
            epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
            conn->fd = -1;
            ::close(fd);
        }
        std::shared_ptr<Conn> keep;
        {
            std::lock_guard<std::mutex> lk(conns_mu_);
            const auto it = conns_.find(fd);
            if (it != conns_.end()) {
                keep = it->second;
                conns_.erase(it);
            }
        }
        if (keep) retired_.push_back(std::move(keep));
    }

    // ===== 读路径 =====
    bool on_readable(Conn* conn) {
        char tmp[kRecvChunk];
        bool eof = false;
        while (true) {
            const ssize_t n = recv(conn->fd, tmp, sizeof(tmp), 0);
            if (n > 0) {
                conn->rbuf.append(tmp, static_cast<std::size_t>(n));
                if (!process_requests(conn)) return false;   // 解析/派发过程中可能已关闭连接
                if (conn->rbuf.readable() > kReadHighWater) {
                    close_conn(conn);
                    return false;
                }
                if (conn->close_after_flush) break;          // 已决定关闭：不再读后续输入
                continue;
            }
            if (n == 0) {                 // P1 半关闭：先别关
                eof = true;
                break;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;   // ET：读干净了
            if (errno == EINTR) continue;
            close_conn(conn);
            return false;
        }
        conn->last_active_ms = now_ms();
        if (eof) conn->peer_closed = true;

        if (conn->close_after_flush) {
            conn->rbuf.retrieve_all();
        } else if (!process_requests(conn)) {
            return false;
        }
        return flush_and_maybe_close(conn);
    }

    bool on_writable(Conn* conn) {
        const FlushResult r = flush_wbuf(conn);
        if (r == FlushResult::kError) {
            close_conn(conn);
            return false;
        }
        if (r == FlushResult::kBlocked) return true;   // ET 会在发送缓冲腾出空间时再给边沿
        return finish_if_drained(conn);
    }

    // ===== 解析 → 请求队列 → 线程池派发 =====
    // 返回 false 表示连接已关闭（调用方不能再碰 conn）
    bool process_requests(Conn* conn) {
        while (true) {
            std::size_t consumed = 0;
            const HttpParser::Status st = conn->parser.consume(
                conn->rbuf.peek(), conn->rbuf.readable(), consumed);
            conn->rbuf.retrieve(consumed);

            if (st == HttpParser::Status::kNeedMore) return true;   // 半包：等下次数据

            if (st == HttpParser::Status::kError) {
                // 解析层错误（400/413/...）：直接在 IO 线程回错误响应并关闭，不进业务线程池
                conn->close_after_flush = true;
                conn->pending_reqs.clear();   // 已解析但没派发的请求作废，否则 finish_if_drained 永远不关
                conn->rbuf.retrieve_all();
                return enqueue_error(conn, conn->parser.error_status(), true);
            }

            if (consumed == 0) {   // 防御：正常不会发生，避免死循环
                conn->parser.reset();
                return true;
            }
            // kComplete：把请求搬进待处理队列（move，不拷贝 body）
            conn->pending_reqs.push_back(conn->parser.take_request());
            conn->parser.reset();
            ++parsed_;

            if (conn->pending_reqs.size() > kMaxPendingRequests) {
                // 单连接流水线积压过多：503 并关闭（背压，避免内存被一条连接撑爆）
                conn->pending_reqs.clear();
                conn->close_after_flush = true;
                conn->rbuf.retrieve_all();
                return enqueue_error(conn, 503, true);
            }
            if (parsed_ % kStatsInterval == 0) print_stats();
            if (!dispatch_next(conn)) {
                conn->rbuf.retrieve_all();
                return !conn->closed;   // 派发失败已做背压处理；连接已关则返回 false
            }
            if (conn->closed) return false;
            if (conn->close_after_flush) {
                conn->rbuf.retrieve_all();
                return true;
            }
        }
    }

    // 把该连接队首请求交给线程池（同一连接同时最多一个在途任务，保证响应顺序）
    // 返回 false 表示需要停止继续解析（连接将关闭或已关闭）
    bool dispatch_next(Conn* conn) {
        if (conn->closed) return false;
        if (conn->in_flight || conn->pending_reqs.empty()) return true;
        if (conn->close_after_flush) return true;

        HttpRequest req = std::move(conn->pending_reqs.front());
        conn->pending_reqs.pop_front();
        conn->in_flight = true;

        auto conn_sp = find_shared(conn->fd);
        if (!conn_sp) {           // 理论上不会发生（连接还在事件里处理）
            conn->in_flight = false;
            return false;
        }

        if constexpr (kInlineBiz) {
            // 对照组：业务直接在 IO 线程做（sleep 会卡住整个 reactor），用于压测对比
            run_business(std::move(conn_sp), std::move(req), fixed_body_, biz_sleep_us_, trace_);
            return true;
        } else {
            const bool ok = (pool_ != nullptr) && pool_->try_enqueue(
                [conn_sp = std::move(conn_sp), req = std::move(req),
                 fixed = fixed_body_, sleep_us = biz_sleep_us_, tr = trace_]() mutable {
                    SubReactor::run_business(std::move(conn_sp), std::move(req),
                                             std::move(fixed), sleep_us, tr);
                });
            if (!ok) {
                // 线程池队列满：回 503 并关闭连接（背压），丢弃该连接剩余流水线请求
                conn->in_flight = false;
                conn->pending_reqs.clear();
                conn->close_after_flush = true;
                enqueue_error(conn, 503, true);
                return false;
            }
            return true;
        }
    }

    // ===== 业务（在 worker 线程执行；worker 绝不直接 send，只把响应投递回 IO 线程）=====
    static void run_business(std::shared_ptr<Conn> conn, HttpRequest req,
                             std::shared_ptr<const std::string> fixed_body,
                             int biz_sleep_us, bool trace) {
        // 模拟耗时业务：T3 验收用（默认 0，压测时传 1000us 看 IO 线程是否被业务拖死）
        if (biz_sleep_us > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(biz_sleep_us));
        }
        if (trace) {
            static std::atomic<int> traced{0};
            if (traced.fetch_add(1, std::memory_order_relaxed) < kTraceLimit) {
                printf("[BIZ ] tid=%lu path=%s\n", thread_id(), req.path.c_str());
                fflush(stdout);
            }
        }
        std::string resp;
        bool close_after = !req.keep_alive;
        build_response_for(req, *fixed_body, resp, close_after);
        // 关键：worker 不写 socket，只把"要发的字节"投回宿主 IO 线程
        conn->owner->post_response(std::move(conn), std::move(resp), close_after);
    }

    // 纯业务路由：根据请求生成完整响应字节（不碰 socket）
    static void build_response_for(const HttpRequest& req, const std::string& fixed_body,
                                   std::string& out, bool& close_after) {
        close_after = !req.keep_alive;

        if (req.method == "GET") {
            if (req.path == "/") {
                out = make_response_bytes(200, "text/plain", fixed_body.data(), fixed_body.size(),
                                          true, nullptr, close_after);
                return;
            }
            out = make_error_bytes(404, false, close_after);
            return;
        }
        if (req.method == "HEAD") {
            // HEAD：返回和 GET 一样的头（Content-Length 是 GET 会发的 body 长度），但不发 body
            if (req.path == "/") {
                out = make_response_bytes(200, "text/plain", fixed_body.data(), fixed_body.size(),
                                          false, nullptr, close_after);
                return;
            }
            out = make_error_bytes(404, true, close_after);
            return;
        }
        if (req.method == "POST") {
            if (req.path == "/echo") {
                if (req.body.size() > kMaxEchoBody) {
                    close_after = true;
                    out = make_error_bytes(413, false, true);
                    return;
                }
                out = make_response_bytes(200, "text/plain", req.body.data(), req.body.size(),
                                          true, nullptr, close_after);
                return;
            }
            out = make_error_bytes(404, false, close_after);
            return;
        }
        if (req.method == "PUT" || req.method == "DELETE") {
            // 已知方法但本服务器不提供：405 + Allow（RFC 7231 要求 Allow 列出支持的方法）
            out = make_error_bytes(405, false, close_after, "Allow: GET, POST, HEAD\r\n");
            return;
        }
        out = make_error_bytes(501, false, close_after);
    }

    static std::string make_response_bytes(int status, const char* content_type,
                                           const char* body, std::size_t body_len,
                                           bool include_body, const char* extra_headers,
                                           bool close_after) {
        std::string out;
        out.reserve(160 + (include_body ? body_len : 0));
        out += "HTTP/1.1 ";
        out += std::to_string(status);
        out += ' ';
        out += status_reason(status);
        out += "\r\nContent-Type: ";
        out += content_type;
        out += "\r\nContent-Length: ";
        out += std::to_string(body_len);
        out += "\r\nConnection: ";
        out += close_after ? "close" : "keep-alive";
        out += "\r\n";
        if (extra_headers != nullptr && *extra_headers != '\0') out += extra_headers;
        out += "\r\n";
        if (include_body && body_len > 0) out.append(body, body_len);
        return out;
    }

    static std::string make_error_bytes(int status, bool head_only, bool close_after,
                                        const char* extra_headers = nullptr) {
        std::string body = status_reason(status);
        body += '\n';
        return make_response_bytes(status, "text/plain", body.data(), body.size(),
                                   !head_only, extra_headers, close_after);
    }

    static const char* status_reason(int status) {
        switch (status) {
            case 200: return "OK";
            case 400: return "Bad Request";
            case 404: return "Not Found";
            case 405: return "Method Not Allowed";
            case 411: return "Length Required";
            case 413: return "Payload Too Large";
            case 500: return "Internal Server Error";
            case 501: return "Not Implemented";
            case 503: return "Service Unavailable";
            case 505: return "HTTP Version Not Supported";
            default: return "Error";
        }
    }

    // ===== IO 线程串行写：消费 worker 投递回来的发送任务 =====
    void process_out_tasks() {
        std::deque<SendTask> tasks;
        {
            std::lock_guard<std::mutex> lk(out_mu_);
            tasks.swap(out_tasks_);
        }
        for (auto& t : tasks) {
            Conn* conn = t.conn.get();
            if (conn->closed) continue;   // 连接已关：任务丢弃（shared_ptr 保证对象到这里都不悬空）
            conn->in_flight = false;      // 这条连接的业务任务完成了（无论后面发不发）
            if (conn->close_after_flush) {
                // 已决定关闭（错误响应 / Connection: close / 背压）：本任务作废，写缓冲排空后关闭
                if (conn->wbuf.readable() == 0) close_conn(conn);
                continue;
            }

            if (t.close_after) {
                conn->close_after_flush = true;
                conn->pending_reqs.clear();
            }
            if (trace_) {
                static std::atomic<int> traced{0};
                if (traced.fetch_add(1, std::memory_order_relaxed) < kTraceLimit) {
                    printf("[SEND] tid=%lu fd=%d bytes=%zu\n", thread_id(), conn->fd, t.data.size());
                    fflush(stdout);
                }
            }
            if (!enqueue_bytes(conn, t.data.data(), t.data.size())) continue;
            ++sent_;
            if (sent_ % kStatsInterval == 0) print_stats();
            if (!finish_if_drained(conn)) continue;
            if (!conn->close_after_flush && !conn->closed) {
                dispatch_next(conn);
                // 派发失败（线程池队列满）时已经回了 503 并标记关闭，这里补一次收口
                if (conn->close_after_flush && !conn->closed) finish_if_drained(conn);
            }
        }
    }

    // ===== 写缓冲（IO 线程） =====
    bool enqueue_bytes(Conn* conn, const char* data, std::size_t len) {
        if (conn->wbuf.readable() + len > kWriteHighWater) {
            // 单条响应超过 1MB 写缓冲上限（P2 限制仍在）：主动断开
            close_conn(conn);
            return false;
        }
        conn->wbuf.append(data, len);
        const FlushResult r = flush_wbuf(conn);
        if (r == FlushResult::kError) {
            close_conn(conn);
            return false;
        }
        if (r == FlushResult::kBlocked) return enable_epollout(conn);
        return true;
    }

    bool enqueue_error(Conn* conn, int status, bool close_after) {
        if (close_after) conn->close_after_flush = true;
        const std::string resp = make_error_bytes(status, false, close_after);
        return enqueue_bytes(conn, resp.data(), resp.size());
    }

    FlushResult flush_wbuf(Conn* conn) {
        if constexpr (kUseWriteBuf) {
            while (conn->wbuf.readable() > 0) {
                const ssize_t n = send(conn->fd, conn->wbuf.peek(), conn->wbuf.readable(), MSG_NOSIGNAL);
                if (n > 0) {
                    conn->wbuf.retrieve(static_cast<std::size_t>(n));
                    continue;
                }
                if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) return FlushResult::kBlocked;
                if (n == -1 && errno == EINTR) continue;
                return FlushResult::kError;
            }
            return FlushResult::kDone;
        } else {
            // 旧实现（只给对照实验用）：忙等到全部写完，会阻塞整个 IO 线程
            if (!send_all_busy(conn->fd, conn->wbuf.peek(), conn->wbuf.readable())) {
                return FlushResult::kError;
            }
            conn->wbuf.retrieve_all();
            return FlushResult::kDone;
        }
    }

    bool flush_and_maybe_close(Conn* conn) {
        const FlushResult r = flush_wbuf(conn);
        if (r == FlushResult::kError) {
            close_conn(conn);
            return false;
        }
        if (r == FlushResult::kBlocked) return enable_epollout(conn);
        return finish_if_drained(conn);
    }

    bool finish_if_drained(Conn* conn) {
        if (conn->wbuf.readable() != 0) return true;
        // 写空了先注销 EPOLLOUT（不管后面是否要关闭，否则常驻 EPOLLOUT 会让 epoll_wait 空转）
        if (conn->want_write) {
            if (!disable_epollout(conn)) return false;
        }
        // 还有在途业务任务 / 还没派发的请求：不能关，等它们走完再收口
        if (conn->in_flight || !conn->pending_reqs.empty()) return true;
        if (conn->close_after_flush || conn->peer_closed) {
            close_conn(conn);
            return false;
        }
        return true;
    }

    // ===== EPOLLOUT 注册点 1/2：写缓冲非空（send 返回 EAGAIN）时才 MOD 加 EPOLLOUT =====
    bool enable_epollout(Conn* conn) {
        if (conn->want_write) return true;
        conn->want_write = true;
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.data.ptr = conn;
        ev.events = kBaseEvents | EPOLLOUT;
        if (epoll_ctl(epfd_, EPOLL_CTL_MOD, conn->fd, &ev) == -1) {
            perror("epoll_ctl MOD +EPOLLOUT");
            close_conn(conn);
            return false;
        }
        return true;
    }

    // ===== EPOLLOUT 注册点 2/2：写缓冲写空后 MOD 去掉 EPOLLOUT =====
    bool disable_epollout(Conn* conn) {
        if (!conn->want_write) return true;
        conn->want_write = false;
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.data.ptr = conn;
        ev.events = kBaseEvents;
        if (epoll_ctl(epfd_, EPOLL_CTL_MOD, conn->fd, &ev) == -1) {
            perror("epoll_ctl MOD -EPOLLOUT");
            close_conn(conn);
            return false;
        }
        return true;
    }

    // ===== 旧实现：循环 send + EAGAIN 忙等（只给 MINIWEB_USE_WRITEBUF=0 用）=====
    static bool send_all_busy(int fd, const char* data, std::size_t len) {
        std::size_t sent = 0;
        while (sent < len) {
            const ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
            if (n > 0) {
                sent += static_cast<std::size_t>(n);
                continue;
            }
            if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                sched_yield();
                continue;
            }
            return false;
        }
        return true;
    }

    void print_stats() const {
        const unsigned long long sub = pool_ ? pool_->submitted() : 0ULL;
        const unsigned long long done = pool_ ? pool_->completed() : 0ULL;
        const unsigned long long rej = pool_ ? pool_->rejected() : 0ULL;
        printf("[STAT] reactor=%d parsed=%llu sent=%llu pool_submitted=%llu pool_completed=%llu rejected=%llu\n",
               index_,
               static_cast<unsigned long long>(parsed_),
               static_cast<unsigned long long>(sent_),
               sub, done, rej);
        fflush(stdout);
    }

    int epfd_ = -1;
    int event_fd_ = -1;
    std::shared_ptr<const std::string> fixed_body_;
    ThreadPool* pool_ = nullptr;
    int biz_sleep_us_ = 0;
    int index_ = 0;
    bool trace_ = false;

    // 连接表：主线程 accept 后插入；IO 线程 close 时摘除。
    // 用 shared_ptr 管理：worker 任务里持有同一对象，连接关闭不会让指针悬空。
    std::unordered_map<int, std::shared_ptr<Conn>> conns_;
    std::mutex conns_mu_;
    // 本轮事件里已关闭、等本批处理完再释放的连接（防止 stale data.ptr 解引用已释放对象）
    std::vector<std::shared_ptr<Conn>> retired_;

    // worker → IO 线程的发送任务队列（eventfd 负责唤醒）
    std::mutex out_mu_;
    std::deque<SendTask> out_tasks_;

    // 统计（只在 IO 线程读写）
    std::uint64_t parsed_ = 0;
    std::uint64_t sent_ = 0;
};
