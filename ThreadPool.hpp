#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <utility>
#include <vector>

// ===== 固定大小线程池（T3 正式启用）=====
// 为什么需要：IO 线程只做"收/发 + 解析"，业务（路由、拼响应、可能耗时/阻塞的处理）丢给 worker；
// 否则一个 1ms 的业务就能把整个 reactor 卡住——T3 的压测对比（线程池版 vs 内联版）就是造这个场景。
//
// 队列为什么有上限：生产端（IO 线程）比消费端（worker）快时，无界队列会一直涨到 OOM。
// 满了 try_enqueue 返回 false，由调用方做背压（T3 里回 503 并关闭该连接）。
// 计数器（submitted/completed/rejected）用来证明"任务零丢失、队列没打满"。
class ThreadPool {
public:
    explicit ThreadPool(std::size_t thread_count, std::size_t max_queue = 4096)
        : max_queue_(max_queue) {
        if (thread_count == 0) thread_count = 1;
        workers_.reserve(thread_count);
        for (std::size_t i = 0; i < thread_count; ++i) {
            workers_.emplace_back([this]() { worker_loop(); });
        }
    }

    ~ThreadPool() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // 返回 false = 队列已满（任务没有被接收，调用方负责背压）
    bool try_enqueue(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_ || tasks_.size() >= max_queue_) {
                rejected_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            tasks_.push(std::move(task));
            submitted_.fetch_add(1, std::memory_order_relaxed);
        }
        cv_.notify_one();
        return true;
    }

    std::size_t worker_count() const { return workers_.size(); }
    std::size_t max_queue() const { return max_queue_; }
    unsigned long long submitted() const { return submitted_.load(std::memory_order_relaxed); }
    unsigned long long completed() const { return completed_.load(std::memory_order_relaxed); }
    unsigned long long rejected() const { return rejected_.load(std::memory_order_relaxed); }

private:
    void worker_loop() {
        while (true) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this]() { return stop_ || !tasks_.empty(); });
                if (stop_ && tasks_.empty()) return;
                task = std::move(tasks_.front());
                tasks_.pop();
            }
            task();
            completed_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    std::vector<std::thread> workers_;
    std::queue<std::function<void()>> tasks_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::size_t max_queue_;
    bool stop_ = false;
    std::atomic<unsigned long long> submitted_{0};
    std::atomic<unsigned long long> completed_{0};
    std::atomic<unsigned long long> rejected_{0};
};
