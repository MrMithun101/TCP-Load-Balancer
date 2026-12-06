#include "listener.h"
#include "http_parser.h"
#include <cmath>
#include <algorithm>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
namespace {
void stop(int) { stop_requested = 1; }
int number(const std::string& text, int minimum, int maximum) {
    size_t end = 0;
    int value = std::stoi(text, &end);
    if (end != text.size() || value < minimum || value > maximum) throw std::runtime_error("invalid numeric value: " + text);
    return value;
}
double request_rate(const std::string& text) {
    size_t end = 0;
    double value = std::stod(text, &end);
    if (end != text.size() || !std::isfinite(value) || value < 0 || value > 1000000 || (value > 0 && value < .001))
        throw std::runtime_error("HTTP rate must be 0 (disabled) or 0.001 to 1000000 requests/second");
    return value;
}
void usage() {
    std::cout << "Usage: proxy [round-robin|least-conn] [options]\n"
        "  --bind ADDRESS            Client listener (127.0.0.1)\n"
        "  --port PORT               Client port (8080)\n"
        "  --metrics-bind ADDRESS    Metrics listener (127.0.0.1)\n"
        "  --metrics-port PORT       Metrics/health port (9090)\n"
        "  --backends HOST:PORT,...  IPv4 or DNS; resolved at startup\n"
        "  --strategy NAME           round-robin or least-conn\n"
        "  --workers N               L4 stream / HTTP job worker limit (32)\n"
        "  --max-queue N             Task queue; HTTP client cap is N + workers (128)\n"
        "  --connect-timeout-ms N    Per-backend connect deadline (250)\n"
        "  --idle-timeout-ms N       Inactivity limit (30000)\n"
        "  --health-interval-ms N    Delay between probe sweeps (1000)\n";
    std::cout << "  --mode l4|http            Protocol mode (l4)\n"
        "  --tls-cert PATH          PEM certificate chain; requires --tls-key\n"
        "  --tls-key PATH           Unencrypted PEM private key; enables client TLS\n"
        "  --tls-handshake-timeout-ms N  Absolute handshake deadline (5000)\n"
        "  --tls-shutdown-timeout-ms N   close_notify write deadline (1000)\n"
        "  --health-timeout-ms N     Total HTTP probe deadline (1000)\n"
        "  --http-health-path PATH   HTTP probe request target (/healthz)\n"
        "  --http-health-host HOST   Probe Host header (backend host:port)\n"
        "  --passive-failure-threshold N  Consecutive backend failures before ejection (1)\n"
        "  --eject-backoff-ms N      Initial ejection cooldown (250)\n"
        "  --eject-max-backoff-ms N  Maximum exponential cooldown (30000)\n"
        "  --route HOST,PREFIX,I,... Repeatable HTTP route to zero-based backend indices\n"
        "  --http-header-timeout-ms N   Absolute header deadline after first bytes (5000)\n"
        "  --http-request-timeout-ms N  Total request read deadline (10000)\n"
        "  --http-backend-timeout-ms N  Total upstream exchange deadline (5000)\n"
        "  --http-write-timeout-ms N    Final client write deadline (5000)\n"
        "  --http-max-header-bytes N    Header and chunk-metadata limit (16384)\n"
        "  --http-max-body-bytes N      Decoded client body limit (1048576)\n"
        "  --http-max-response-bytes N  Decoded upstream body limit (4194304)\n"
        "  --http-pool-size N           Maximum idle sockets per backend; 0 disables (8)\n"
        "  --http-pool-idle-ms N        Idle socket reuse TTL (5000)\n"
        "  --http-rate-limit-rps N      Per-peer requests/second; 0 disables (0)\n"
        "  --http-rate-limit-burst N    Initial and maximum whole tokens (100)\n"
        "  --http-rate-limit-max-ips N  Total stored IP cap across shards (4096)\n"
        "  --http-rate-limit-idle-ms N  Idle eviction floor; at least full refill (60000)\n";
}
}
int main(int argc, char* argv[]) {
    try {
        Config config;
        for (int i = 1; i < argc; ++i) {
            std::string key = argv[i];
            if (key == "--help" || key == "-h") { usage(); return 0; }
            if (key == "round-robin" || key == "least-conn") { config.strategy = key; continue; }
            if (i + 1 == argc) throw std::runtime_error("missing value for " + key);
            std::string value = argv[++i];
            if (key == "--bind") config.bind = value;
            else if (key == "--port") config.port = number(value, 1, 65535);
            else if (key == "--metrics-bind") config.metrics_bind = value;
            else if (key == "--metrics-port") config.metrics_port = number(value, 1, 65535);
            else if (key == "--strategy") config.strategy = value;
            else if (key == "--workers") config.workers = number(value, 1, 4096);
            else if (key == "--max-queue") config.max_queue = number(value, 1, 100000);
            else if (key == "--connect-timeout-ms") config.connect_timeout_ms = number(value, 1, 60000);
            else if (key == "--idle-timeout-ms") config.idle_timeout_ms = number(value, 1, 3600000);
            else if (key == "--health-interval-ms") config.health_interval_ms = number(value, 50, 60000);
            else if (key == "--health-timeout-ms") config.health_timeout_ms = number(value, 1, 60000);
            else if (key == "--passive-failure-threshold") config.passive_failure_threshold = number(value, 1, 1000);
            else if (key == "--eject-backoff-ms") config.eject_backoff_ms = number(value, 1, 3600000);
            else if (key == "--eject-max-backoff-ms") config.eject_max_backoff_ms = number(value, 1, 3600000);
            else if (key == "--http-health-path") {
                if (value.empty() || value.front() != '/' || value.find('#') != std::string::npos ||
                    !std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 33 && c <= 126; }))
                    throw std::runtime_error("invalid HTTP health path");
                config.http_health_path = value;
            }
            else if (key == "--http-health-host") { http_host(value); config.http_health_host = value; }
            else if (key == "--mode") config.mode = value;
            else if (key == "--tls-cert") config.tls_cert = value;
            else if (key == "--tls-key") config.tls_key = value;
            else if (key == "--tls-handshake-timeout-ms") config.tls_handshake_timeout_ms = number(value, 1, 60000);
            else if (key == "--tls-shutdown-timeout-ms") config.tls_shutdown_timeout_ms = number(value, 1, 60000);
            else if (key == "--http-header-timeout-ms") config.http_header_timeout_ms = number(value, 1, 3600000);
            else if (key == "--http-request-timeout-ms") config.http_request_timeout_ms = number(value, 1, 3600000);
            else if (key == "--http-backend-timeout-ms") config.http_backend_timeout_ms = number(value, 1, 3600000);
            else if (key == "--http-write-timeout-ms") config.http_write_timeout_ms = number(value, 1, 3600000);
            else if (key == "--http-max-header-bytes") config.http_max_header_bytes = static_cast<size_t>(number(value, 128, 1048576));
            else if (key == "--http-max-body-bytes") config.http_max_body_bytes = static_cast<size_t>(number(value, 0, 33554432));
            else if (key == "--http-max-response-bytes") config.http_max_response_bytes = static_cast<size_t>(number(value, 0, 33554432));
            else if (key == "--http-pool-size") config.http_pool_size = static_cast<size_t>(number(value, 0, 1024));
            else if (key == "--http-pool-idle-ms") config.http_pool_idle_ms = number(value, 1, 3600000);
            else if (key == "--http-rate-limit-rps") config.http_rate_limit_rps = request_rate(value);
            else if (key == "--http-rate-limit-burst") config.http_rate_limit_burst = static_cast<size_t>(number(value, 1, 1000000));
            else if (key == "--http-rate-limit-max-ips") config.http_rate_limit_max_ips = static_cast<size_t>(number(value, 1, 1000000));
            else if (key == "--http-rate-limit-idle-ms") config.http_rate_limit_idle_ms = number(value, 1, 3600000);
            else if (key == "--route") {
                auto first = value.find(','), second = first == std::string::npos ? first : value.find(',', first+1);
                if (first == std::string::npos || second == std::string::npos) throw std::runtime_error("route expects HOST,PREFIX,INDEX,...");
                HttpRoute route;
                route.host = value.substr(0, first);
                if (route.host != "*") route.host = http_host(route.host);
                route.prefix = value.substr(first+1, second-first-1);
                if (route.prefix.empty() || route.prefix.front() != '/' || route.prefix.find_first_of("?# \t\r\n") != std::string::npos)
                    throw std::runtime_error("invalid route prefix");
                std::istringstream indices(value.substr(second+1));
                std::string item;
                if (value.back() == ',') throw std::runtime_error("empty route backend");
                std::set<size_t> seen;
                while (std::getline(indices, item, ',')) {
                    size_t index = static_cast<size_t>(number(item, 0, 127));
                    if (!seen.insert(index).second) throw std::runtime_error("duplicate route backend");
                    route.backends.push_back(index);
                }
                if (route.backends.empty()) throw std::runtime_error("route requires backends");
                for (const auto& old : config.routes)
                    if (old.host == route.host && old.prefix == route.prefix) throw std::runtime_error("duplicate HTTP route");
                config.routes.push_back(std::move(route));
            }
            else if (key == "--backends") {
                config.backends.clear(); std::istringstream list(value); std::string item; std::set<std::string> seen;
                if (value.empty() || value.back() == ',') throw std::runtime_error("empty backend");
                while (std::getline(list, item, ',')) {
                    auto colon = item.find(':');
                    if (colon == std::string::npos || colon == 0 || item.find(':', colon+1) != std::string::npos)
                        throw std::runtime_error("expected IPv4/DNS HOST:PORT: " + item);
                    if (!seen.insert(item).second) throw std::runtime_error("duplicate backend: " + item);
                    config.backends.push_back({item.substr(0, colon), number(item.substr(colon+1), 1, 65535)});
                }
            } else throw std::runtime_error("unknown option: " + key);
        }
        if (config.strategy != "round-robin" && config.strategy != "least-conn") throw std::runtime_error("strategy must be round-robin or least-conn");
        if (config.backends.empty() || config.backends.size() > 128) throw std::runtime_error("expected 1 to 128 backends");
        if (config.eject_max_backoff_ms < config.eject_backoff_ms) throw std::runtime_error("maximum ejection backoff must be at least initial backoff");
        if (config.mode != "l4" && config.mode != "http") throw std::runtime_error("mode must be l4 or http");
        if (config.mode != "http" && config.http_rate_limit_rps > 0)
            throw std::runtime_error("HTTP request rate limiting requires --mode http");
        for (const auto& route : config.routes)
            for (size_t index : route.backends)
                if (index >= config.backends.size()) throw std::runtime_error("route backend index out of range");
        std::signal(SIGPIPE, SIG_IGN); std::signal(SIGINT, stop); std::signal(SIGTERM, stop);
        Listener listener(std::move(config)); listener.run();
        return 0;
    } catch (const std::exception& e) { std::cerr << "error: " << e.what() << '\n'; return 1; }
}
