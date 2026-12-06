#include "network.h"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <chrono>
#include <algorithm>
sockaddr_in resolve(const Endpoint& endpoint) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    int error = getaddrinfo(endpoint.host.c_str(), std::to_string(endpoint.port).c_str(), &hints, &result);
    if (error) throw std::runtime_error("resolve " + endpoint.label() + ": " + gai_strerror(error));
    sockaddr_in address = *reinterpret_cast<sockaddr_in*>(result->ai_addr);
    freeaddrinfo(result);
    return address;
}
void nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        throw std::runtime_error("fcntl: " + std::string(strerror(errno)));
}
Socket listen_socket(const std::string& host, int port) {
    Socket fd(socket(AF_INET, SOCK_STREAM, 0));
    if (!fd) throw std::runtime_error("socket failed");
    int one = 1;
    setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    auto address = resolve({host, port});
    if (bind(fd.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 || listen(fd.get(), 512) < 0)
        throw std::runtime_error("listen " + host + ":" + std::to_string(port) + ": " + strerror(errno));
    nonblocking(fd.get());
    return fd;
}
Socket connect_socket(const sockaddr_in& address, int timeout_ms) {
    Socket fd(socket(AF_INET, SOCK_STREAM, 0));
    if (!fd) return Socket{};
    nonblocking(fd.get());
    int result = connect(fd.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    if (result == 0) return fd;
    auto failed = [&](int error) { fd = Socket{}; errno = error; return Socket{}; };
    if (errno != EINPROGRESS) return failed(errno);
    pollfd pending{fd.get(), POLLOUT, 0};
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
        if (remaining <= 0) return failed(ETIMEDOUT);
        int ready = poll(&pending, 1, static_cast<int>(std::min<int64_t>(remaining, timeout_ms)));
        if (ready > 0) break;
        if (!ready) return failed(ETIMEDOUT);
        if (errno != EINTR) return failed(errno);
    }
    int error = 0;
    socklen_t size = sizeof(error);
    if (getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &error, &size) < 0) return failed(errno);
    if (error) return failed(error);
    return fd;
}
