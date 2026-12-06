// Test-only connectors force exceptions after reservation or inside the health service.
#include "listener.h"
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <stdexcept>
#include <string>

namespace {
void stop(int) { stop_requested = 1; }
Socket throw_once(const sockaddr_in& address, int timeout) {
    // Multiple workers may enter concurrently; exactly one must trigger the test exception.
    static std::atomic<bool> failed{false};
    if (!failed.exchange(true, std::memory_order_relaxed)) throw std::runtime_error("injected connect setup exception");
    return connect_socket(address, timeout);
}
Socket throw_probe(const sockaddr_in&, int) { throw std::runtime_error("injected health exception"); }
Socket timeout_connect(const sockaddr_in&, int) { errno = ETIMEDOUT; return Socket{}; }
}

int main(int argc, char** argv) {
    if (argc != 5) return 2;
    try {
        Config config;
        config.port = std::stoi(argv[2]);
        config.metrics_port = std::stoi(argv[3]);
        config.backends = {{"127.0.0.1", std::stoi(argv[4])}};
        config.strategy = "least-conn";
        config.workers = 2;
        config.health_interval_ms = 50;
        std::string kind = argv[1];
        if (kind == "http-connect" || kind == "http-timeout") config.mode = "http";
        std::signal(SIGPIPE, SIG_IGN);
        std::signal(SIGTERM, stop);
        std::signal(SIGINT, stop);
        Listener listener(config, kind == "connect" || kind == "http-connect" ? throw_once :
                                  kind == "http-timeout" ? timeout_connect : connect_socket,
                          kind == "health" ? throw_probe : connect_socket);
        listener.run();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
    return 0;
}
