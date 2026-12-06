#include "http_dispatch.h"
#include "scope_exit.h"
#include <cerrno>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/epoll.h>
#endif

HttpDispatch::HttpDispatch(int listener, const Config& config, Metrics& metrics,
                           std::atomic<bool>& stopping, Accept accept)
    : listener_(listener), config_(config), metrics_(metrics), stopping_(stopping), accept_(std::move(accept)),
      pool_(static_cast<size_t>(config.workers), static_cast<size_t>(config.max_queue)) {
    int descriptors[2];
    if (pipe(descriptors) < 0) throw std::runtime_error("HTTP completion pipe failed");
    wake_read_ = Socket(descriptors[0]); wake_write_ = Socket(descriptors[1]);
    nonblocking(wake_read_.get()); nonblocking(wake_write_.get());
#ifdef __linux__
    epoll_ = Socket(epoll_create1(EPOLL_CLOEXEC));
    if (!epoll_) throw std::runtime_error("HTTP dispatch epoll_create1 failed");
    watch(listener_, 0); watch(wake_read_.get(), 1);
#endif
}
HttpDispatch::~HttpDispatch() {
    stopping_.store(true, std::memory_order_relaxed);
    // Running/queued tasks decrement their own gauges while the pool joins. These entries have no worker owner.
    for (const auto& pair : clients_) {
        if (pair.second->state == State::Parked) metrics_.http_parked.subtract();
        else if (pair.second->state == State::Ready) metrics_.queued.subtract();
    }
}
void HttpDispatch::watch(int fd, uint64_t token, bool modify) {
#ifdef __linux__
    epoll_event event{}; event.data.u64 = token; event.events = EPOLLIN;
    if (token >= 2) event.events |= EPOLLONESHOT;
    if (epoll_ctl(epoll_.get(), modify ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, fd, &event) < 0)
        throw std::runtime_error("HTTP dispatch epoll_ctl failed");
#else
    (void)fd; (void)token; (void)modify;
#endif
}
void HttpDispatch::park(Entry& entry) {
    entry.deadline = Clock::now() + std::chrono::milliseconds(config_.idle_timeout_ms);
    watch(entry.fd, entry.id, entry.registered);
    entry.registered = true;
    entry.state = State::Parked;
    metrics_.http_parked.add();
}
void HttpDispatch::ready(Entry& entry, bool expired) {
    ready_.push_back(&entry);
    if (entry.state == State::Parked) metrics_.http_parked.subtract();
    entry.state = State::Ready; entry.expired = expired;
    metrics_.queued.add();
}
void HttpDispatch::accept_clients() {
    for (unsigned count = 0; count < 256; ++count) {
        Socket client(accept(listener_, nullptr, nullptr));
        if (!client) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            throw std::runtime_error("HTTP accept failed");
        }
        metrics_.accepted.add();
        if (clients_.size() >= static_cast<size_t>(config_.workers + config_.max_queue)) {
            metrics_.rejected.add(); continue;
        }
        nonblocking(client.get());
        int fd = client.get();
        auto entry = std::make_unique<Entry>();
        entry->id = sequence_++; entry->fd = fd; entry->work = accept_(std::move(client));
        auto& owned = *clients_.emplace(entry->id, std::move(entry)).first->second;
        // Preserve TLS handshake admission/deadlines; plaintext clients and completed handshakes can park idle.
        if (config_.tls_cert.empty()) park(owned);
        else ready(owned);
    }
}
void HttpDispatch::publish(Entry& entry) noexcept {
    bool notify;
    {
        // Result/state ownership becomes visible to the reactor through this completion lock.
        std::lock_guard<std::mutex> lock(completed_mutex_);
        notify = completed_ == nullptr;
        entry.next = completed_; completed_ = &entry;
    }
    if (notify) {
        char byte = 1;
        // EAGAIN means a wake is already pending. EINTR must retry to avoid a lost completion wake.
        while (write(wake_write_.get(), &byte, 1) < 0 && errno == EINTR) {}
    }
}
void HttpDispatch::completions() {
    char bytes[256];
    while (read(wake_read_.get(), bytes, sizeof(bytes)) > 0) {}
    Entry* finished;
    {
        // Detach the completed batch; callbacks/results are no longer being modified by workers.
        std::lock_guard<std::mutex> lock(completed_mutex_);
        finished = completed_; completed_ = nullptr;
    }
    while (finished) {
        Entry& entry = *finished; finished = entry.next;
        if (!entry.result.keep_alive) clients_.erase(entry.id);
        else if (entry.result.buffered) ready(entry);
        else park(entry);
    }
}
void HttpDispatch::schedule() {
    while (!ready_.empty()) {
        Entry* entry = ready_.front();
        if (!pool_.enqueue([this, entry] {
            metrics_.queued.subtract();
            metrics_.active.add();
            auto active = on_scope_exit([&] { metrics_.active.subtract(); });
            try { entry->result = entry->work(entry->expired); }
            catch (...) { entry->result = {}; } // Listener's callback records/logs errors; always return ownership.
            publish(*entry);
        })) return;
        entry->state = State::Running;
        ready_.pop_front();
    }
}
void HttpDispatch::wait() {
#ifdef __linux__
    epoll_event events[256]{};
    int count = epoll_wait(epoll_.get(), events, 256, 50);
    if (count < 0 && errno != EINTR) throw std::runtime_error("HTTP dispatch epoll_wait failed");
    for (int i = 0; i < count; ++i) {
        uint64_t token = events[i].data.u64;
        if (token == 0) accept_clients();
        else if (token >= 2) {
            auto it = clients_.find(token);
            // Unique tokens make late readiness harmless even if the OS has reused a closed descriptor.
            if (it != clients_.end() && it->second->state == State::Parked) ready(*it->second);
        }
    }
#else
    std::vector<pollfd> events{{listener_, POLLIN, 0}, {wake_read_.get(), POLLIN, 0}};
    std::vector<uint64_t> tokens;
    for (const auto& pair : clients_) if (pair.second->state == State::Parked) {
        events.push_back({pair.second->fd, POLLIN, 0}); tokens.push_back(pair.first);
    }
    int count = poll(events.data(), events.size(), 50);
    if (count < 0 && errno != EINTR) throw std::runtime_error("HTTP dispatch poll failed");
    if (count <= 0) return;
    if (events[0].revents) accept_clients();
    for (size_t i = 2; i < events.size(); ++i) if (events[i].revents) {
        auto it = clients_.find(tokens[i-2]);
        if (it != clients_.end() && it->second->state == State::Parked) ready(*it->second);
    }
#endif
}
void HttpDispatch::run(const volatile std::sig_atomic_t& signal) {
    while (!signal && !stopping_.load(std::memory_order_relaxed)) {
        completions();
        auto now = Clock::now();
        if (now >= next_expiry_) {
            for (auto& pair : clients_)
                if (pair.second->state == State::Parked && now >= pair.second->deadline) ready(*pair.second, true);
            next_expiry_ = now + std::chrono::milliseconds(50);
        }
        schedule();
        wait();
    }
}
