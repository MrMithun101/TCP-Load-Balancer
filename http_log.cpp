#include "http_log.h"
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

HttpLog::HttpLog(Counter& dropped) : dropped_(dropped), output_(dup(STDOUT_FILENO)) {
    if (!output_) throw std::runtime_error("cannot duplicate HTTP log output");
    original_flags_ = fcntl(output_.get(), F_GETFL, 0);
    if (original_flags_ < 0) throw std::runtime_error("cannot read HTTP log output flags");
    try {
        // dup shares file-status flags with stdout. Nonblocking mode bounds pipe/terminal backpressure.
        nonblocking(output_.get());
        worker_ = std::thread([this] { try { run(); } catch (...) { dropped_.add(); } });
    } catch (...) { fcntl(output_.get(), F_SETFL, original_flags_); throw; }
}
HttpLog::~HttpLog() {
    stopping_.store(true, std::memory_order_relaxed);
    ready_.notify_one();
    worker_.join();
    fcntl(output_.get(), F_SETFL, original_flags_);
}
void HttpLog::append(std::string line) noexcept {
    try {
        // Dropping telemetry on contention/capacity protects request latency and bounds memory.
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock || lines_.size() >= 128) { dropped_.add(); return; }
        lines_.push_back(std::move(line));
        ready_.notify_one();
    } catch (...) { dropped_.add(); }
}
void HttpLog::run() {
    while (true) {
        std::string line;
        {
            // Only the logger waits; queue ownership is released before any output operation.
            std::unique_lock<std::mutex> lock(mutex_);
            ready_.wait_for(lock, std::chrono::milliseconds(50), [this] {
                return stopping_.load(std::memory_order_relaxed) || !lines_.empty();
            });
            if (stopping_.load(std::memory_order_relaxed)) { dropped_.add(lines_.size()); return; }
            if (lines_.empty()) continue;
            line = std::move(lines_.front()); lines_.pop_front();
        }
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        size_t offset = 0;
        while (offset < line.size() && !stopping_.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline) {
            pollfd ready{output_.get(), POLLOUT, 0};
            if (poll(&ready, 1, 50) <= 0) continue;
            ssize_t count = write(output_.get(), line.data()+offset, line.size()-offset);
            if (count > 0) offset += static_cast<size_t>(count);
            else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) break;
        }
        if (offset < line.size()) dropped_.add();
    }
}
