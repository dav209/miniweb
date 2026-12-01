#pragma once

#include <unistd.h>

#include <chrono>
#include <cstdint>

#include "Buffer.hpp"
#include "HttpParser.hpp"

// ===== 每条 TCP 连接的状态 =====
// T0 时代"连接"只存在于 fd 和函数栈上的 buf 里，回答不了这些问题：
//   - 这条连接还有多少数据没发出去？        → wbuf
//   - 它现在有没有在监听 EPOLLOUT？          → want_write（避免重复 MOD）
//   - 它多久没动静了？（T4 定时器要用）      → last_active_ms
//   - 请求是不是只到了一半？                 → parser（增量状态机）
//   - 对端关了写端、但我的响应还没发完？      → peer_closed（P1：发完再关）
//   - 这个响应发完要不要关连接？              → close_after_flush
// 把 Conn* 挂到 epoll_event.data.ptr 上，事件到达时直接拿到对象，不必再按 fd 查表。
struct Conn {
    int fd = -1;

    // 读缓冲：recv 到的数据先落这里；解析器边读边消费（半包剩下的部分留在 parser 内部状态里）
    Buffer rbuf;
    // 写缓冲：响应先 append 到这里，再尽量 flush；EAGAIN 时剩下的留在这里等 EPOLLOUT
    Buffer wbuf;
    // 是否已经通过 EPOLL_CTL_MOD 打开了 EPOLLOUT（避免重复 MOD，注销时也据此判断）
    bool want_write = false;
    // P1：对端已半关闭（recv 返回 0）。已收到的请求照常处理，响应发完后再 close
    bool peer_closed = false;
    // 这个响应发完就关闭连接（Connection: close，或请求非法/过大）
    bool close_after_flush = false;
    // 最后一次成功收发的时间（毫秒），T4 定时器据此剔除空闲连接
    int64_t last_active_ms = 0;

    // 每连接一个增量解析器：T2 起请求可能半包到达，解析状态必须跟着连接走
    HttpParser parser;

    Conn(int fd_, int64_t created_ms) : fd(fd_), last_active_ms(created_ms) {}
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;

    // RAII：从连接表里 erase 就关闭 fd，避免"忘了 close"导致的 fd 泄漏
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
