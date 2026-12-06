#pragma once
#include "config.h"
#include <array>
#include <cstddef>
#include <memory>
#include <openssl/ssl.h>
#include <poll.h>

class TlsContext {
public:
    explicit TlsContext(const Config& config);
    SSL_CTX* get() const { return context_.get(); }
private:
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context_{nullptr, SSL_CTX_free};
};

enum class TlsStatus { Done, Want, Eof, Error };
struct TlsResult {
    TlsStatus status;
    size_t size = 0;
    short interest = 0;
};

// An SSL object and its retry buffers have exclusive session ownership; dispatch never permits concurrent SSL calls.
class TlsStream {
public:
    TlsStream(SSL_CTX* context, int fd);
    TlsResult handshake();
    TlsResult read(char* data, size_t size);
    TlsResult write(const char* data, size_t size);
    TlsResult close_write();
    bool pending() const { return SSL_pending(ssl_.get()) > 0; }
    bool buffered() const { return SSL_has_pending(ssl_.get()) == 1; }
    bool writing() const { return write_size_ != 0; }
    short read_interest() const { return read_interest_; }
    short write_interest() const { return write_interest_; }
    bool failed() const { return failed_; }
private:
    TlsResult result(int code);
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl_{nullptr, SSL_free};
    std::array<char, 16384> read_buffer_{}, write_buffer_{};
    size_t read_size_ = 0, write_size_ = 0;
    short read_interest_ = POLLIN, write_interest_ = POLLOUT;
    bool failed_ = false;
};
