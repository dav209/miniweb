#pragma once

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>

#include "Buffer.hpp"
#include "HttpParser.hpp"

// 前置声明：Conn 里只存 SubReactor*（worker 线程靠它把响应投递回宿主 IO 线程），
// 定义在 SubReactor.hpp 里，避免头文件互相包含。
class SubReactor;

// ===== 每条 TCP 连接的状态（T3：shared_ptr 管理生命周期）=====
// 为什么从 unique_ptr 改成 shared_ptr：
//   T3 起 worker 线程会持有一次"业务任务"（shared_ptr<Conn> + 请求），
//   如果还是 unique_ptr + 裸指针，IO 线程 close 连接后 worker 手里的 Conn* 立刻悬空（UAF）。
//   改成 shared_ptr 后：连接关闭 = IO 线程标记 closed + 摘 epoll + close(fd) + 从连接表摘除，
//   但对象（和 shared_ptr 计数）保留到最后一个 worker 任务释放为止——worker 的后续任务
//   会在 IO 线程看到 closed 后被丢弃，既不会悬空，也不会漏 fd。
//   （另一种做法是"引用计数 + 延后关闭队列"，本质相同；shared_ptr 更直接、复用标准库。）
// 线程约定（很重要）：
//   - 可变字段（wbuf/rbuf/parser/pending_reqs/in_flight/want_write/...）只允许 IO 线程碰；
//   - worker 线程只读 owner（不可变）并通过它 post 响应，不读其它字段；
//   - closed 由 IO 线程写、IO 线程在消费任务时检查（worker 不读它）。
struct Conn {
    int fd = -1;
    SubReactor* owner = nullptr;   // 宿主 reactor（worker 投递响应用，构造后不再改变）

    // 读缓冲：recv 到的数据先落这里；解析器边读边消费
    Buffer rbuf;
    // 写缓冲：已算好的响应先 append 到这里，再尽量 flush；EAGAIN 时剩下的等 EPOLLOUT
    Buffer wbuf;
    // 是否已经通过 EPOLL_CTL_MOD 打开了 EPOLLOUT（避免重复 MOD，注销时也据此判断）
    bool want_write = false;
    // P1：对端已半关闭（recv 返回 0）。已收到的请求照常处理，响应发完后再 close
    bool peer_closed = false;
    // 这个响应发完就关闭连接（Connection: close，或请求非法/过大/被背压）
    bool close_after_flush = false;
    // 连接已关闭（IO 线程写；worker 的任务被 IO 线程消费时据此丢弃）
    bool closed = false;
    // 是否已经把这条连接的一个请求交给线程池（保证同一连接串行处理，响应顺序不乱）
    bool in_flight = false;
    // 已解析、等待交给 worker 的请求队列（粘包/流水线时可能 >1，按到达顺序处理）
    std::deque<HttpRequest> pending_reqs;
    // 最后一次成功收发的时间（毫秒），T4 定时器据此剔除空闲连接
    int64_t last_active_ms = 0;

    // 每连接一个增量解析器：请求可能半包到达，解析状态必须跟着连接走
    HttpParser parser;

    Conn(int fd_, int64_t created_ms) : fd(fd_), last_active_ms(created_ms) {}
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;

    // 兜底：正常情况下 close_conn 会先 close(fd) 并把 fd 置 -1，这里只处理异常路径
    ~Conn() {
        if (fd >= 0) ::close(fd);
    }
};

// 单调时钟毫秒数：用 steady_clock 而不是 system_clock，
// 避免系统时间被改（NTP/手动改表）导致"空闲多少毫秒"算错、连接被误杀。
inline int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
