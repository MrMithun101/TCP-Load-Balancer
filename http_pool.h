#pragma once
#include "metrics.h"
#include "network.h"
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

class HttpPool {
public:
    HttpPool(size_t backends, size_t capacity, int idle_ms, Metrics& metrics);
    Socket acquire(size_t backend);
    void release(size_t backend, Socket socket) noexcept;
private:
    struct Idle { Socket socket; std::chrono::steady_clock::time_point since; };
    struct Backend {
        std::mutex mutex; // Transfers exclusive ownership of idle sockets between worker threads.
        std::deque<Idle> idle;
    };
    static bool clean(int fd);
    std::vector<std::unique_ptr<Backend>> backends_;
    size_t capacity_;
    int idle_ms_;
    Metrics& metrics_;
};
