#include "rate_limiter.h"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <stdexcept>

namespace {
uint32_t mix(uint32_t value) {
    value ^= value >> 16; value *= 0x7feb352dU;
    value ^= value >> 15; value *= 0x846ca68bU;
    return value ^ (value >> 16);
}
}

RateLimiter::RateLimiter(const Config& config, Metrics& metrics)
    : rate_(config.http_rate_limit_rps), burst_(static_cast<double>(config.http_rate_limit_burst)), metrics_(metrics) {
    if (!std::isfinite(rate_) || rate_ < 0 || rate_ > 1000000 || (rate_ > 0 && rate_ < .001) ||
        config.http_rate_limit_burst < 1 || config.http_rate_limit_burst > 1000000 ||
        config.http_rate_limit_max_ips < 1 || config.http_rate_limit_max_ips > 1000000 ||
        config.http_rate_limit_idle_ms < 1 || config.http_rate_limit_idle_ms > 3600000)
        throw std::invalid_argument("invalid HTTP rate limiter configuration");
    if (!enabled()) return;
    // Forgetting a bucket must never restore tokens before natural full refill could have done so.
    idle_ = std::max(std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(config.http_rate_limit_idle_ms)),
                     std::chrono::ceil<Clock::duration>(std::chrono::duration<double>(burst_/rate_)));
    size_t count = std::min<size_t>(16, config.http_rate_limit_max_ips);
    for (size_t i = 0; i < count; ++i)
        shards_.push_back(std::make_unique<Shard>(config.http_rate_limit_max_ips/count + (i < config.http_rate_limit_max_ips%count)));
}

RateLimiter::Decision RateLimiter::deny(Reason reason, double seconds) {
    metrics_.http_rate_limited[static_cast<size_t>(reason)].add();
    return {false, static_cast<uint64_t>(std::max(1.0, std::ceil(seconds))), reason};
}

RateLimiter::Decision RateLimiter::allow(uint32_t peer, Clock::time_point now) {
    if (!enabled()) return {true, 0, Reason::Tokens};
    auto& shard = *shards_[mix(peer)%shards_.size()];
    // Keep refill, consumption, eviction, and insertion atomic for peers mapped to this shard.
    std::lock_guard<std::mutex> lock(shard.mutex);
    now = std::max(now, shard.latest); // Callers may reach the lock in a different order than clock samples.
    shard.latest = now;
    // Bound cleanup work per admission, including after a long idle period.
    for (size_t removed = 0; removed < 8 && !shard.order.empty(); ++removed) {
        auto oldest = shard.buckets.find(shard.order.front());
        if (now-oldest->second.updated < idle_) break;
        shard.order.pop_front(); shard.buckets.erase(oldest);
        metrics_.http_rate_limit_buckets.subtract(); metrics_.http_rate_limit_evictions.add();
    }
    auto found = shard.buckets.find(peer);
    if (found != shard.buckets.end()) {
        auto& bucket = found->second;
        double elapsed = std::chrono::duration<double>(now-bucket.updated).count();
        bucket.tokens = std::min(burst_, bucket.tokens+elapsed*rate_);
        bucket.updated = now;
        shard.order.splice(shard.order.end(), shard.order, bucket.position);
        if (bucket.tokens < 1) return deny(Reason::Tokens, (1-bucket.tokens)/rate_);
        bucket.tokens -= 1;
        return {true, 0, Reason::Tokens};
    }
    if (shard.buckets.size() >= shard.capacity) {
        const auto& oldest = shard.buckets.at(shard.order.front());
        return deny(Reason::Capacity, std::chrono::duration<double>(idle_-(now-oldest.updated)).count());
    }
    shard.order.push_back(peer);
    try {
        shard.buckets.emplace(peer, Bucket{burst_-1, now, std::prev(shard.order.end())});
    } catch (...) {
        shard.order.pop_back(); // Roll back the LRU node if allocation fails; never leave an unindexed bucket.
        throw;
    }
    metrics_.http_rate_limit_buckets.add();
    return {true, 0, Reason::Tokens};
}
