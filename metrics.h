#pragma once
#include "config.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

class Counter {
public:
    void add(uint64_t n = 1) noexcept { value_.fetch_add(n, std::memory_order_relaxed); }
    void subtract(uint64_t n = 1) noexcept { value_.fetch_sub(n, std::memory_order_relaxed); }
    uint64_t value() const noexcept { return value_.load(std::memory_order_relaxed); }
private:
    // Telemetry is observed concurrently but publishes no application state; relaxed is sufficient.
    std::atomic<uint64_t> value_{0};
};

class Histogram {
public:
    explicit Histogram(bool fine = false) : first_bound_(fine ? 0 : 4) {}
    void observe(std::chrono::steady_clock::duration elapsed) noexcept;
    void write(std::ostream& out, const char* name, const char* help) const;
private:
    inline static constexpr std::array<int64_t, 20> bounds_ns_{
        50000, 100000, 250000, 500000, 1000000, 5000000, 10000000, 25000000, 50000000, 100000000,
        250000000, 500000000, 1000000000, 2500000000, 5000000000,
        10000000000, 30000000000, 60000000000, 120000000000, 300000000000};
    // Disjoint bins cost one increment per observation; scrapes form cumulative buckets.
    std::array<Counter, bounds_ns_.size() + 1> bins_;
    Counter sum_ns_;
    size_t first_bound_; // Immutable; existing TCP histograms retain their original 1ms first bound.
};

enum class SessionStatus : size_t { Completed, Error, IdleTimeout, Shutdown, NoBackend, InternalError, Count };

struct BackendMetrics {
    Counter connections, connect_failures, health_failures;
    std::array<Counter, static_cast<size_t>(SessionStatus::Count)> sessions;
    std::array<Counter, 2> ejections; // Relaxed health telemetry: active probe and passive application causes.
};
struct HttpBackendMetrics {
    // Fixed status-code slots bound cardinality; the underlying Counter supplies relaxed atomic updates.
    std::array<Counter, 500> requests;
    Counter reuses, idle;
    Counter attempts, failures;
};

struct BackendSnapshot {
    bool healthy = false;
    uint64_t active = 0;
    unsigned consecutive_failures = 0;
    double backoff_seconds = 0;
};
struct TrafficCounters { Counter upstream, downstream; };

class Metrics {
public:
    explicit Metrics(const std::vector<Endpoint>& endpoints, bool http_enabled = false, bool tls_enabled = false, bool rate_limit_enabled = false);
    BackendMetrics& backend(size_t index) noexcept { return *backends_[index]; }
    void finish(size_t backend, SessionStatus status, std::chrono::steady_clock::duration elapsed) noexcept;
    HttpBackendMetrics& http_backend(size_t index) noexcept { return *http_backends_[index]; }
    void finish_http(size_t backend, int status, std::chrono::steady_clock::duration elapsed, bool delivered) noexcept;
    std::string render(const std::vector<BackendSnapshot>& snapshots) const;
    Counter accepted, active, queued, rejected, completed, errors, no_backend, timeouts, background_errors;
    TrafficCounters traffic;
    Histogram connect_duration, session_duration;
    Counter http_started, http_active, http_aborted, http_log_dropped;
    Histogram http_duration{true}; // HTTP requests also get 50us/100us/250us/500us buckets.
    std::array<Counter, 2> http_rate_limited; // Relaxed rejection counters: tokens and capacity; no per-IP labels.
    Counter http_rate_limit_buckets, http_rate_limit_evictions;
    Counter http_retries, http_retry_successes;
    Counter http_parked; // Relaxed telemetry for HTTP clients parked outside the fixed worker pool.
    Counter tls_active;
    std::array<Counter, 4> tls_handshakes; // Relaxed telemetry slots: success, error, timeout, cancelled.
    Histogram tls_handshake_duration{true};
private:
    bool tls_enabled_;
    bool rate_limit_enabled_;
    std::vector<std::unique_ptr<BackendMetrics>> backends_; // Fixed before threads start; last entry is "none".
    std::vector<std::string> labels_; // Pre-escaped labels bound cardinality to configured backends.
    std::vector<std::unique_ptr<HttpBackendMetrics>> http_backends_; // Allocated only in HTTP mode, before threads start.
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};
