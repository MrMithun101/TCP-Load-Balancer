#include "http_io.h"
#include <algorithm>
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#ifdef __linux__
#include <sys/epoll.h>
#endif

HttpIO::HttpIO(int fd, const std::atomic<bool>& stopping, TlsStream* tls) : fd_(fd), tls_(tls), stopping_(stopping) {
#ifdef __linux__
    epoll_ = Socket(epoll_create1(EPOLL_CLOEXEC));
    if (!epoll_) throw IoError(IoStatus::Error);
#endif
}
void HttpIO::handshake(HttpDeadline deadline) {
    while (true) {
        if (stopping_.load(std::memory_order_relaxed)) throw IoError(IoStatus::Stopped);
        if (HttpClock::now() >= deadline) throw IoError(IoStatus::Timeout);
        auto value = tls_->handshake();
        if (value.status == TlsStatus::Done) return;
        if (value.status != TlsStatus::Want) throw IoError(IoStatus::Error);
        wait(value.interest, deadline);
    }
}
void HttpIO::close_tls(HttpDeadline deadline) {
    if (!tls_ || tls_->failed()) return;
    while (true) {
        if (stopping_.load(std::memory_order_relaxed)) throw IoError(IoStatus::Stopped);
        if (HttpClock::now() >= deadline) throw IoError(IoStatus::Timeout);
        auto value = tls_->close_write();
        if (value.status == TlsStatus::Done) return;
        if (value.status != TlsStatus::Want) throw IoError(IoStatus::Error);
        wait(value.interest, deadline);
    }
}
void HttpIO::wait(short interest, HttpDeadline deadline) {
    if (stopping_.load(std::memory_order_relaxed)) throw IoError(IoStatus::Stopped);
    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline-HttpClock::now()).count();
    if (remaining <= 0) throw IoError(IoStatus::Timeout);
    int timeout = static_cast<int>(std::min<int64_t>(remaining, 50));
#ifdef __linux__
    if (interest != interest_) {
        epoll_event event{};
        event.events = interest == POLLIN ? EPOLLIN : EPOLLOUT;
        if (epoll_ctl(epoll_.get(), interest_ ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, fd_, &event) < 0)
            throw IoError(IoStatus::Error);
        interest_ = interest;
    }
    epoll_event event{};
    int count = epoll_wait(epoll_.get(), &event, 1, timeout);
#else
    pollfd event{fd_, interest, 0};
    int count = poll(&event, 1, timeout);
#endif
    if (count < 0 && errno != EINTR) throw IoError(IoStatus::Error);
}
size_t HttpIO::read(char* bytes, size_t size, HttpDeadline deadline) {
    while (true) {
        if (stopping_.load(std::memory_order_relaxed)) throw IoError(IoStatus::Stopped);
        if (HttpClock::now() >= deadline) throw IoError(IoStatus::Timeout);
        if (tls_) {
            auto value = tls_->read(bytes, size);
            if (value.status == TlsStatus::Done) return value.size;
            if (value.status == TlsStatus::Eof) throw IoError(IoStatus::Eof);
            if (value.status != TlsStatus::Want) throw IoError(IoStatus::Error);
            wait(value.interest, deadline);
            continue;
        }
        ssize_t n = recv(fd_, bytes, size, 0);
        if (n > 0) return static_cast<size_t>(n);
        if (!n) throw IoError(IoStatus::Eof);
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) throw IoError(IoStatus::Error);
        wait(POLLIN, deadline);
    }
}
void HttpIO::write(std::string_view bytes, HttpDeadline deadline, Counter& traffic) {
    while (!bytes.empty()) {
        if (stopping_.load(std::memory_order_relaxed)) throw IoError(IoStatus::Stopped);
        if (HttpClock::now() >= deadline) throw IoError(IoStatus::Timeout);
        if (tls_) {
            auto value = tls_->write(bytes.data(), bytes.size());
            if (value.status == TlsStatus::Done) { bytes.remove_prefix(value.size); traffic.add(value.size); continue; }
            if (value.status != TlsStatus::Want) throw IoError(IoStatus::Error);
            wait(value.interest, deadline);
            continue;
        }
        ssize_t n = send(fd_, bytes.data(), bytes.size(), 0);
        if (n > 0) { bytes.remove_prefix(static_cast<size_t>(n)); traffic.add(static_cast<uint64_t>(n)); continue; }
        if (!n || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) throw IoError(IoStatus::Error);
        wait(POLLOUT, deadline);
    }
}
