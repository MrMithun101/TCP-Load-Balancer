#pragma once
#include "config.h"
#include "metrics.h"
#include <chrono>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

class RateLimiter {
public:
    using Clock = std::chrono::steady_clock;
    enum class Reason : size_t { Tokens, Capacity };
    struct Decision { bool allowed; uint64_t retry_after; Reason reason; };
    RateLimiter(const Config& config, Metrics& metrics);
    bool enabled() const { return rate_ > 0; }
    Decision allow(uint32_t peer, Clock::time_point now = Clock::now());
private:
    struct Bucket {
        double tokens;
        Clock::time_point updated;
        std::list<uint32_t>::iterator position;
    };
    struct Shard {
        explicit Shard(size_t limit) : capacity(limit) { buckets.reserve(limit); }
        // Serializes token consumption, refill, and LRU/index ownership for this shard only.
        std::mutex mutex;
        size_t capacity;
        Clock::time_point latest{};
        std::list<uint32_t> order;
        std::unordered_map<uint32_t, Bucket> buckets;
    };
    Decision deny(Reason reason, double seconds);
    double rate_, burst_;
    Clock::duration idle_{};
    Metrics& metrics_;
    std::vector<std::unique_ptr<Shard>> shards_; // Capacities sum to max_ips; allocated before workers start.
};
