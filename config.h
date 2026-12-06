#pragma once
#include <cstddef>
#include <string>
#include <vector>
struct Endpoint {
    std::string host;
    int port;
    std::string label() const { return host + ":" + std::to_string(port); }
};
struct HttpRoute {
    std::string host, prefix;
    std::vector<size_t> backends;
};
struct Config {
    int port = 8080, metrics_port = 9090;
    std::string bind = "127.0.0.1", metrics_bind = "127.0.0.1", strategy = "round-robin";
    int workers = 32, max_queue = 128, connect_timeout_ms = 250;
    int idle_timeout_ms = 30000, health_interval_ms = 1000;
    int health_timeout_ms = 1000, passive_failure_threshold = 1;
    int eject_backoff_ms = 250, eject_max_backoff_ms = 30000;
    std::string http_health_path = "/healthz", http_health_host;
    std::string mode = "l4";
    std::string tls_cert, tls_key; // Both paths enable client-side TLS; loaded once before workers start.
    int tls_handshake_timeout_ms = 5000, tls_shutdown_timeout_ms = 1000;
    int http_header_timeout_ms = 5000, http_request_timeout_ms = 10000;
    int http_backend_timeout_ms = 5000, http_write_timeout_ms = 5000;
    size_t http_max_header_bytes = 16384, http_max_body_bytes = 1048576;
    size_t http_max_response_bytes = 4194304, http_pool_size = 8;
    int http_pool_idle_ms = 5000;
    double http_rate_limit_rps = 0; // Zero disables HTTP request admission limiting.
    size_t http_rate_limit_burst = 100, http_rate_limit_max_ips = 4096;
    int http_rate_limit_idle_ms = 60000;
    std::vector<HttpRoute> routes;
    std::vector<Endpoint> backends = {
        {"127.0.0.1", 9091}, {"127.0.0.1", 9092}, {"127.0.0.1", 9093}};
};
