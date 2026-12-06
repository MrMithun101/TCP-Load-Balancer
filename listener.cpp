#include "listener.h"
#include "admin.h"
#include "proxy.h"
#include "scope_exit.h"
#include "thread_pool.h"
#include "health_probe.h"
#include "http_dispatch.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <memory>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>

volatile std::sig_atomic_t stop_requested = 0;
namespace { using Clock = std::chrono::steady_clock; }

struct Listener::HttpSession {
    Listener& listener;
    Socket socket;
    std::unique_ptr<TlsStream> tls;
    std::unique_ptr<HttpProxy::Connection> connection;
    Clock::time_point started = Clock::now();
    SessionStatus status = SessionStatus::Shutdown;
    HttpSession(Listener& owner, Socket client) : listener(owner), socket(std::move(client)) {}
    ~HttpSession() {
        if (listener.stopping_.load(std::memory_order_relaxed)) status = SessionStatus::Shutdown;
        listener.metrics_.finish(listener.backends_.size(), status, Clock::now()-started);
        listener.metrics_.completed.add();
    }
    HttpDispatch::Result step(bool expired) {
        try {
            if (listener.stopping_.load(std::memory_order_relaxed)) status = SessionStatus::Shutdown;
            else if (expired) status = SessionStatus::IdleTimeout;
            else {
                if (!connection) {
                    tls = listener.handshake(socket.get());
                    connection = std::make_unique<HttpProxy::Connection>(socket.get(), listener.stopping_, tls.get());
                    // A completed TLS handshake may have no HTTP bytes yet; park it instead of occupying a worker.
                    if (tls) return {true, tls->buffered()};
                }
                auto ended = listener.http_->step(*connection);
                if (!ended) {
                    status = SessionStatus::Completed;
                    return {true, !connection->pending.empty() || (tls && tls->buffered())};
                }
                status = *ended;
            }
        } catch (const IoError& error) {
            status = error.status == IoStatus::Stopped ? SessionStatus::Shutdown : SessionStatus::Error;
        } catch (const std::exception& error) {
            status = SessionStatus::InternalError;
            std::fprintf(stderr, "event=session_error message=%s\n", error.what());
        } catch (...) {
            status = SessionStatus::InternalError;
            std::fprintf(stderr, "event=session_error message=unknown exception\n");
        }
        listener.close_tls(socket.get(), tls.get());
        return {};
    }
};

Listener::Listener(Config config, Connector connector, Connector probe)
    : config_(std::move(config)), tls_context_(config_), server_(listen_socket(config_.bind, config_.port)),
      metrics_server_(listen_socket(config_.metrics_bind, config_.metrics_port)),
      metrics_(config_.backends, config_.mode == "http", tls_context_.get() != nullptr, config_.http_rate_limit_rps > 0), connector_(connector), probe_(probe) {
    for (const auto& endpoint : config_.backends) backends_.push_back({resolve(endpoint), BackendHealth(config_)});
    if (config_.mode == "http")
        http_ = std::make_unique<HttpProxy>(config_, metrics_, stopping_,
            [this](const std::vector<size_t>& candidates) { return reserve_http(candidates); },
            [this](size_t index) { release_backend(index); },
            [this](size_t index, int timeout) { return open_http(index, timeout); },
            [this](BackendLease lease, bool success) { report_backend(lease, success); });
}

void Listener::background_failed(const char* service, const char* message) noexcept {
    metrics_.background_errors.add();
    std::fprintf(stderr, "event=background_error service=%s message=%s\n", service, message);
    background_failed_.store(true, std::memory_order_relaxed);
    stopping_.store(true, std::memory_order_relaxed);
}

void Listener::run() {
    std::thread health, monitoring;
    {
        // Every exit stops and joins services before the worker pool or Listener is destroyed.
        auto services = on_scope_exit([&] {
            stopping_.store(true, std::memory_order_relaxed);
            if (health.joinable()) health.join();
            if (monitoring.joinable()) monitoring.join();
        });
        auto guarded_service = [this](const char* name, auto work) {
            try { work(); }
            catch (const std::exception& error) { background_failed(name, error.what()); }
            catch (...) { background_failed(name, "unknown exception"); }
        };
        health = std::thread([this, guarded_service] { guarded_service("health", [this] { check_health(); }); });
        monitoring = std::thread([this, guarded_service] {
            guarded_service("admin", [this] {
                AdminServer admin(metrics_server_.get(), stopping_, [this] { return metrics(); }, [this] { return ready(); });
                admin.run();
            });
        });
        std::cout << "event=listening port=" << config_.port << " strategy=" << config_.strategy
                  << " workers=" << config_.workers << " mode=" << config_.mode
                  << " tls=" << (tls_context_.get() != nullptr) << std::endl;
        if (http_) {
            HttpDispatch dispatch(server_.get(), config_, metrics_, stopping_, [this](Socket client) {
                auto session = std::make_shared<HttpSession>(*this, std::move(client));
                return [session](bool expired) { return session->step(expired); };
            });
            dispatch.run(stop_requested);
        } else {
            ThreadPool pool(static_cast<size_t>(config_.workers), static_cast<size_t>(config_.max_queue));
            // Cancel forwarding before pool destruction joins queued and active L4 tasks.
            auto workers = on_scope_exit([this] { stopping_.store(true, std::memory_order_relaxed); });
            while (!stop_requested && !stopping_.load(std::memory_order_relaxed)) {
                pollfd event{server_.get(), POLLIN, 0};
                if (poll(&event, 1, 100) <= 0 || !(event.revents & POLLIN)) continue;
                Socket client(accept(server_.get(), nullptr, nullptr));
                if (!client) continue;
                nonblocking(client.get());
                auto owner = std::make_shared<Socket>(std::move(client));
                metrics_.accepted.add();
                metrics_.queued.add();
                bool admitted = false;
                try {
                    admitted = pool.enqueue([this, owner] {
                        metrics_.queued.subtract();
                        if (stopping_.load(std::memory_order_relaxed)) return;
                        metrics_.active.add();
                        auto activity = on_scope_exit([this] { metrics_.active.subtract(); metrics_.completed.add(); });
                        try { serve(owner->get()); }
                        catch (const std::exception& error) {
                            std::fprintf(stderr, "event=session_error message=%s\n", error.what());
                        } catch (...) { std::fprintf(stderr, "event=session_error message=unknown exception\n"); }
                    });
                } catch (...) { metrics_.queued.subtract(); throw; }
                if (!admitted) { metrics_.queued.subtract(); metrics_.rejected.add(); }
            }
        }
    }
    if (background_failed_.load(std::memory_order_relaxed))
        throw std::runtime_error("background service failed; all threads joined");
    std::cout << "event=stopped" << std::endl;
}

void Listener::release_backend(size_t index) noexcept {
    // Release the reservation even if connect setup or forwarding throws.
    std::lock_guard<std::mutex> lock(mutex_);
    --backends_[index].active;
}

std::unique_ptr<TlsStream> Listener::handshake(int client) {
    if (!tls_context_.get()) return {};
    auto started = Clock::now();
    size_t outcome = 1;
    metrics_.tls_active.add();
    auto observe = on_scope_exit([&] {
        metrics_.tls_active.subtract(); metrics_.tls_handshakes[outcome].add();
        metrics_.tls_handshake_duration.observe(Clock::now()-started);
    });
    try {
        auto tls = std::make_unique<TlsStream>(tls_context_.get(), client);
        HttpIO io(client, stopping_, tls.get());
        io.handshake(started + std::chrono::milliseconds(config_.tls_handshake_timeout_ms));
        outcome = 0;
        return tls;
    } catch (const IoError& error) {
        outcome = error.status == IoStatus::Timeout ? 2 : error.status == IoStatus::Stopped ? 3 : 1;
        throw;
    }
}
void Listener::close_tls(int client, TlsStream* tls) noexcept {
    if (!tls) return;
    try {
        HttpIO io(client, stopping_, tls);
        io.close_tls(Clock::now() + std::chrono::milliseconds(config_.tls_shutdown_timeout_ms));
    } catch (...) { /* Teardown is bounded and best-effort; SSL_free never performs network I/O. */ }
}

void Listener::serve(int client) {
    auto started = Clock::now();
    size_t attributed = backends_.size(); // The metrics entry "none" represents no selected backend.
    auto status = SessionStatus::InternalError;
    auto session = on_scope_exit([&] { metrics_.finish(attributed, status, Clock::now() - started); });
    std::unique_ptr<TlsStream> tls;
    try { tls = handshake(client); }
    catch (const IoError& error) {
        status = error.status == IoStatus::Stopped ? SessionStatus::Shutdown : SessionStatus::Error;
        return;
    }
    auto close = on_scope_exit([&] { close_tls(client, tls.get()); });
    std::vector<bool> tried(backends_.size(), false);
    for (size_t attempt = 0; attempt < backends_.size() && !stopping_.load(std::memory_order_relaxed); ++attempt) {
        size_t index = backends_.size();
        uint64_t generation = 0;
        {
            // Pick and reserve as one transaction so concurrent least-connection decisions see reservations.
            std::lock_guard<std::mutex> lock(mutex_);
            for (size_t offset = 0; offset < backends_.size(); ++offset) {
                size_t candidate = (cursor_ + offset) % backends_.size();
                if (tried[candidate] || !backends_[candidate].health.up()) continue;
                if (index == backends_.size() || (config_.strategy == "least-conn" && backends_[candidate].active < backends_[index].active))
                    index = candidate;
                if (config_.strategy == "round-robin") break;
            }
            if (index == backends_.size()) break;
            cursor_ = (index + 1) % backends_.size();
            ++backends_[index].active;
            generation = backends_[index].health.generation();
        }
        auto reservation = on_scope_exit([this, index] { release_backend(index); });
        attributed = index;
        tried[index] = true;
        Socket backend;
        {
            auto connect_started = Clock::now();
            auto observe = on_scope_exit([&] { metrics_.connect_duration.observe(Clock::now() - connect_started); });
            backend = connector_(backends_[index].address, config_.connect_timeout_ms);
        }
        if (!backend) {
            metrics_.backend(index).connect_failures.add();
            report_backend({index, generation}, false);
            continue; // No application bytes were sent; another healthy backend is safe to try.
        }
        metrics_.backend(index).connections.add();
        auto result = Proxy::forward(client, backend.get(), config_.idle_timeout_ms, stopping_, metrics_.traffic, tls.get(), config_.tls_shutdown_timeout_ms);
        if (result.backend_failure) report_backend({index, generation}, false);
        else if (!result.error && !result.timed_out && !stopping_.load(std::memory_order_relaxed) &&
                 (result.upstream_bytes || result.downstream_bytes)) report_backend({index, generation}, true);
        status = stopping_.load(std::memory_order_relaxed) ? SessionStatus::Shutdown :
                 result.error ? SessionStatus::Error :
                 result.timed_out ? SessionStatus::IdleTimeout : SessionStatus::Completed;
        return;
    }
    attributed = backends_.size();
    status = stopping_.load(std::memory_order_relaxed) ? SessionStatus::Shutdown : SessionStatus::NoBackend;
}

BackendLease Listener::reserve_http(const std::vector<size_t>& candidates) {
    // HTTP routing and least-connection reservations must see a consistent health/occupancy state.
    std::lock_guard<std::mutex> lock(mutex_);
    size_t selected = backends_.size();
    for (size_t offset = 0; offset < backends_.size(); ++offset) {
        size_t index = (cursor_+offset) % backends_.size();
        if (!backends_[index].health.up() || std::find(candidates.begin(), candidates.end(), index) == candidates.end()) continue;
        if (selected == backends_.size() || (config_.strategy == "least-conn" && backends_[index].active < backends_[selected].active)) selected = index;
        if (config_.strategy == "round-robin") break;
    }
    if (selected != backends_.size()) { ++backends_[selected].active; cursor_ = (selected+1) % backends_.size(); }
    return {selected, selected == backends_.size() ? 0 : backends_[selected].health.generation()};
}

Socket Listener::open_http(size_t index, int timeout) {
    auto started = Clock::now();
    auto observe = on_scope_exit([&] { metrics_.connect_duration.observe(Clock::now()-started); });
    Socket socket = connector_(backends_[index].address, timeout);
    int error = errno;
    if (socket) metrics_.backend(index).connections.add();
    else metrics_.backend(index).connect_failures.add();
    errno = error;
    return socket;
}

void Listener::report_backend(BackendLease lease, bool success) {
    uint64_t generation = 0;
    bool ejected;
    {
        // Completion order defines the passive streak; old generations cannot poison a recovered backend.
        std::lock_guard<std::mutex> lock(mutex_);
        auto& health = backends_[lease.index].health;
        ejected = health.application_result(lease.generation, success, Clock::now());
        generation = health.generation();
    }
    if (ejected) {
        metrics_.backend(lease.index).ejections[1].add();
        if (http_) http_->invalidate_backend(lease.index, generation);
    }
}

void Listener::check_health() {
    while (!stopping_.load(std::memory_order_relaxed)) {
        for (size_t i = 0; i < backends_.size() && !stopping_.load(std::memory_order_relaxed); ++i) {
            uint64_t generation;
            {
                // Only due backends are probed; snapshot the epoch before doing network I/O without the lock.
                std::lock_guard<std::mutex> lock(mutex_);
                if (!backends_[i].health.probe_due(Clock::now())) continue;
                generation = backends_[i].health.generation();
            }
            bool healthy = config_.mode == "http" ?
                http_health_probe(config_, config_.backends[i], backends_[i].address, stopping_, probe_) :
                static_cast<bool>(probe_(backends_[i].address, config_.connect_timeout_ms));
            if (stopping_.load(std::memory_order_relaxed)) return;
            if (!healthy) metrics_.backend(i).health_failures.add();
            bool changed = false, accepted = false;
            uint64_t next_generation;
            {
                // A stale probe must not bypass a newer ejection's cooldown or overwrite a re-admission.
                std::lock_guard<std::mutex> lock(mutex_);
                auto& health = backends_[i].health;
                bool previous = health.up();
                accepted = health.finish_probe(generation, healthy, Clock::now());
                changed = accepted && previous != health.up();
                next_generation = health.generation();
            }
            if (accepted && !healthy) {
                metrics_.backend(i).ejections[0].add();
                if (http_) http_->invalidate_backend(i, next_generation);
            }
            if (changed)
                std::cout << "event=backend_health backend=" << config_.backends[i].label() << " healthy=" << healthy << std::endl;
        }
        for (int elapsed = 0; elapsed < config_.health_interval_ms && !stopping_.load(std::memory_order_relaxed); elapsed += 50)
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(50, config_.health_interval_ms - elapsed)));
    }
}

bool Listener::ready() {
    // Read backend state consistently with selection and health transitions.
    std::lock_guard<std::mutex> lock(mutex_);
    return !stopping_.load(std::memory_order_relaxed) &&
        std::any_of(backends_.begin(), backends_.end(), [](const Backend& b) { return b.health.up(); });
}

std::string Listener::metrics() {
    std::vector<BackendSnapshot> snapshots(backends_.size());
    {
        // Copy only mutable routing state; allocations and text formatting happen outside the lock.
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < backends_.size(); ++i)
            snapshots[i] = {backends_[i].health.up(), backends_[i].active, backends_[i].health.failures(),
                std::chrono::duration<double>(backends_[i].health.remaining(Clock::now())).count()};
    }
    return metrics_.render(snapshots);
}
