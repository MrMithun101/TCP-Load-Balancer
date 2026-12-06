#pragma once
#include "config.h"
#include "metrics.h"
#include "network.h"
#include "http_proxy.h"
#include <atomic>
#include <csignal>
#include <mutex>
#include <vector>

extern volatile std::sig_atomic_t stop_requested;

class Listener {
public:
    using Connector = Socket (*)(const sockaddr_in&, int);
    explicit Listener(Config config, Connector connector = connect_socket, Connector probe = connect_socket);
    void run();
private:
    struct Backend {
        sockaddr_in address;
        BackendHealth health;
        uint64_t active = 0;
    };
    struct HttpSession;
    void serve(int client);
    std::unique_ptr<TlsStream> handshake(int client);
    void close_tls(int client, TlsStream* tls) noexcept;
    void check_health();
    std::string metrics();
    bool ready();
    void release_backend(size_t index) noexcept;
    BackendLease reserve_http(const std::vector<size_t>& candidates);
    Socket open_http(size_t index, int timeout);
    void report_backend(BackendLease lease, bool success);
    void background_failed(const char* service, const char* message) noexcept;
    Config config_;
    TlsContext tls_context_; // Loaded before listeners; immutable SSL_CTX is shared by worker-local SSL objects.
    Socket server_, metrics_server_;
    std::vector<Backend> backends_;
    // Serializes backend selection/reservation and health transitions, never socket I/O or formatting.
    std::mutex mutex_;
    size_t cursor_ = 0;
    // Independent stop bit; thread joins, rather than this flag, protect object lifetime.
    std::atomic<bool> stopping_{false};
    // Records background failure across threads so main can return an error after joining services.
    std::atomic<bool> background_failed_{false};
    Metrics metrics_;
    Connector connector_, probe_; // Startup-only dependency injection permits real error-path tests.
    std::unique_ptr<HttpProxy> http_; // HTTP pooling is never used by the opaque L4 path.
};
