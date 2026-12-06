#include "health_probe.h"
#include "http_io.h"
#include "http_parser.h"
#include <algorithm>

bool http_health_probe(const Config& config, const Endpoint& endpoint, const sockaddr_in& address,
                       const std::atomic<bool>& stopping, Socket (*connector)(const sockaddr_in&, int)) {
    auto deadline = HttpClock::now() + std::chrono::milliseconds(config.health_timeout_ms);
    Socket socket = connector(address, std::min(config.connect_timeout_ms, config.health_timeout_ms));
    if (!socket) return false;
    HttpIO io(socket.get(), stopping);
    Counter probe_bytes; // Probe bytes are deliberately excluded from application traffic counters.
    try {
        std::string host = config.http_health_host.empty() ? endpoint.label() : config.http_health_host;
        io.write("GET " + config.http_health_path + " HTTP/1.1\r\nHost: " + host +
                 "\r\nConnection: close\r\n\r\n", deadline, probe_bytes);
        HttpParser parser(HttpParser::Kind::Response, 8192, 4096);
        std::string pending;
        unsigned informational = 0;
        while (true) {
            if (pending.empty()) {
                char bytes[4096];
                try { pending.assign(bytes, io.read(bytes, sizeof(bytes), deadline)); }
                catch (const IoError& error) {
                    if (error.status != IoStatus::Eof) throw;
                    parser.eof();
                }
            }
            if (!parser.complete()) pending.erase(0, parser.feed(pending));
            if (!parser.complete()) continue;
            auto response = parser.take();
            if (response.status >= 200) return pending.empty() && response.status < 300;
            if (++informational > 8) return false;
            parser = HttpParser(HttpParser::Kind::Response, 8192, 4096);
        }
    } catch (const IoError&) { return false; }
    catch (const HttpError&) { return false; }
}
