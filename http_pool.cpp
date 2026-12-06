#include "http_pool.h"
#include <cerrno>
#include <sys/socket.h>

HttpPool::HttpPool(size_t backends, size_t capacity, int idle_ms, Metrics& metrics)
    : capacity_(capacity), idle_ms_(idle_ms), metrics_(metrics) {
    for (size_t i = 0; i < backends; ++i) backends_.push_back(std::make_unique<Backend>());
}
bool HttpPool::clean(int fd) {
    char byte;
    ssize_t n = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}
void HttpPool::invalidate(size_t index, uint64_t generation) noexcept {
    try {
        std::deque<Idle> discarded;
        auto& backend = *backends_[index];
        {
            // Advance generations and detach idle ownership; descriptor destruction happens after unlocking.
            std::lock_guard<std::mutex> lock(backend.mutex);
            if (generation <= backend.generation) return;
            backend.generation = generation;
            discarded.swap(backend.idle);
            metrics_.http_backend(index).idle.subtract(discarded.size());
        }
    } catch (...) { /* A lease with a different generation still cannot acquire or return old sockets. */ }
}
Socket HttpPool::acquire(size_t index, uint64_t generation) {
    invalidate(index, generation);
    auto& backend = *backends_[index];
    while (true) {
        Idle entry;
        {
            // Pop under the ownership lock; expiry and nonblocking socket checks happen after unlocking.
            std::lock_guard<std::mutex> lock(backend.mutex);
            if (generation != backend.generation) return Socket{};
            if (backend.idle.empty()) return Socket{};
            entry = std::move(backend.idle.front()); backend.idle.pop_front();
            metrics_.http_backend(index).idle.subtract();
        }
        if (std::chrono::steady_clock::now()-entry.since < std::chrono::milliseconds(idle_ms_) && clean(entry.socket.get())) {
            metrics_.http_backend(index).reuses.add();
            return std::move(entry.socket);
        }
    }
}
void HttpPool::release(size_t index, uint64_t generation, Socket socket) noexcept {
    if (!capacity_ || !socket || !clean(socket.get())) return;
    try {
        auto& backend = *backends_[index];
        // Bound idle descriptors while returning exclusive ownership; no network I/O occurs under the lock.
        std::lock_guard<std::mutex> lock(backend.mutex);
        if (generation != backend.generation) return;
        if (backend.idle.size() >= capacity_) return;
        backend.idle.push_back({std::move(socket), std::chrono::steady_clock::now()});
        metrics_.http_backend(index).idle.add();
    } catch (...) { /* Pool caching is best-effort; an allocation failure discards the socket. */ }
}
