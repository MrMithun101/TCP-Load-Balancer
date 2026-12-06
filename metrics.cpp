#include "metrics.h"
#include <algorithm>
#include <iomanip>
#include <locale>
#include <sstream>

namespace {
constexpr std::array<const char*, static_cast<size_t>(SessionStatus::Count)> statuses{
    "completed", "error", "idle_timeout", "shutdown", "no_backend", "internal_error"};

std::string escape_label(const std::string& input) {
    std::string output;
    for (char c : input) {
        if (c == '\\' || c == '"') output += '\\';
        if (c == '\n') output += "\\n"; else output += c;
    }
    return output;
}

void family(std::ostream& out, const char* name, const char* type, const char* help) {
    out << "# HELP " << name << ' ' << help << "\n# TYPE " << name << ' ' << type << '\n';
}
}

void Histogram::observe(std::chrono::steady_clock::duration elapsed) noexcept {
    auto ns = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
    size_t bin = static_cast<size_t>(std::lower_bound(bounds_ns_.begin()+static_cast<std::ptrdiff_t>(first_bound_), bounds_ns_.end(), ns) - bounds_ns_.begin());
    sum_ns_.add(static_cast<uint64_t>(ns));
    bins_[bin].add();
}

void Histogram::write(std::ostream& out, const char* name, const char* help) const {
    family(out, name, "histogram", help);
    uint64_t cumulative = 0;
    for (size_t i = first_bound_; i < bounds_ns_.size(); ++i) {
        cumulative += bins_[i].value();
        out << name << "_bucket{le=\"" << static_cast<double>(bounds_ns_[i]) / 1e9 << "\"} " << cumulative << '\n';
    }
    cumulative += bins_.back().value();
    out << name << "_bucket{le=\"+Inf\"} " << cumulative << '\n'
        << name << "_count " << cumulative << '\n'
        << name << "_sum " << static_cast<double>(sum_ns_.value()) / 1e9 << '\n';
}

Metrics::Metrics(const std::vector<Endpoint>& endpoints, bool http_enabled, bool tls_enabled, bool rate_limit_enabled)
    : tls_enabled_(tls_enabled), rate_limit_enabled_(rate_limit_enabled) {
    for (const auto& endpoint : endpoints) labels_.push_back(escape_label(endpoint.label()));
    labels_.push_back("none");
    for (size_t i = 0; i < labels_.size(); ++i) backends_.push_back(std::make_unique<BackendMetrics>());
    if (http_enabled)
        for (size_t i = 0; i < labels_.size(); ++i) http_backends_.push_back(std::make_unique<HttpBackendMetrics>());
}

void Metrics::finish_http(size_t index, int status, std::chrono::steady_clock::duration elapsed, bool delivered) noexcept {
    if (status >= 100 && status <= 599) http_backend(index).requests[static_cast<size_t>(status-100)].add();
    if (!delivered) http_aborted.add();
    http_duration.observe(elapsed);
}

void Metrics::finish(size_t backend_index, SessionStatus status, std::chrono::steady_clock::duration elapsed) noexcept {
    backend(backend_index).sessions[static_cast<size_t>(status)].add();
    session_duration.observe(elapsed);
    if (status == SessionStatus::Error || status == SessionStatus::InternalError) errors.add();
    if (status == SessionStatus::NoBackend) no_backend.add();
    if (status == SessionStatus::IdleTimeout) timeouts.add();
}

std::string Metrics::render(const std::vector<BackendSnapshot>& snapshots) const {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(12);
    auto metric = [&out](const char* name, const char* type, const char* help, auto value) {
        family(out, name, type, help);
        out << name << ' ' << value << '\n';
    };
    metric("tcp_lb_connections_total", "counter", "Accepted client TCP connections, not HTTP requests.", accepted.value());
    metric("tcp_lb_active_connections", "gauge", "Worker sessions including backend connection attempts.", active.value());
    metric("tcp_lb_queued_connections", "gauge", "Accepted clients awaiting dispatch or queue admission.", queued.value());
    metric("tcp_lb_rejected_connections_total", "counter", "Clients rejected because bounded connection or task admission is full.", rejected.value());
    metric("tcp_lb_completed_connections_total", "counter", "Finished admitted client connections including errors and shutdown.", completed.value());
    metric("tcp_lb_proxy_errors_total", "counter", "Worker sessions ending in forwarding or internal errors.", errors.value());
    metric("tcp_lb_no_backend_total", "counter", "Sessions with no eligible reachable backend.", no_backend.value());
    metric("tcp_lb_idle_timeouts_total", "counter", "Sessions closed for forwarding inactivity.", timeouts.value());
    metric("tcp_lb_bytes_upstream_total", "counter", "Payload bytes successfully forwarded to backends, including live sessions.", traffic.upstream.value());
    metric("tcp_lb_bytes_downstream_total", "counter", "Payload bytes successfully forwarded to clients, including live sessions.", traffic.downstream.value());
    metric("tcp_lb_background_errors_total", "counter", "Unexpected admin or health service failures triggering shutdown.", background_errors.value());
    metric("tcp_lb_rate_limited_total", "counter", "No L4 admission limiter; HTTP admission telemetry uses a separate metric family.", 0);
    metric("tcp_lb_uptime_seconds", "gauge", "Seconds since process start.", std::chrono::duration<double>(std::chrono::steady_clock::now()-started_).count());
    family(out, "tcp_lb_backend_up", "gauge", "Routing availability after mode-appropriate health probes and ejection cooldown.");
    family(out, "tcp_lb_backend_active_connections", "gauge", "Reserved and established sessions per backend.");
    family(out, "tcp_lb_backend_connections_total", "counter", "Successful application TCP connects per backend.");
    family(out, "tcp_lb_backend_connect_failures_total", "counter", "Failed application TCP connects per backend.");
    family(out, "tcp_lb_backend_health_check_failures_total", "counter", "Failed active mode-appropriate health probes per backend.");
    family(out, "tcp_lb_backend_ejections_total", "counter", "Backend ejections or failed recovery probes by bounded cause.");
    family(out, "tcp_lb_backend_consecutive_failures", "gauge", "Passive failure streak retained until successful application completion or probe re-admission.");
    family(out, "tcp_lb_backend_backoff_seconds", "gauge", "Remaining ejection cooldown; zero does not imply probe recovery succeeded.");
    for (size_t i = 0; i < snapshots.size(); ++i) {
        const auto& state = snapshots[i];
        const auto& counters = *backends_[i];
        std::string label = "{backend=\"" + labels_[i] + "\"} ";
        out << "tcp_lb_backend_up" << label << state.healthy << '\n'
            << "tcp_lb_backend_active_connections" << label << state.active << '\n'
            << "tcp_lb_backend_connections_total" << label << counters.connections.value() << '\n'
            << "tcp_lb_backend_connect_failures_total" << label << counters.connect_failures.value() << '\n'
            << "tcp_lb_backend_health_check_failures_total" << label << counters.health_failures.value() << '\n'
            << "tcp_lb_backend_consecutive_failures" << label << state.consecutive_failures << '\n'
            << "tcp_lb_backend_backoff_seconds" << label << state.backoff_seconds << '\n'
            << "tcp_lb_backend_ejections_total{backend=\"" << labels_[i] << "\",reason=\"active\"} " << counters.ejections[0].value() << '\n'
            << "tcp_lb_backend_ejections_total{backend=\"" << labels_[i] << "\",reason=\"passive\"} " << counters.ejections[1].value() << '\n';
    }
    family(out, "tcp_lb_sessions_total", "counter", "Finished client transport observations by backend and outcome; status is not an HTTP code.");
    for (size_t i = 0; i < backends_.size(); ++i) {
        for (size_t j = 0; j < statuses.size(); ++j)
            out << "tcp_lb_sessions_total{backend=\"" << labels_[i] << "\",status=\"" << statuses[j]
                << "\"} " << backends_[i]->sessions[j].value() << '\n';
    }
    connect_duration.write(out, "tcp_lb_backend_connect_seconds", "Application TCP connect attempt duration, including failures.");
    session_duration.write(out, "tcp_lb_session_duration_seconds", http_backends_.empty() ?
        "L4 worker session lifetime including connect and forwarding; excludes queue time; not HTTP latency." :
        "Admitted HTTP-mode TCP connection lifetime including queued and parked time; not HTTP request latency.");
    if (tls_enabled_) {
        metric("tls_lb_active_handshakes", "gauge", "Client TLS handshakes in progress in data workers.", tls_active.value());
        family(out, "tls_lb_handshakes_total", "counter", "Client TLS handshake attempts by bounded outcome; not HTTP requests.");
        constexpr std::array<const char*, 4> outcomes{"success", "error", "timeout", "cancelled"};
        for (size_t i = 0; i < outcomes.size(); ++i)
            out << "tls_lb_handshakes_total{status=\"" << outcomes[i] << "\"} " << tls_handshakes[i].value() << '\n';
        tls_handshake_duration.write(out, "tls_lb_handshake_duration_seconds", "Client TLS handshake attempt lifetime including failures and timeouts; excludes queue wait and HTTP processing.");
    }
    if (!http_backends_.empty()) {
        metric("http_lb_parked_connections", "gauge", "HTTP clients parked for first or next request readiness without occupying workers.", http_parked.value());
        metric("http_lb_retries_total", "counter", "Second backend attempts; at most one per client request, including safe pre-write connect fallback.", http_retries.value());
        metric("http_lb_retry_successes_total", "counter", "Second backend attempts yielding a complete status below 500 before client delivery.", http_retry_successes.value());
        family(out, "http_lb_backend_attempts_total", "counter", "Selected application backend attempts including setup or cancellation; excludes health probes.");
        family(out, "http_lb_backend_failures_total", "counter", "Backend transport protocol or 5xx attempt failures; excludes client cancellation and local setup errors.");
        for (size_t i = 0; i < snapshots.size(); ++i) {
            out << "http_lb_backend_attempts_total{backend=\"" << labels_[i] << "\"} " << http_backends_[i]->attempts.value() << '\n'
                << "http_lb_backend_failures_total{backend=\"" << labels_[i] << "\"} " << http_backends_[i]->failures.value() << '\n';
        }
        metric("http_lb_rate_limit_enabled", "gauge", "Whether HTTP per-peer request limiting is configured.", rate_limit_enabled_);
        metric("http_lb_rate_limit_buckets", "gauge", "Stored IP buckets including stale entries awaiting lazy cleanup; bounded by configured capacity.", http_rate_limit_buckets.value());
        metric("http_lb_rate_limit_evictions_total", "counter", "Stale IP buckets removed after safe full-refill idle age.", http_rate_limit_evictions.value());
        family(out, "http_lb_rate_limited_total", "counter", "Proxy-generated 429 decisions by bounded reason; not TCP connection rejection or upstream 429 status.");
        out << "http_lb_rate_limited_total{reason=\"tokens\"} " << http_rate_limited[0].value() << '\n'
            << "http_lb_rate_limited_total{reason=\"capacity\"} " << http_rate_limited[1].value() << '\n';
        metric("http_lb_started_requests_total", "counter", "Requests begun including malformed or aborted input.", http_started.value());
        metric("http_lb_active_requests", "gauge", "HTTP requests being parsed forwarded or delivered.", http_active.value());
        metric("http_lb_aborted_requests_total", "counter", "Begun requests whose final response was not fully written to the client.", http_aborted.value());
        metric("http_lb_log_dropped_total", "counter", "Request log records dropped on contention backpressure or shutdown.", http_log_dropped.value());
        family(out, "http_lb_requests_total", "counter", "Selected final HTTP responses by backend and status code; client delivery can still abort.");
        constexpr std::array<int, 12> common{200, 400, 404, 408, 413, 417, 429, 431, 500, 501, 502, 504};
        for (size_t i = 0; i < http_backends_.size(); ++i) {
            for (int status = 100; status <= 599; ++status) {
                uint64_t value = http_backends_[i]->requests[static_cast<size_t>(status-100)].value();
                if (value || std::find(common.begin(), common.end(), status) != common.end())
                    out << "http_lb_requests_total{backend=\"" << labels_[i] << "\",status=\"" << status << "\"} " << value << '\n';
            }
        }
        family(out, "http_lb_backend_reuses_total", "counter", "Validated idle backend connections leased for another HTTP request.");
        family(out, "http_lb_backend_idle_connections", "gauge", "Cached idle HTTP backend sockets; expiry is checked on acquire.");
        for (size_t i = 0; i < snapshots.size(); ++i) {
            out << "http_lb_backend_reuses_total{backend=\"" << labels_[i] << "\"} " << http_backends_[i]->reuses.value() << '\n'
                << "http_lb_backend_idle_connections{backend=\"" << labels_[i] << "\"} " << http_backends_[i]->idle.value() << '\n';
        }
        http_duration.write(out, "http_lb_request_duration_seconds", "HTTP processing lifetime through final client write or abort; excludes keep-alive idle and preceding pipelined requests.");
    }
    return out.str();
}
