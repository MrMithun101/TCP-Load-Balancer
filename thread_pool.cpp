#include "thread_pool.h"
ThreadPool::ThreadPool(size_t threads, size_t capacity) : capacity_(capacity) {
    try {
    for (size_t i = 0; i < threads; ++i) {
        workers_.emplace_back([this] {
            while (true) {
                std::function<void()> task;
                {
                    // Wait and dequeue atomically with respect to enqueue and shutdown.
                    std::unique_lock<std::mutex> lock(mutex_);
                    ready_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
                    if (stopping_ && tasks_.empty()) return;
                    task = std::move(tasks_.front()); tasks_.pop();
                }
                task();
            }
        });
    }
    } catch (...) {
        // Publish constructor failure to already-started workers before joining them.
        { std::lock_guard<std::mutex> lock(mutex_); stopping_ = true; }
        ready_.notify_all();
        for (auto& worker : workers_) worker.join();
        throw;
    }
}
bool ThreadPool::enqueue(std::function<void()> task) {
    {
        // Admission and queue insertion must see one consistent queue/stop state.
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || tasks_.size() >= capacity_) return false;
        tasks_.push(std::move(task));
    }
    ready_.notify_one();
    return true;
}
ThreadPool::~ThreadPool() {
    // Wake every waiting worker and drain queued tasks before destroying shared state.
    { std::lock_guard<std::mutex> lock(mutex_); stopping_ = true; }
    ready_.notify_all();
    for (auto& worker : workers_) worker.join();
}
