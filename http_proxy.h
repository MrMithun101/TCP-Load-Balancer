#pragma once
#include "config.h"
#include "http_io.h"
#include "http_log.h"
#include "http_parser.h"
#include "http_pool.h"
#include "rate_limiter.h"
#include "backend_health.h"
#include <atomic>
#include <functional>
#include <optional>

class HttpProxy {
public:
    using Reserve = std::function<BackendLease(const std::vector<size_t>&)>;
    using Release = std::function<void(size_t)>;
    using Open = std::function<Socket(size_t, int)>;
    using Report = std::function<void(BackendLease, bool)>;
    HttpProxy(const Config& config, Metrics& metrics, const std::atomic<bool>& stopping,
              Reserve reserve, Release release, Open open, Report report);
    struct Connection {
        Connection(int fd, const std::atomic<bool>& stopping, TlsStream* tls);
        HttpIO io;
        std::string pending, peer;
        uint32_t peer_key = 0;
    };
    // A null status yields a complete keep-alive exchange back to the dispatcher.
    std::optional<SessionStatus> step(Connection& connection);
    void invalidate_backend(size_t backend, uint64_t generation) noexcept { pool_.invalidate(backend, generation); }
private:
    struct Progress {
        bool seen = false, delivered = false, head = false;
        size_t backend;
        int status = 0;
        HttpDeadline started = HttpClock::now();
        std::string id;
        uint64_t retry_after = 0;
        size_t attempts = 0;
    };
    struct Reply { HttpMessage final; std::vector<HttpMessage> informational; };
    HttpMessage read_request(HttpIO& client, std::string& pending, Progress& progress, uint32_t peer);
    Reply read_response(HttpIO& backend, const HttpMessage& request, HttpDeadline deadline);
    Reply forward(const HttpMessage& request, const std::string& peer, Progress& progress);
    const std::vector<size_t>& route(const HttpMessage& request) const;
    std::string next_id();
    const Config& config_;
    Metrics& metrics_;
    const std::atomic<bool>& stopping_; // Cancellation is shared; Listener joins all workers before destruction.
    Reserve reserve_;
    Release release_;
    Open open_;
    Report report_;
    RateLimiter limiter_; // One bounded shared admission table; it is independent of backend selection.
    HttpPool pool_;
    HttpLog log_;
    std::vector<size_t> defaults_;
    std::vector<std::string> labels_;
    std::string id_prefix_;
    // Concurrent workers need distinct IDs; this sequence publishes no other state.
    std::atomic<uint64_t> id_sequence_{0};
};
