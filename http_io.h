#pragma once
#include "network.h"
#include "metrics.h"
#include "tls.h"
#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string_view>

using HttpClock = std::chrono::steady_clock;
using HttpDeadline = HttpClock::time_point;
enum class IoStatus { Eof, Timeout, Error, Stopped };
struct IoError : std::runtime_error {
    explicit IoError(IoStatus value) : std::runtime_error("HTTP socket I/O failed"), status(value) {}
    IoStatus status;
};

// All data I/O is nonblocking. Only readiness waits sleep; every wait observes an absolute deadline.
class HttpIO {
public:
    HttpIO(int fd, const std::atomic<bool>& stopping, TlsStream* tls = nullptr);
    void handshake(HttpDeadline deadline);
    void close_tls(HttpDeadline deadline);
    size_t read(char* bytes, size_t size, HttpDeadline deadline);
    void write(std::string_view bytes, HttpDeadline deadline, Counter& traffic);
private:
    void wait(short interest, HttpDeadline deadline);
    int fd_;
    TlsStream* tls_; // Borrowed from the exclusively dispatched session; it outlives this I/O adapter.
    const std::atomic<bool>& stopping_; // Cancellation is shared; joining workers protects socket/state lifetime.
#ifdef __linux__
    Socket epoll_;
    short interest_ = 0;
#endif
};
