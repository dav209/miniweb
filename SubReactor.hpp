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

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "Conn.hpp"

// 编译期开关：
//   1 = T1 新实现：响应先写进写缓冲，send 返回 EAGAIN 时注册 EPOLLOUT，由事件驱动继续发；
//   0 = 旧实现：send_all 循环写，EAGAIN 时 sched_yield 忙等（只用于对照实验）。
#ifndef MINIWEB_USE_WRITEBUF
#define MINIWEB_USE_WRITEBUF 1
#endif

static constexpr bool kUseWriteBuf = (MINIWEB_USE_WRITEBUF != 0);

// 单次 recv 的目标大小：一次系统调用尽量多读，减少 ET 模式下的 syscall 次数
static constexpr std::size_t kRecvChunk = 64 * 1024;
// 读缓冲高水位：未解析的请求字节上限，防止客户端狂发数据把内存吃爆
static constexpr std::size_t kReadHighWater = 1024 * 1024;
// 写缓冲高水位：Lead 的 P2 明确 T2 先保持 1MB 不动（本轮不做大文件/大响应）。
// 已知限制：单条响应（头 + body）不能超过 1MB，超过时连接会被主动断开；
// 大响应/静态大文件要等后续任务改成"流式发送（分块 + EPOLLOUT）"再放开。
static constexpr std::size_t kWriteHighWater = 1024 * 1024;
// echo 的响应体也要塞进写缓冲：协议层请求体上限是 8MB（超过 413），
// 但 1MB 写缓冲装不下超过约 1MB 的回显响应，所以再设一道上限；
// 超过时按 413 处理（行为可预期），后续做流式发送再放开。
static constexpr std::size_t kMaxEchoBody = kWriteHighWater - 1024;

// 连接在 epoll 上的基础事件：ET 读 + 对端半关闭通知。
// EPOLLOUT 不在这里：它只在写缓冲非空时临时加上（常驻会导致 epoll_wait 空转烧 CPU）
static constexpr uint32_t kBaseEvents = EPOLLIN | EPOLLET | EPOLLRDHUP;

class SubReactor {
public:
    explicit SubReactor(std::shared_ptr<const std::string> fixed_body)
        : fixed_body_(std::move(fixed_body)) {
        epfd_ = epoll_create1(0);
        event_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (epfd_ == -1 || event_fd_ == -1) {
            perror("SubReactor: epoll_create1/eventfd");
            return;
        }
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        // data.ptr == nullptr 作为本 reactor 的"唤醒事件"标记，用来和连接事件区分
        ev.data.ptr = nullptr;
        if (epoll_ctl(epfd_, EPOLL_CTL_ADD, event_fd_, &ev) == -1) {
            perror("SubReactor: epoll_ctl ADD eventfd");
        }
    }

    ~SubReactor() {
        if (event_fd_ >= 0) close(event_fd_);
        if (epfd_ >= 0) close(epfd_);
    }

    // 由主线程 accept 后调用（跨线程），把新连接交给本 reactor
    void add_client(int client_fd) {
        auto conn = std::make_unique<Conn>(client_fd, now_ms());
        Conn* raw = conn.get();

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.data.ptr = raw;
        ev.events = kBaseEvents;

        // 先把 Conn 放进连接表，再 epoll_ctl ADD：
        // 这样本线程收到事件时一定能查到并持有这个 Conn，不会出现"事件先到、对象还没入表"的空窗
        {
            std::lock_guard<std::mutex> lk(conns_mu_);
            conns_.emplace(client_fd, std::move(conn));
        }
        if (epoll_ctl(epfd_, EPOLL_CTL_ADD, client_fd, &ev) == -1) {
            perror("epoll_ctl ADD client");
            close_conn(raw);   // 从表里删掉，Conn 析构时 close(fd)
        }
    }

    void loop() {
        struct epoll_event events[1024];
        while (true) {
            int nfds = epoll_wait(epfd_, events, 1024, -1);
            if (nfds == -1) {
                if (errno == EINTR) continue;
                perror("epoll_wait");
                break;
            }
            for (int i = 0; i < nfds; ++i) {
                const uint32_t ev = events[i].events;

                // 唤醒事件：T1 还没有跨线程任务（T3 线程池才用），读干净即可
                if (events[i].data.ptr == nullptr) {
                    drain_eventfd();
                    continue;
                }

                Conn* conn = static_cast<Conn*>(events[i].data.ptr);

                if (ev & EPOLLERR) {          // fd 级错误：直接回收，避免泄漏
                    close_conn(conn);
                    continue;
                }

                // P1 半关闭：对端发了 FIN 只打标记，不能立刻 close——
                // 否则写缓冲里还没发出去的响应会被直接丢掉。等响应发完再关。
                if (ev & (EPOLLHUP | EPOLLRDHUP)) conn->peer_closed = true;

                bool alive = true;
                if (ev & (EPOLLIN | EPOLLRDHUP)) alive = on_readable(conn);
                if (alive && (ev & (EPOLLOUT | EPOLLHUP))) alive = on_writable(conn);
                // 兜底：对端已关、且没有待发数据时回收（正常情况下 finish_if_drained 已处理）
                if (alive && conn->peer_closed && conn->wbuf.readable() == 0 && !conn->want_write) {
                    close_conn(conn);
                }
            }
        }
    }

private:
    enum class FlushResult { kDone, kBlocked, kError };

    void drain_eventfd() {
        uint64_t val;
        // 读到 EAGAIN 为止：eventfd 是计数器语义，一次 read 会把计数清零
        while (read(event_fd_, &val, sizeof(val)) > 0) {
        }
    }

    // 关闭连接：先 epoll_ctl DEL 再释放对象
    void close_conn(Conn* conn) {
        // close(fd) 本身会自动把 fd 从 epoll 摘掉，但显式 DEL 能保证：
        // 即使当前这轮 epoll_wait 里还有同一 fd 的其他事件，也不会再解引用已释放的 Conn*
        epoll_ctl(epfd_, EPOLL_CTL_DEL, conn->fd, nullptr);
        std::lock_guard<std::mutex> lk(conns_mu_);
        conns_.erase(conn->fd);   // unique_ptr 析构 → ~Conn() close(fd)
    }

    // 读路径：ET 模式下必须 recv 到 EAGAIN；recv 返回 0 表示对端半关闭（P1）
    bool on_readable(Conn* conn) {
        char tmp[kRecvChunk];     // 栈上临时缓冲：按实际字节数 append，避免每连接先占 64KB
        bool eof = false;
        while (true) {
            const ssize_t n = recv(conn->fd, tmp, sizeof(tmp), 0);
            if (n > 0) {
                conn->rbuf.append(tmp, static_cast<std::size_t>(n));
                if (conn->rbuf.readable() > kReadHighWater) {
                    // 未解析请求字节超过读缓冲上限：直接断开，防止被狂发数据的客户端打爆内存
                    close_conn(conn);
                    return false;
                }
                continue;
            }
            if (n == 0) {                 // 对端半关闭：先别关，等响应发完（P1）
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

        // 已经决定要关闭的连接：后续输入直接丢弃，不再解析
        if (conn->close_after_flush) {
            conn->rbuf.retrieve_all();
        } else if (!process_requests(conn)) {
            return false;                 // 处理过程中连接可能已被关闭
        }
        return flush_and_maybe_close(conn);
    }

    // ===== T2：增量解析 + 路由 =====
    // 返回 false 表示连接已关闭（调用方不能再碰 conn）
    bool process_requests(Conn* conn) {
        while (true) {
            std::size_t consumed = 0;
            const HttpParser::Status st = conn->parser.consume(
                conn->rbuf.peek(), conn->rbuf.readable(), consumed);
            conn->rbuf.retrieve(consumed);

            if (st == HttpParser::Status::kNeedMore) {
                return true;              // 半包：剩下的等下次数据
            }
            if (st == HttpParser::Status::kError) {
                // 请求非法/过大：回错误码并关闭连接（后面的字节流不可信，不能继续 keep-alive）
                conn->close_after_flush = true;
                conn->rbuf.retrieve_all();
                return enqueue_error(conn, conn->parser.error_status(), true);
            }
            // kComplete
            if (consumed == 0) {          // 防御：正常不会发生，避免死循环
                conn->parser.reset();
                return true;
            }
            const bool ok = handle_request(conn, conn->parser.request());
            conn->parser.reset();
            if (!ok) return false;        // 连接已被关闭
            if (conn->close_after_flush) {
                conn->rbuf.retrieve_all();   // 粘包里后面的请求不再处理
                return true;
            }
        }
    }

    // 路由（T2 Step B）：GET / 返回固定 200 响应；POST /echo 回显请求体；其他路径 404。
    // 返回 false 表示连接已关闭
    bool handle_request(Conn* conn, const HttpRequest& req) {
        const bool will_close = !req.keep_alive;
        if (will_close) conn->close_after_flush = true;

        if (req.method == "GET") {
            if (req.path == "/") {
                return enqueue_response(conn, 200, "text/plain",
                                        fixed_body_->data(), fixed_body_->size(), will_close);
            }
            return enqueue_error(conn, 404, will_close);
        }
        // POST /echo：把 Content-Length 指定长度的 body 原样回显
        if (req.path == "/echo") {
            if (req.body.size() > kMaxEchoBody) {
                // body 没超过协议上限（8MB），但回显响应塞不进 1MB 写缓冲：按 413 处理
                return enqueue_error(conn, 413, true);
            }
            return enqueue_response(conn, 200, "text/plain",
                                    req.body.data(), req.body.size(), will_close);
        }
        return enqueue_error(conn, 404, will_close);
    }

    // 把一段完整响应字节追加进写缓冲，并尽量立刻发出去
    bool enqueue_bytes(Conn* conn, const char* data, std::size_t len) {
        if (conn->wbuf.readable() + len > kWriteHighWater) {
            // P2 限制仍在：单条响应超过 1MB 写缓冲上限直接断开（大文件后续任务再处理）
            close_conn(conn);
            return false;
        }
        conn->wbuf.append(data, len);
        const FlushResult r = flush_wbuf(conn);
        if (r == FlushResult::kError) {
            close_conn(conn);
            return false;
        }
        if (r == FlushResult::kBlocked) {
            return enable_epollout(conn);
        }
        return true;
    }

    // 组装并发送一个响应：状态行 + Content-Type + Content-Length + Connection + body。
    // Connection 头必须和"发完是否关闭"一致，否则 keep-alive/close 语义会对不上。
    bool enqueue_response(Conn* conn, int status, const char* content_type,
                          const char* body, std::size_t body_len, bool close_after) {
        if (close_after) conn->close_after_flush = true;
        std::string resp;
        resp.reserve(128 + body_len);
        resp += "HTTP/1.1 ";
        resp += std::to_string(status);
        resp += ' ';
        resp += status_reason(status);
        resp += "\r\nContent-Type: ";
        resp += content_type;
        resp += "\r\nContent-Length: ";
        resp += std::to_string(body_len);
        resp += "\r\nConnection: ";
        resp += close_after ? "close" : "keep-alive";
        resp += "\r\n\r\n";
        if (body_len > 0) resp.append(body, body_len);
        return enqueue_bytes(conn, resp.data(), resp.size());
    }

    // 错误响应 = 状态码 + 一行文本 body（客户端能正常按 Content-Length 解析）
    bool enqueue_error(Conn* conn, int status, bool close_after) {
        const char* reason = status_reason(status);
        std::string body = reason;
        body += '\n';
        return enqueue_response(conn, status, "text/plain", body.data(), body.size(), close_after);
    }

    static const char* status_reason(int status) {
        switch (status) {
            case 200: return "OK";
            case 400: return "Bad Request";
            case 404: return "Not Found";
            case 411: return "Length Required";
            case 413: return "Payload Too Large";
            case 500: return "Internal Server Error";
            case 501: return "Not Implemented";
            case 505: return "HTTP Version Not Supported";
            default: return "Error";
        }
    }

    // 尽量把写缓冲里的数据发出去：发到 EAGAIN 就返回 kBlocked，不忙等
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
                return FlushResult::kError;   // 对端已断或 fd 出错
            }
            return FlushResult::kDone;
        } else {
            // ===== 旧实现（只给对照实验用）：忙等到全部写完，会阻塞整个 IO 线程 =====
            if (!send_all_busy(conn->fd, conn->wbuf.peek(), conn->wbuf.readable())) {
                return FlushResult::kError;
            }
            conn->wbuf.retrieve_all();
            return FlushResult::kDone;
        }
    }

    // 发送 + 视情况关闭连接（写空后决定 keep-alive / 关闭）
    bool flush_and_maybe_close(Conn* conn) {
        const FlushResult r = flush_wbuf(conn);
        if (r == FlushResult::kError) {
            close_conn(conn);
            return false;
        }
        if (r == FlushResult::kBlocked) {
            return enable_epollout(conn);
        }
        return finish_if_drained(conn);
    }

    // 写缓冲已空：该关就关，该继续 keep-alive 就保留；必要时注销 EPOLLOUT
    bool finish_if_drained(Conn* conn) {
        if (conn->wbuf.readable() != 0) return true;   // 理论上 kDone 时不会发生
        if (conn->close_after_flush || conn->peer_closed) {
            close_conn(conn);                          // P1：响应发完才关
            return false;
        }
        if (conn->want_write) return disable_epollout(conn);
        return true;
    }

    // ===== EPOLLOUT 注册点 1/2：写缓冲非空（send 返回 EAGAIN）时才 MOD 加 EPOLLOUT =====
    bool enable_epollout(Conn* conn) {
        if (conn->want_write) return true;   // 已注册，不重复 MOD（避免无意义 syscall）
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
        if (!conn->want_write) return true;  // 没注册过就不发无意义的 MOD
        conn->want_write = false;
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.data.ptr = conn;
        ev.events = kBaseEvents;             // 只留基础事件：常驻 EPOLLOUT 会导致 busy loop
        if (epoll_ctl(epfd_, EPOLL_CTL_MOD, conn->fd, &ev) == -1) {
            perror("epoll_ctl MOD -EPOLLOUT");
            close_conn(conn);
            return false;
        }
        return true;
    }

    // EPOLLOUT 事件到达：继续 flush；写空则注销 EPOLLOUT 或按需关闭
    bool on_writable(Conn* conn) {
        const FlushResult r = flush_wbuf(conn);
        if (r == FlushResult::kError) {
            close_conn(conn);
            return false;
        }
        if (r == FlushResult::kBlocked) return true;   // ET 会在发送缓冲腾出空间时再给边沿
        return finish_if_drained(conn);
    }

    // ===== 旧实现：循环 send，EAGAIN 时 sched_yield 忙等（只给 MINIWEB_USE_WRITEBUF=0 用）=====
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

    int epfd_ = -1;
    int event_fd_ = -1;
    std::shared_ptr<const std::string> fixed_body_;

    // 连接表：主线程 accept 后插入，本线程在 close 时删除，所以用 mutex 保护；
    // epoll_ctl 本身线程安全，不需要锁。T3 会把跨线程投递改成 eventfd 队列。
    std::unordered_map<int, std::unique_ptr<Conn>> conns_;
    std::mutex conns_mu_;
};
