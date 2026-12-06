#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>
class ThreadPool {
public:
    ThreadPool(size_t threads, size_t capacity);
    ~ThreadPool();
    bool enqueue(std::function<void()> task);
private:
    std::mutex mutex_; // Protects queue ownership and the stop predicate shared by workers/producers.
    std::condition_variable ready_;
    std::queue<std::function<void()>> tasks_;
    std::vector<std::thread> workers_;
    size_t capacity_;
    bool stopping_ = false;
};
