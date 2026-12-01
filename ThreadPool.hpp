#include<iostream>
#include <vector>
#include <queue>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <functional>

class ThreadPool{
    private:
    std::vector<std::thread> workers;
    std::queue<std::function<void()>> tasks;
    std::mutex queue_mutex;
    std::condition_variable condition;
    bool stop;
    void worker(){
        while(true){
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(queue_mutex);
                condition.wait(lock,[this]{return this->stop||!this->tasks.empty();});
                if(stop&&tasks.empty())
                    return ;
                task=tasks.front();
                tasks.pop();
            }
            task();
        }
    }
    public:
    ThreadPool(size_t thread_count):stop(false){
        for(size_t i=0;i<thread_count;i++){
            workers.emplace_back([this] {this->worker();});

        }
    }
    ~ThreadPool(){
        {
            std::unique_lock<std::mutex> lock(queue_mutex);
            stop=true;
        }
        condition.notify_all();
        for(std::thread &worker:workers){
            if(worker.joinable())
                worker.join();
        }
    }
    void enqueue(std::function<void()> task){
        {
            std::unique_lock<std::mutex> lock(queue_mutex);
            tasks.push(task);
        }
        condition.notify_one();
    }
};