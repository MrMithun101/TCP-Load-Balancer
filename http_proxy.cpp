#include "http_proxy.h"
#include "scope_exit.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <numeric>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

namespace {
struct BackendFailure : std::runtime_error {
    BackendFailure(int code, bool retry) : std::runtime_error("backend connection failed"), status(code), retryable(retry) {}
    int status;
    bool retryable;
};
HttpDeadline after(int ms) { return HttpClock::now() + std::chrono::milliseconds(ms); }
std::string peer_ip(int fd, uint32_t& key) {
    sockaddr_in address{};
    socklen_t size = sizeof(address);
    char text[INET_ADDRSTRLEN]{};
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&address), &size) < 0 || address.sin_family != AF_INET ||
        !inet_ntop(AF_INET, &address.sin_addr, text, sizeof(text))) throw IoError(IoStatus::Error);
    key = address.sin_addr.s_addr;
    return text;
}
std::vector<std::string> nominated(const HttpMessage& message) {
    std::vector<std::string> names;
    for (const auto& header : message.headers) if (header.name == "connection") {
        auto parts = http_tokens(header.value);
        names.insert(names.end(), parts.begin(), parts.end());
    }
    return names;
}
std::string serialize(const HttpMessage& message, bool request, bool head, bool keep_alive,
                      const std::string& id, const std::string& peer = {}) {
    std::string output = request ? message.method + " " + message.target + " HTTP/1.1\r\n" :
        "HTTP/1.1 " + std::to_string(message.status) + " " + message.reason + "\r\n";
    auto removed = nominated(message);
    for (const auto& header : message.headers) {
        if (http_hop_header(header.name) || header.name == "content-length" || header.name == "x-request-id" ||
            (request && (header.name == "x-forwarded-for" || header.name == "expect")) ||
            std::find(removed.begin(), removed.end(), header.name) != removed.end()) continue;
        output += header.name + ": " + header.value + "\r\n";
    }
    output += "x-request-id: " + id + "\r\n";
    if (request) output += "x-forwarded-for: " + peer + "\r\n";
    bool informational = !request && message.status < 200;
    bool bodyless = !request && (head || informational || message.status == 204 || message.status == 304);
    if (bodyless) {
        if (!informational && message.status != 204 && message.has("content-length"))
            output += "content-length: " + message.header("content-length") + "\r\n";
    } else if (message.trailers.empty()) output += "content-length: " + std::to_string(message.body.size()) + "\r\n";
    else {
        output += "transfer-encoding: chunked\r\ntrailer: ";
        for (size_t i = 0; i < message.trailers.size(); ++i) {
            if (i) output += ", ";
            output += message.trailers[i].name;
        }
        output += "\r\n";
    }
    if (!informational) output += keep_alive ? "connection: keep-alive\r\n" : "connection: close\r\n";
    output += "\r\n";
    if (!bodyless) {
        if (message.trailers.empty()) output += message.body;
        else {
            if (!message.body.empty()) {
                std::ostringstream hex;
                hex << std::hex << message.body.size();
                output += hex.str() + "\r\n" + message.body + "\r\n";
            }
            output += "0\r\n";
            for (const auto& trailer : message.trailers) output += trailer.name + ": " + trailer.value + "\r\n";
            output += "\r\n";
        }
    }
    return output;
}
std::string error_response(int status, const std::string& id, bool head, uint64_t retry_after) {
    const char* reason = status == 400 ? "Bad Request" : status == 404 ? "Not Found" : status == 408 ? "Request Timeout" :
        status == 413 ? "Content Too Large" : status == 417 ? "Expectation Failed" :
        status == 429 ? "Too Many Requests" : status == 431 ? "Request Header Fields Too Large" : status == 501 ? "Not Implemented" :
        status == 502 ? "Bad Gateway" : status == 504 ? "Gateway Timeout" : "Internal Server Error";
    std::string body = std::to_string(status) + " " + reason + "\n";
    std::string extra = status == 429 ? "retry-after: " + std::to_string(retry_after) + "\r\ncache-control: no-store\r\n" : "";
    return "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nconnection: close\r\ncontent-type: text/plain\r\nx-request-id: " +
        id + "\r\n" + extra + "content-length: " + std::to_string(body.size()) + "\r\n\r\n" + (head ? "" : body);
}
}

HttpProxy::HttpProxy(const Config& config, Metrics& metrics, const std::atomic<bool>& stopping,
                     Reserve reserve, Release release, Open open, Report report)
    : config_(config), metrics_(metrics), stopping_(stopping), reserve_(std::move(reserve)),
      release_(std::move(release)), open_(std::move(open)), report_(std::move(report)), limiter_(config, metrics),
      pool_(config.backends.size(), config.http_pool_size, config.http_pool_idle_ms, metrics), log_(metrics.http_log_dropped) {
    defaults_.resize(config.backends.size());
    std::iota(defaults_.begin(), defaults_.end(), 0);
    for (const auto& backend : config.backends) labels_.push_back(backend.label());
    labels_.push_back("none");
    id_prefix_ = std::to_string(HttpClock::now().time_since_epoch().count()) + "-" + std::to_string(getpid()) + "-";
}
std::string HttpProxy::next_id() { return id_prefix_ + std::to_string(id_sequence_.fetch_add(1, std::memory_order_relaxed)); }

const std::vector<size_t>& HttpProxy::route(const HttpMessage& request) const {
    if (config_.routes.empty()) return defaults_;
    auto host = http_host(request.header("host"));
    auto path = request.target.substr(0, request.target.find('?'));
    const HttpRoute* best = nullptr;
    for (const auto& rule : config_.routes) {
        if ((rule.host != "*" && rule.host != host) || path.compare(0, rule.prefix.size(), rule.prefix) != 0) continue;
        if (!best || (best->host == "*" && rule.host != "*") ||
            (best->host == rule.host && rule.prefix.size() > best->prefix.size())) best = &rule;
    }
    if (!best) throw HttpError(404, "no configured HTTP route");
    return best->backends;
}

HttpMessage HttpProxy::read_request(HttpIO& client, std::string& pending, Progress& progress, uint32_t peer) {
    HttpParser parser(HttpParser::Kind::Request, config_.http_max_header_bytes, config_.http_max_body_bytes);
    auto deadline = after(config_.idle_timeout_ms);
    bool continued = false;
    bool admitted = !limiter_.enabled();
    while (true) {
        if (pending.empty()) {
            char bytes[16384];
            try { pending.assign(bytes, client.read(bytes, sizeof(bytes), deadline)); }
            catch (const IoError& error) {
                if (error.status == IoStatus::Stopped || !progress.seen) throw;
                throw HttpError(error.status == IoStatus::Timeout ? 408 : 400, "incomplete client request");
            }
        }
        if (!progress.seen) {
            progress.seen = true;
            progress.started = HttpClock::now();
            progress.id = next_id();
            metrics_.http_started.add(); metrics_.http_active.add();
        }
        size_t used;
        try { used = parser.feed(pending, !admitted); }
        catch (...) { progress.head = parser.message().method == "HEAD"; throw; }
        progress.head = parser.message().method == "HEAD";
        pending.erase(0, used);
        if (parser.headers_complete() && !admitted) {
            if (parser.message().has("x-request-id")) progress.id = parser.message().header("x-request-id");
            auto decision = limiter_.allow(peer);
            if (!decision.allowed) {
                progress.retry_after = decision.retry_after;
                throw HttpError(429, "HTTP peer admission limit");
            }
            admitted = true;
        }
        if (parser.complete()) {
            auto request = parser.take();
            if (request.has("x-request-id")) progress.id = request.header("x-request-id");
            return request;
        }
        if (parser.headers_complete() && !continued && parser.message().has("expect")) {
            client.write("HTTP/1.1 100 Continue\r\n\r\n", after(config_.http_write_timeout_ms), metrics_.traffic.downstream);
            continued = true;
        }
        deadline = progress.started + std::chrono::milliseconds(config_.http_request_timeout_ms);
        if (!parser.headers_complete()) deadline = std::min(deadline, progress.started + std::chrono::milliseconds(config_.http_header_timeout_ms));
    }
}

HttpProxy::Reply HttpProxy::read_response(HttpIO& backend, const HttpMessage& request, HttpDeadline deadline) {
    Reply reply;
    HttpParser parser(HttpParser::Kind::Response, config_.http_max_header_bytes,
                      config_.http_max_response_bytes, request.method == "HEAD");
    std::string pending;
    size_t informational = 0;
    while (true) {
        if (pending.empty()) {
            char bytes[16384];
            try { pending.assign(bytes, backend.read(bytes, sizeof(bytes), deadline)); }
            catch (const IoError& error) {
                if (error.status != IoStatus::Eof) throw;
                try { parser.eof(); }
                catch (const HttpError&) { throw BackendFailure(502, true); }
            }
        }
        if (!parser.complete()) pending.erase(0, parser.feed(pending));
        if (!parser.complete()) continue;
        auto message = parser.take();
        if (message.status >= 200) {
            if (!pending.empty()) throw HttpError(502, "bytes after final upstream response");
            if (message.status == 205 && !message.body.empty()) throw HttpError(502, "content on 205 response");
            reply.final = std::move(message);
            return reply;
        }
        if (++informational > 8) throw HttpError(502, "too many informational responses");
        // The proxy handles Expect itself. Preserve other informational responses before the final response.
        if (message.status != 100) reply.informational.push_back(std::move(message));
        parser = HttpParser(HttpParser::Kind::Response, config_.http_max_header_bytes,
                            config_.http_max_response_bytes, request.method == "HEAD");
    }
}

HttpProxy::Reply HttpProxy::forward(const HttpMessage& request, const std::string& peer, Progress& progress) {
    std::vector<size_t> candidates = route(request);
    auto deadline = after(config_.http_backend_timeout_ms);
    // Serialize once: a replay keeps the exact request ID, forwarding headers, and buffered request bytes.
    auto wire = serialize(request, true, false, true, progress.id, peer);
    bool replayable = (request.method == "GET" || request.method == "HEAD") && request.body.empty() && request.trailers.empty();
    int unavailable = 502;
    for (unsigned attempt = 0; attempt < 2 && !candidates.empty(); ++attempt) {
        if (HttpClock::now() >= deadline) throw HttpError(504, "backend deadline exceeded");
        auto lease = reserve_(candidates);
        size_t index = lease.index;
        if (index == config_.backends.size()) break;
        auto reservation = on_scope_exit([&] { release_(index); });
        if (progress.attempts++) metrics_.http_retries.add();
        metrics_.http_backend(index).attempts.add();
        progress.backend = index;
        candidates.erase(std::remove(candidates.begin(), candidates.end(), index), candidates.end());
        bool shareable = !request.has("authorization") && !request.has("proxy-authorization");
        bool write_started = false, retry = false;
        auto failed = [&] { metrics_.http_backend(index).failures.add(); report_(lease, false); };
        try {
            Socket socket = shareable ? pool_.acquire(index, lease.generation) : Socket{};
            if (!socket) {
                auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline-HttpClock::now()).count();
                if (remaining <= 0) throw IoError(IoStatus::Timeout);
                socket = open_(index, static_cast<int>(std::min<int64_t>(config_.connect_timeout_ms, remaining)));
                if (!socket) throw BackendFailure(errno == ETIMEDOUT ? 504 : 502, true);
            }
            HttpIO backend(socket.get(), stopping_);
            write_started = true;
            backend.write(wire, deadline, metrics_.traffic.upstream);
            auto reply = read_response(backend, request, deadline);
            bool healthy = reply.final.status < 500;
            if (!healthy) metrics_.http_backend(index).failures.add();
            report_(lease, healthy);
            if (healthy && shareable && reply.final.keep_alive && !reply.final.close_delimited && !reply.final.has("www-authenticate"))
                pool_.release(index, lease.generation, std::move(socket));
            if (progress.attempts == 2 && healthy) metrics_.http_retry_successes.add();
            return reply;
        } catch (const BackendFailure& error) {
            failed(); unavailable = error.status;
            retry = error.retryable && (!write_started || replayable);
        } catch (const HttpError&) { failed(); throw; }
        catch (const IoError& error) {
            if (error.status == IoStatus::Stopped) throw;
            if (!write_started) throw HttpError(error.status == IoStatus::Timeout ? 504 : 502, "backend local I/O setup failed");
            failed(); unavailable = error.status == IoStatus::Timeout ? 504 : 502;
            retry = error.status != IoStatus::Timeout && replayable;
        } catch (const std::exception&) { throw HttpError(502, "backend setup failed"); }
        if (!retry || stopping_.load(std::memory_order_relaxed)) break;
    }
    if (stopping_.load(std::memory_order_relaxed)) throw IoError(IoStatus::Stopped);
    if (HttpClock::now() >= deadline) unavailable = 504;
    throw HttpError(unavailable, "no reachable eligible HTTP backend");
}

HttpProxy::Connection::Connection(int fd, const std::atomic<bool>& stopping, TlsStream* tls)
    : io(fd, stopping, tls) { peer = peer_ip(fd, peer_key); }

std::optional<SessionStatus> HttpProxy::step(Connection& connection) {
    auto& client = connection.io;
    auto& pending = connection.pending;
    const auto& peer = connection.peer;
    uint32_t peer_key = connection.peer_key;
    if (!stopping_.load(std::memory_order_relaxed)) {
        Progress progress{false, false, false, config_.backends.size(), 0, HttpClock::now(), {}};
        auto record = on_scope_exit([&] {
            if (!progress.seen) return;
            auto elapsed = HttpClock::now()-progress.started;
            metrics_.finish_http(progress.backend, progress.status, elapsed, progress.delivered);
            metrics_.http_active.subtract();
            char line[1024];
            int length = std::snprintf(line, sizeof(line), "event=http_request request_id=%s backend=%s status=%d delivered=%d duration_ms=%.3f attempts=%zu\n",
                         progress.id.c_str(), labels_[progress.backend].c_str(), progress.status, progress.delivered,
                         std::chrono::duration<double, std::milli>(elapsed).count(), progress.attempts);
            // Logging is best-effort; allocation failure must not escape an accounting scope guard.
            try { if (length > 0 && static_cast<size_t>(length) < sizeof(line)) log_.append(std::string(line, static_cast<size_t>(length)));
                  else metrics_.http_log_dropped.add(); }
            catch (...) { metrics_.http_log_dropped.add(); }
        });
        try {
            auto request = read_request(client, pending, progress, peer_key);
            auto reply = forward(request, peer, progress);
            progress.status = reply.final.status;
            auto deadline = after(config_.http_write_timeout_ms);
            for (const auto& interim : reply.informational)
                client.write(serialize(interim, false, true, true, progress.id), deadline, metrics_.traffic.downstream);
            client.write(serialize(reply.final, false, request.method == "HEAD", request.keep_alive, progress.id),
                         deadline, metrics_.traffic.downstream);
            progress.delivered = true;
            if (!request.keep_alive) return SessionStatus::Completed;
            return std::nullopt;
        } catch (const HttpError& error) {
            progress.status = error.status;
            try {
                client.write(error_response(error.status, progress.id, progress.head, progress.retry_after), after(config_.http_write_timeout_ms), metrics_.traffic.downstream);
                progress.delivered = true;
            } catch (const IoError&) { return SessionStatus::Error; }
            return SessionStatus::Completed;
        } catch (const IoError& error) {
            if (error.status == IoStatus::Stopped) return SessionStatus::Shutdown;
            if (error.status == IoStatus::Eof && !progress.seen) return SessionStatus::Completed;
            if (error.status == IoStatus::Timeout && !progress.seen) return SessionStatus::IdleTimeout;
            return SessionStatus::Error;
        }
    }
    return SessionStatus::Shutdown;
}
