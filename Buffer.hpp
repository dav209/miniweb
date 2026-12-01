#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <vector>

// ===== 每连接可扩容读写缓冲 =====
// 为什么需要它（对比 T0 的栈上 char buf[4096]）：
//   1) 栈上缓冲在函数返回后就丢了，没法支撑 HTTP 解析器"吃多少算多少、不够留到下次"（T2 要用）；
//   2) 写方向必须记住"还有多少没发出去"：send 返回 EAGAIN 时剩余数据不能丢；
//   3) 读指针复位：读走的数据不必立刻搬移，只把 read_index_ 前移；
//      真的没空间时才把未读数据搬到头部（compact），把 O(n) 搬移摊销到多次操作上。
// 扩容策略：容量不够时 ×2（至少满足本次需求），单次 append 摊销 O(1)。
// 上限不在这里管：读/写各有一个连接级高水位，由 SubReactor 决定——
// "多大算异常"是业务策略，不是缓冲区的事。
class Buffer {
public:
    explicit Buffer(std::size_t initial_size = 4096) : data_(initial_size) {}

    // 未读字节数
    std::size_t readable() const { return write_index_ - read_index_; }

    // 未读数据起点，供 send() 直接读取（写缓冲 flush 用）
    const char* peek() const { return data_.data() + read_index_; }

    // 消费 n 字节（send 部分成功后调用）。读空后指针归零，避免缓冲区无限右移
    void retrieve(std::size_t n) {
        read_index_ += n;
        if (read_index_ == write_index_) read_index_ = write_index_ = 0;
    }

    // 没有解析器消费时整体复位（T1 用；T2 由 HttpParser 消费后调用 retrieve）
    void retrieve_all() { read_index_ = write_index_ = 0; }

    // 追加一块数据。写缓冲 append 响应、读缓冲 append recv 到的数据都走这里
    void append(const char* p, std::size_t n) {
        ensure_writable(n);
        std::memcpy(data_.data() + write_index_, p, n);
        write_index_ += n;
    }

private:
    std::size_t writable() const { return data_.size() - write_index_; }

    // 保证后面至少还能连续写 len 字节：先压缩（读指针复位复用已读空间），再扩容
    void ensure_writable(std::size_t len) {
        if (writable() >= len) return;

        // 1) 读指针复位：把未读数据搬到头部，已读空间立刻可复用
        if (read_index_ != 0) {
            const std::size_t n = readable();
            if (n != 0) std::memmove(data_.data(), data_.data() + read_index_, n);
            read_index_ = 0;
            write_index_ = n;
        }
        if (writable() >= len) return;

        // 2) 还不够才真正扩容：×2 或直接满足需求，取大者
        const std::size_t need = write_index_ + len;
        const std::size_t new_size = std::max(data_.size() * 2, need);
        data_.resize(new_size);
    }

    std::vector<char> data_;
    std::size_t read_index_ = 0;
    std::size_t write_index_ = 0;
};
