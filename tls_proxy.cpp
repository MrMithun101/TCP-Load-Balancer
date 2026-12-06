#include "proxy.h"
#include "metrics.h"
#include "readiness.h"
#include "tls.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <sys/socket.h>

namespace {
using Clock = std::chrono::steady_clock;
struct Buffer {
    std::array<char, 65536> data{};
    size_t begin = 0, end = 0;
    size_t size() const { return end-begin; }
    size_t capacity() const { return data.size()-size(); }
    void compact() {
        if (begin) { std::memmove(data.data(), data.data()+begin, size()); end -= begin; begin = 0; }
    }
};
bool would_block() { return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK; }
bool readable(short ready, short wanted) { return (ready & (wanted | POLLHUP)) != 0; }
}

ForwardResult Proxy::forward_tls(int client, int backend, int idle_timeout_ms,
                                const std::atomic<bool>& stopping, TrafficCounters& traffic,
                                TlsStream& tls, int shutdown_timeout_ms) {
    ForwardResult result;
    SessionReadiness readiness(client, backend);
    Buffer upstream, downstream;
    bool client_eof = false, backend_eof = false, backend_closed = false, client_closed = false;
    bool closing = false;
    short close_interest = POLLOUT;
    auto last_activity = Clock::now(), close_deadline = Clock::time_point::max();
    while (!stopping.load(std::memory_order_relaxed)) {
        if (client_eof && !upstream.size() && !backend_closed) {
            shutdown(backend, SHUT_WR); backend_closed = true;
        }
        if (backend_eof && !downstream.size() && !client_closed && tls.read_interest() != POLLOUT) {
            if (!closing) { closing = true; close_deadline = Clock::now() + std::chrono::milliseconds(shutdown_timeout_ms); }
            if (Clock::now() >= close_deadline) { result.timed_out = true; return result; }
            auto value = tls.close_write();
            if (value.status == TlsStatus::Done) { client_closed = true; closing = false; }
            else if (value.status == TlsStatus::Want) close_interest = value.interest;
            else { result.error = true; return result; }
        }
        if (client_eof && backend_eof && !upstream.size() && !downstream.size() && client_closed) return result;
        auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-last_activity).count();
        if (idle >= idle_timeout_ms) { result.timed_out = true; return result; }
        short wanted[2]{0, 0}, ready[2]{};
        // Retry SSL writes with their original bytes before reading more TLS records. A read wanting
        // write readiness also completes before a new application write. Ordinary WANT_READ permits replies.
        bool can_read = !client_eof && upstream.capacity() && !tls.writing() && !closing;
        bool can_write = downstream.size() && tls.read_interest() != POLLOUT && !closing;
        if (can_read) wanted[0] |= tls.read_interest();
        if (can_write) wanted[0] |= tls.write_interest();
        if (closing) wanted[0] |= close_interest;
        if (!backend_eof && downstream.capacity()) wanted[1] |= POLLIN;
        if (upstream.size()) wanted[1] |= POLLOUT;
        // SSL may already hold plaintext from a previously consumed record; kernel readiness alone misses it.
        bool buffered = can_read && tls.pending();
        int timeout = buffered ? 0 : static_cast<int>(std::min<int64_t>(50, idle_timeout_ms-idle));
        int count = readiness.wait(wanted, ready, timeout);
        if (count < 0) { if (errno == EINTR) continue; result.error = true; return result; }
        if (buffered) ready[0] |= tls.read_interest();
        if ((ready[0] | ready[1]) & (POLLERR | POLLNVAL)) {
            result.error = true;
            result.backend_failure = !(ready[0] & (POLLERR | POLLNVAL)) && (ready[1] & (POLLERR | POLLNVAL));
            return result;
        }
        if (can_read && readable(ready[0], tls.read_interest())) {
            upstream.compact();
            auto value = tls.read(upstream.data.data()+upstream.end, upstream.data.size()-upstream.end);
            if (value.status == TlsStatus::Done) { upstream.end += value.size; last_activity = Clock::now(); }
            else if (value.status == TlsStatus::Eof) client_eof = true;
            else if (value.status != TlsStatus::Want) { result.error = true; return result; }
        }
        if (can_write && tls.read_interest() != POLLOUT && readable(ready[0], tls.write_interest())) {
            auto value = tls.write(downstream.data.data()+downstream.begin, downstream.size());
            if (value.status == TlsStatus::Done) {
                downstream.begin += value.size; result.downstream_bytes += value.size;
                traffic.downstream.add(value.size); last_activity = Clock::now();
            } else if (value.status != TlsStatus::Want) { result.error = true; return result; }
        }
        if (!backend_eof && downstream.capacity() && (ready[1] & (POLLIN | POLLHUP))) {
            downstream.compact();
            ssize_t n = recv(backend, downstream.data.data()+downstream.end, downstream.data.size()-downstream.end, 0);
            if (n > 0) { downstream.end += static_cast<size_t>(n); last_activity = Clock::now(); }
            else if (!n) backend_eof = true;
            else if (!would_block()) { result.error = true; result.backend_failure = true; return result; }
        }
        if (upstream.size() && (ready[1] & POLLOUT)) {
            ssize_t n = send(backend, upstream.data.data()+upstream.begin, upstream.size(), 0);
            if (n > 0) {
                upstream.begin += static_cast<size_t>(n); result.upstream_bytes += static_cast<size_t>(n);
                traffic.upstream.add(static_cast<uint64_t>(n)); last_activity = Clock::now();
            } else if (!n || !would_block()) { result.error = true; result.backend_failure = true; return result; }
        }
    }
    return result;
}
