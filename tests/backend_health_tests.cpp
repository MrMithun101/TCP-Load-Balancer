#include "backend_health.h"
#include "http_pool.h"
#include <cstdio>
#include <stdexcept>
#include <sys/socket.h>

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("check failed: " #condition); } while (false)
namespace {
using Time = BackendHealth::Clock::time_point;
using namespace std::chrono_literals;
Config settings() {
    Config config; config.passive_failure_threshold = 2; config.eject_backoff_ms = 100; config.eject_max_backoff_ms = 400;
    return config;
}
void transitions_and_stale_completions() {
    auto config = settings(); BackendHealth state(config);
    CHECK(!state.up() && state.probe_due(Time{}));
    CHECK(state.finish_probe(0, true, Time{}));
    auto first = state.generation();
    CHECK(state.up() && !state.application_result(first, false, Time{}));
    CHECK(state.failures() == 1);
    CHECK(state.finish_probe(first, true, Time{}));
    CHECK(state.failures() == 1); // Healthy probes must not erase an application's failure streak.
    CHECK(state.application_result(first, false, Time{}));
    auto down = state.generation();
    CHECK(!state.up() && state.remaining(Time{}) == 100ms);
    CHECK(!state.finish_probe(first, true, Time{}+1s)); // A stale probe cannot re-admit the backend.
    CHECK(!state.finish_probe(down, true, Time{}+99ms));
    CHECK(!state.application_result(first, true, Time{}+100ms));
    CHECK(state.finish_probe(down, true, Time{}+100ms));
    CHECK(state.up() && state.failures() == 0);
    auto recovered = state.generation();
    CHECK(!state.application_result(first, false, Time{}+100ms));
    CHECK(state.failures() == 0 && state.generation() == recovered);
    CHECK(!state.application_result(recovered, false, Time{}+100ms));
    CHECK(state.application_result(recovered, false, Time{}+100ms));
    CHECK(state.remaining(Time{}+100ms) == 200ms); // Probe recovery alone does not reset backoff.
}
void capped_backoff_and_application_reset() {
    auto config = settings(); BackendHealth state(config);
    CHECK(state.finish_probe(0, false, Time{}));
    CHECK(state.remaining(Time{}) == 100ms);
    CHECK(state.finish_probe(state.generation(), false, Time{}+100ms));
    CHECK(state.remaining(Time{}+100ms) == 200ms);
    CHECK(state.finish_probe(state.generation(), false, Time{}+300ms));
    CHECK(state.remaining(Time{}+300ms) == 400ms);
    CHECK(state.finish_probe(state.generation(), false, Time{}+700ms));
    CHECK(state.remaining(Time{}+700ms) == 400ms);
    CHECK(!state.up() && state.remaining(Time{}+2s) == 0ms); // Timer expiry still needs a successful probe.
    CHECK(state.finish_probe(state.generation(), true, Time{}+2s));
    auto lease = state.generation();
    CHECK(!state.application_result(lease, false, Time{}+2s));
    CHECK(!state.application_result(lease, true, Time{}+2s));
    CHECK(state.failures() == 0);
    CHECK(!state.application_result(lease, false, Time{}+2s));
    CHECK(state.application_result(lease, false, Time{}+2s));
    CHECK(state.remaining(Time{}+2s) == 100ms);
}
Socket idle_socket(Socket& peer) {
    int fds[2]; CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    peer = Socket(fds[1]); return Socket(fds[0]);
}
void pool_generation_ownership() {
    Metrics metrics({{"127.0.0.1", 1}}, true);
    HttpPool pool(1, 2, 1000, metrics);
    Socket peer;
    pool.invalidate(0, 1);
    pool.release(0, 1, idle_socket(peer));
    CHECK(metrics.http_backend(0).idle.value() == 1);
    pool.invalidate(0, 2);
    CHECK(metrics.http_backend(0).idle.value() == 0);
    char byte; CHECK(recv(peer.get(), &byte, 1, 0) == 0);
    pool.release(0, 1, idle_socket(peer)); // A late old worker cannot refill the new pool.
    CHECK(metrics.http_backend(0).idle.value() == 0);
    pool.release(0, 2, idle_socket(peer));
    CHECK(!pool.acquire(0, 1));
    pool.invalidate(0, 1); // A late invalidation cannot move the epoch backward.
    CHECK(metrics.http_backend(0).idle.value() == 1);
    CHECK(static_cast<bool>(pool.acquire(0, 2)));
    CHECK(metrics.http_backend(0).idle.value() == 0);
}
void invalid_configuration() {
    for (int kind = 0; kind < 4; ++kind) {
        auto config = settings();
        if (kind == 0) config.passive_failure_threshold = 0;
        if (kind == 1) config.eject_backoff_ms = 0;
        if (kind == 2) config.eject_max_backoff_ms = 99;
        if (kind == 3) config.eject_max_backoff_ms = 3600001;
        bool threw = false;
        try { BackendHealth state(config); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw);
    }
}
}
int main() {
    try {
        transitions_and_stale_completions(); capped_backoff_and_application_reset(); pool_generation_ownership(); invalid_configuration();
        std::puts("Backend ejection/backoff, stale-generation, recovery, and pool-ownership tests passed.");
        return 0;
    } catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
}
