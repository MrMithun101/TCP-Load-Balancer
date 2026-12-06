#include "backend_health.h"
#include <algorithm>
#include <stdexcept>

BackendHealth::BackendHealth(const Config& config)
    : threshold_(static_cast<unsigned>(config.passive_failure_threshold)), base_ms_(config.eject_backoff_ms),
      maximum_ms_(config.eject_max_backoff_ms), next_ms_(base_ms_) {
    if (config.passive_failure_threshold < 1 || config.passive_failure_threshold > 1000 ||
        base_ms_ < 1 || maximum_ms_ < base_ms_ || maximum_ms_ > 3600000)
        throw std::invalid_argument("invalid backend ejection configuration");
}
BackendHealth::Clock::duration BackendHealth::remaining(Clock::time_point now) const {
    return up_ || now >= retry_at_ ? Clock::duration::zero() : retry_at_-now;
}
void BackendHealth::eject(Clock::time_point now) {
    up_ = false; ++generation_;
    retry_at_ = now + std::chrono::milliseconds(next_ms_);
    next_ms_ = std::min(maximum_ms_, next_ms_*2);
}
bool BackendHealth::finish_probe(uint64_t generation, bool success, Clock::time_point now) {
    if (generation != generation_ || !probe_due(now)) return false;
    if (!success) eject(now);
    else if (!up_) { up_ = true; ++generation_; failures_ = 0; }
    // A successful probe does not erase a passive streak or reset the backoff of a flapping application.
    return true;
}
bool BackendHealth::application_result(uint64_t generation, bool success, Clock::time_point now) {
    if (!up_ || generation != generation_) return false;
    if (success) { failures_ = 0; next_ms_ = base_ms_; return false; }
    failures_ = std::min(threshold_, failures_+1);
    if (failures_ < threshold_) return false;
    eject(now);
    return true;
}
