#pragma once
#include "metrics.h"
#include "network.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

class HttpLog {
public:
    explicit HttpLog(Counter& dropped);
    ~HttpLog();
    void append(std::string line) noexcept;
private:
    void run();
    Counter& dropped_;
    Socket output_;
    int original_flags_ = -1;
    std::mutex mutex_; // Owns the bounded log queue; request workers only try-lock and never wait.
    std::condition_variable ready_;
    std::deque<std::string> lines_;
    // Cancellation must remain visible while the logger polls a backpressured output descriptor.
    std::atomic<bool> stopping_{false};
    std::thread worker_;
};
