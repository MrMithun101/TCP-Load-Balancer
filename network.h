#pragma once
#include "config.h"
#include <netinet/in.h>
#include <unistd.h>
class Socket {
public:
    explicit Socket(int fd = -1) : fd_(fd) {}
    ~Socket() { if (fd_ >= 0) close(fd_); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : fd_(other.release()) {}
    Socket& operator=(Socket&& other) noexcept {
        if (this != &other) { if (fd_ >= 0) close(fd_); fd_ = other.release(); }
        return *this;
    }
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
    int release() { int fd = fd_; fd_ = -1; return fd; }
private:
    int fd_;
};
sockaddr_in resolve(const Endpoint& endpoint);
void nonblocking(int fd);
Socket listen_socket(const std::string& host, int port);
Socket connect_socket(const sockaddr_in& address, int timeout_ms);
