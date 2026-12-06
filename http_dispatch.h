#pragma once
#include "config.h"
#include "metrics.h"
#include "network.h"
#include "thread_pool.h"
#include <atomic>
#include <chrono>
#include <csignal>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

// Park complete HTTP keep-alive sessions outside workers. Each callback has exclusive ownership
// until it publishes completion; partial messages and backend I/O retain their existing deadlines.
class HttpDispatch {
public:
    struct Result { bool keep_alive = false, buffered = false; };
    using Work = std::function<Result(bool expired)>;
    using Accept = std::function<Work(Socket)>;
    HttpDispatch(int listener, const Config& config, Metrics& metrics, std::atomic<bool>& stopping, Accept accept);
    ~HttpDispatch();
    void run(const volatile std::sig_atomic_t& signal);
private:
    using Clock = std::chrono::steady_clock;
    enum class State { Parked, Ready, Running };
    struct Entry {
        uint64_t id;
        int fd;
        Work work;
        State state = State::Ready;
        bool registered = false, expired = false;
        Result result;
        Clock::time_point deadline;
        Entry* next = nullptr;
    };
    void accept_clients();
    void park(Entry& entry);
    void ready(Entry& entry, bool expired = false);
    void completions();
    void schedule();
    void wait();
    void watch(int fd, uint64_t token, bool modify = false);
    void publish(Entry& entry) noexcept;
    int listener_;
    const Config& config_;
    Metrics& metrics_;
    std::atomic<bool>& stopping_; // Listener joins services; our pool joins before session storage is destroyed.
    Accept accept_;
    Socket wake_read_, wake_write_, epoll_;
    uint64_t sequence_ = 2;
    std::unordered_map<uint64_t, std::unique_ptr<Entry>> clients_; // Reactor thread alone owns the registry/readiness state.
    std::deque<Entry*> ready_;
    std::mutex completed_mutex_; // Transfers each session and its result from one worker back to the reactor.
    Entry* completed_ = nullptr; // Intrusive completion list avoids allocation failure on the worker return path.
    Clock::time_point next_expiry_{};
    ThreadPool pool_; // Declared last: joins workers before wake descriptors, completion storage, or sessions are destroyed.
};
