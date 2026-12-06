#pragma once
#include <atomic>
#include <cstdint>
struct TrafficCounters;
class TlsStream;
struct ForwardResult {
    uint64_t upstream_bytes = 0, downstream_bytes = 0;
    bool error = false, timed_out = false;
    bool backend_failure = false; // Only backend-side I/O errors feed passive health; client errors do not.
};
class Proxy {
public:
    // The stop bit is shared for cancellation; buffers and socket state remain worker-local.
    static ForwardResult forward(int client, int backend, int idle_timeout_ms,
                                 const std::atomic<bool>& stopping, TrafficCounters& traffic,
                                 TlsStream* tls = nullptr, int shutdown_timeout_ms = 1000);
private:
    static ForwardResult forward_tls(int client, int backend, int idle_timeout_ms,
                                     const std::atomic<bool>& stopping, TrafficCounters& traffic,
                                     TlsStream& tls, int shutdown_timeout_ms);
};
