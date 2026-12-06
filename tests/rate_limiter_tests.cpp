#include "rate_limiter.h"
#include "http_parser.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <thread>

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("check failed: " #condition); } while (false)

namespace {
using Time = RateLimiter::Clock::time_point;
using namespace std::chrono_literals;
Config settings(double rate = 4, size_t burst = 3, size_t capacity = 4096, int idle = 60000) {
    Config config;
    config.mode = "http"; config.http_rate_limit_rps = rate; config.http_rate_limit_burst = burst;
    config.http_rate_limit_max_ips = capacity; config.http_rate_limit_idle_ms = idle;
    return config;
}
void disabled() {
    auto config = settings(0, 1, 1);
    Metrics metrics(config.backends, true);
    RateLimiter limiter(config, metrics);
    CHECK(!limiter.enabled());
    for (uint32_t ip = 0; ip < 10000; ++ip) CHECK(limiter.allow(ip, Time{}).allowed);
    CHECK(metrics.http_rate_limit_buckets.value() == 0);
    CHECK(metrics.http_rate_limited[0].value() == 0 && metrics.http_rate_limited[1].value() == 0);
}
void refill_and_clock_order() {
    auto config = settings();
    Metrics metrics(config.backends, true, false, true);
    RateLimiter limiter(config, metrics);
    for (int i = 0; i < 3; ++i) CHECK(limiter.allow(1, Time{}).allowed);
    auto rejected = limiter.allow(1, Time{});
    CHECK(!rejected.allowed && rejected.retry_after == 1 && rejected.reason == RateLimiter::Reason::Tokens);
    CHECK(!limiter.allow(1, Time{}+125ms).allowed);
    CHECK(limiter.allow(1, Time{}+250ms).allowed);
    CHECK(!limiter.allow(1, Time{}+250ms).allowed);
    for (int i = 0; i < 3; ++i) CHECK(limiter.allow(1, Time{}+10s).allowed);
    CHECK(!limiter.allow(1, Time{}+5s).allowed); // An older clock sample cannot create another refill.
    CHECK(metrics.http_rate_limit_buckets.value() == 1);
}
void fractional_rates_and_bounds() {
    auto config = settings(.25, 1);
    Metrics metrics(config.backends, true);
    RateLimiter limiter(config, metrics);
    CHECK(limiter.allow(1, Time{}).allowed);
    CHECK(limiter.allow(1, Time{}).retry_after == 4);
    CHECK(limiter.allow(1, Time{}+1500ms).retry_after == 3);
    CHECK(limiter.allow(1, Time{}+4s).allowed);
    auto smallest = settings(.001, 1000000, 1, 1);
    RateLimiter slow(smallest, metrics);
    CHECK(slow.allow(1, Time{}).allowed);
    CHECK(slow.allow(2, Time{}).retry_after == 1000000000ULL);
    auto largest = settings(1000000, 1);
    RateLimiter fast(largest, metrics);
    CHECK(fast.allow(1, Time{}).allowed);
    CHECK(!fast.allow(1, Time{}).allowed);
    CHECK(fast.allow(1, Time{}+1us).allowed);
}
void capacity_and_safe_expiry() {
    auto config = settings(1, 2, 1, 1);
    Metrics metrics(config.backends, true);
    RateLimiter limiter(config, metrics);
    CHECK(limiter.allow(1, Time{}).allowed && limiter.allow(1, Time{}).allowed);
    auto full = limiter.allow(2, Time{});
    CHECK(!full.allowed && full.reason == RateLimiter::Reason::Capacity && full.retry_after == 2);
    CHECK(!limiter.allow(1, Time{}+1ms).allowed); // Configured 1ms expiry cannot reset an exhausted bucket.
    CHECK(limiter.allow(2, Time{}+1s).reason == RateLimiter::Reason::Capacity);
    CHECK(limiter.allow(1, Time{}+1s).allowed);
    CHECK(limiter.allow(2, Time{}+3s).allowed);
    CHECK(metrics.http_rate_limit_buckets.value() == 1 && metrics.http_rate_limit_evictions.value() == 1);
    CHECK(!limiter.allow(1, Time{}+3s).allowed); // Non-stale occupants are never evicted to admit a new IP.
}
void bounded_churn_and_cleanup() {
    auto config = settings(1, 1, 256, 1);
    Metrics metrics(config.backends, true);
    RateLimiter limiter(config, metrics);
    for (uint32_t ip = 0; ip < 10000; ++ip) {
        limiter.allow(ip, Time{});
        CHECK(metrics.http_rate_limit_buckets.value() <= 256);
    }
    CHECK(metrics.http_rate_limit_buckets.value() == 256);
    CHECK(metrics.http_rate_limited[1].value() == 10000-256);
    limiter.allow(0, Time{}+2s);
    CHECK(metrics.http_rate_limit_evictions.value() == 8); // Work is bounded even when a whole shard is stale.
    CHECK(metrics.http_rate_limit_buckets.value() <= 249);
}
void concurrent_same_and_distinct_peers() {
    auto config = settings(.001, 37);
    Metrics metrics(config.backends, true);
    RateLimiter limiter(config, metrics);
    std::array<std::thread, 16> workers;
    std::array<size_t, 16> admitted{}; // Each worker owns its own slot; joins publish results to this thread.
    for (size_t i = 0; i < workers.size(); ++i) workers[i] = std::thread([&, i] {
        for (int n = 0; n < 100; ++n) if (limiter.allow(42, Time{}).allowed) ++admitted[i];
    });
    for (auto& worker : workers) worker.join();
    size_t total = 0; for (size_t n : admitted) total += n;
    CHECK(total == 37 && metrics.http_rate_limited[0].value() == 1600-37);
    CHECK(metrics.http_rate_limit_buckets.value() == 1);
    auto separate_config = settings(.001, 3);
    Metrics separate_metrics(config.backends, true);
    RateLimiter separate(separate_config, separate_metrics);
    admitted.fill(0);
    for (size_t i = 0; i < workers.size(); ++i) workers[i] = std::thread([&, i] {
        for (int n = 0; n < 10; ++n) if (separate.allow(static_cast<uint32_t>(i), Time{}).allowed) ++admitted[i];
    });
    for (auto& worker : workers) worker.join();
    for (size_t count : admitted) CHECK(count == 3);
    CHECK(separate_metrics.http_rate_limit_buckets.value() == 16);
}
void header_admission_pause() {
    for (bool chunked : {false, true}) {
        std::string headers = std::string("POST / HTTP/1.1\r\nHost: x\r\n") +
            (chunked ? "Transfer-Encoding: chunked\r\n\r\n" : "Content-Length: 3\r\n\r\n");
        std::string body = chunked ? "3\r\nabc\r\n0\r\n\r\n" : "abc";
        std::string next = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
        HttpParser parser(HttpParser::Kind::Request, 4096, 4096);
        CHECK(parser.feed(headers+body+next, true) == headers.size());
        CHECK(parser.headers_complete() && !parser.complete() && parser.message().body.empty());
        CHECK(parser.feed(body+next, true) == 0);
        CHECK(parser.feed(body+next) == body.size());
        CHECK(parser.complete() && parser.take().body == "abc");
    }
}
void invalid_configuration() {
    auto check = [](Config config) {
        Metrics metrics(config.backends, true);
        try { RateLimiter limiter(config, metrics); }
        catch (const std::invalid_argument&) { return; }
        throw std::runtime_error("invalid limiter settings accepted");
    };
    for (double rate : {-1., .0001, 1000001., std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) check(settings(rate));
    check(settings(1, 0)); check(settings(1, 1000001)); check(settings(1, 1, 0));
    check(settings(1, 1, 1000001)); check(settings(1, 1, 1, 0)); check(settings(1, 1, 1, 3600001));
}
}
int main() {
    try {
        disabled(); refill_and_clock_order(); fractional_rates_and_bounds(); capacity_and_safe_expiry();
        bounded_churn_and_cleanup(); concurrent_same_and_distinct_peers(); header_admission_pause(); invalid_configuration();
        std::puts("Rate limiter burst/refill, expiry/capacity/churn, concurrency, and header-admission tests passed.");
        return 0;
    } catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
}
