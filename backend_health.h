#pragma once
#include "config.h"
#include <chrono>
#include <cstddef>
#include <cstdint>

struct BackendLease { size_t index; uint64_t generation = 0; };

// The routing mutex owns this state. Explicit times also permit deterministic transition tests.
class BackendHealth {
public:
    using Clock = std::chrono::steady_clock;
    explicit BackendHealth(const Config& config);
    bool up() const { return up_; }
    uint64_t generation() const { return generation_; }
    unsigned failures() const { return failures_; }
    bool probe_due(Clock::time_point now) const { return now >= retry_at_; }
    Clock::duration remaining(Clock::time_point now) const;
    bool finish_probe(uint64_t generation, bool success, Clock::time_point now);
    bool application_result(uint64_t generation, bool success, Clock::time_point now);
private:
    void eject(Clock::time_point now);
    bool up_ = false;
    uint64_t generation_ = 0;
    unsigned failures_ = 0, threshold_;
    int base_ms_, maximum_ms_, next_ms_;
    Clock::time_point retry_at_{};
};
