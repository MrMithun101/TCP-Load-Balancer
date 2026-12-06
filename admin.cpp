#include "admin.h"
#include "network.h"
#include <cerrno>
#include <chrono>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t max_clients = 64, max_header = 4096;
struct Client {
    Socket socket;
    std::string request, response;
    size_t sent = 0;
    Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(500);
};
bool transient() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
std::string response(const std::string& status, const std::string& body, const std::string& type = "text/plain") {
    return "HTTP/1.1 " + status + "\r\nContent-Type: " + type + "\r\nConnection: close\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body;
}
}

AdminServer::AdminServer(int listener, const std::atomic<bool>& stopping,
                         std::function<std::string()> metrics, std::function<bool()> ready)
    : listener_(listener), stopping_(stopping), metrics_(std::move(metrics)), ready_(std::move(ready)) {}

void AdminServer::run() {
    std::vector<Client> clients;
    std::vector<pollfd> events;
    clients.reserve(max_clients);
    events.reserve(max_clients + 1);
    while (!stopping_.load(std::memory_order_relaxed)) {
        events.clear();
        events.push_back({clients.size() < max_clients ? listener_ : -1, POLLIN, 0});
        for (const auto& client : clients)
            events.push_back({client.socket.get(), static_cast<short>(client.response.empty() ? POLLIN : POLLOUT), 0});
        if (poll(events.data(), static_cast<nfds_t>(events.size()), 50) < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("admin poll failed");
        }
        // Reverse traversal preserves each poll entry when a finished client is erased.
        for (size_t i = clients.size(); i-- > 0;) {
            auto& client = clients[i];
            short ready = events[i+1].revents;
            bool close_client = Clock::now() >= client.deadline || (ready & (POLLERR | POLLNVAL));
            if (!close_client && client.response.empty() && (ready & (POLLIN | POLLHUP))) {
                char buffer[1024];
                ssize_t n = recv(client.socket.get(), buffer, sizeof(buffer), 0);
                if (n > 0) {
                    client.request.append(buffer, static_cast<size_t>(n));
                    if (client.request.size() > max_header) {
                        client.response = response("431 Request Header Fields Too Large", "header too large\n");
                    } else if (client.request.find("\r\n\r\n") != std::string::npos) {
                        if (client.request.rfind("GET /metrics HTTP/1.", 0) == 0)
                            client.response = response("200 OK", metrics_(), "text/plain; version=0.0.4");
                        else if (client.request.rfind("GET /healthz HTTP/1.", 0) == 0)
                            client.response = response("200 OK", "ok\n");
                        else if (client.request.rfind("GET /readyz HTTP/1.", 0) == 0) {
                            bool available = ready_();
                            client.response = response(available ? "200 OK" : "503 Service Unavailable",
                                                       available ? "ready\n" : "no healthy backends\n");
                        } else client.response = response("404 Not Found", "not found\n");
                    }
                    if (!client.response.empty()) client.deadline = Clock::now() + std::chrono::milliseconds(500);
                } else if (n == 0 || !transient()) close_client = true;
            }
            if (!close_client && !client.response.empty() && (ready & POLLOUT)) {
                ssize_t n = send(client.socket.get(), client.response.data() + client.sent,
                                 client.response.size() - client.sent, 0);
                if (n > 0) client.sent += static_cast<size_t>(n);
                else if (n == 0 || !transient()) close_client = true;
                if (client.sent == client.response.size()) close_client = true;
            }
            if (close_client) clients.erase(clients.begin() + static_cast<std::ptrdiff_t>(i));
        }
        if (events[0].revents & POLLIN) {
            Socket socket(accept(listener_, nullptr, nullptr));
            if (!socket) {
                if (!transient()) throw std::runtime_error("admin accept failed");
                continue;
            }
            nonblocking(socket.get());
            clients.push_back({std::move(socket), {}, {}, 0, Clock::now() + std::chrono::milliseconds(500)});
        }
    }
}
