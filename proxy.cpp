#include "proxy.h"
#include "network.h"
#include "metrics.h"
#include "readiness.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <poll.h>
#include <sys/socket.h>
#ifdef __linux__
#include <sys/epoll.h>
#endif
namespace {
using Clock = std::chrono::steady_clock;
struct Buffer {
    std::array<char, 65536> data{};
    size_t begin = 0, end = 0;
    size_t size() const { return end - begin; }
    void compact() {
        if (begin) { memmove(data.data(), data.data() + begin, size()); end -= begin; begin = 0; }
    }
};
bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
}
ForwardResult Proxy::forward(int client, int backend, int idle_timeout_ms,
                             const std::atomic<bool>& stopping, TrafficCounters& traffic, TlsStream* tls, int shutdown_timeout_ms) {
    if (tls) return forward_tls(client, backend, idle_timeout_ms, stopping, traffic, *tls, shutdown_timeout_ms);
    ForwardResult result;
    SessionReadiness readiness(client, backend);
    int fds[2]{client, backend};
    Buffer pending[2];
    bool eof[2]{false, false}, write_closed[2]{false, false};
    auto last_activity = Clock::now();
    while (!stopping.load(std::memory_order_relaxed)) {
        // Flush all buffered bytes before propagating the corresponding FIN.
        for (int i = 0; i < 2; ++i) {
            if (eof[i] && !pending[i].size() && !write_closed[1-i]) {
                shutdown(fds[1-i], SHUT_WR); write_closed[1-i] = true;
            }
        }
        if (eof[0] && eof[1] && !pending[0].size() && !pending[1].size()) return result;
        auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - last_activity).count();
        if (idle >= idle_timeout_ms) { result.timed_out = true; return result; }
        short wanted[2]{0, 0}, ready[2]{};
        for (int i = 0; i < 2; ++i) {
            if (!eof[i] && pending[i].size() < pending[i].data.size()) wanted[i] |= POLLIN;
            if (pending[1-i].size()) wanted[i] |= POLLOUT;
        }
        int count = readiness.wait(wanted, ready, static_cast<int>(std::min<int64_t>(100, idle_timeout_ms-idle)));
        if (count < 0) { if (errno == EINTR) continue; result.error = true; return result; }
        for (int i = 0; i < 2; ++i) {
            if (ready[i] & (POLLERR | POLLNVAL)) { result.error = true; result.backend_failure = i == 1; return result; }
            auto& incoming = pending[i];
            if (!eof[i] && (wanted[i] & POLLIN) && (ready[i] & (POLLIN | POLLHUP))) {
                incoming.compact();
                ssize_t n = recv(fds[i], incoming.data.data() + incoming.end, incoming.data.size() - incoming.end, 0);
                if (n > 0) { incoming.end += static_cast<size_t>(n); last_activity = Clock::now(); }
                else if (n == 0) eof[i] = true;
                else if (!would_block()) { result.error = true; result.backend_failure = i == 1; return result; }
            }
            auto& outgoing = pending[1-i];
            if (outgoing.size() && (ready[i] & POLLOUT)) {
                ssize_t n = send(fds[i], outgoing.data.data() + outgoing.begin, outgoing.size(), 0);
                if (n > 0) {
                    outgoing.begin += static_cast<size_t>(n);
                    (i == 1 ? result.upstream_bytes : result.downstream_bytes) += static_cast<uint64_t>(n);
                    (i == 1 ? traffic.upstream : traffic.downstream).add(static_cast<uint64_t>(n));
                    last_activity = Clock::now();
                } else if (n == 0 || !would_block()) { result.error = true; result.backend_failure = i == 1; return result; }
            }
        }
    }
    return result;
}
