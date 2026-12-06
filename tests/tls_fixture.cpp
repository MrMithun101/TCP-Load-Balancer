#include "tls.h"
#include "network.h"
#include <chrono>
#include <iostream>
#include <openssl/err.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>

namespace {
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
bool retry(SSL* ssl, int code) {
    int error = SSL_get_error(ssl, code);
    require(error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE, "unexpected client TLS failure");
    return true;
}
void exercise(const char* cert, const char* key, int version) {
    Config config; config.tls_cert = cert; config.tls_key = key;
    TlsContext context(config);
    int fds[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair failed");
    Socket server_fd(fds[0]), client_fd(fds[1]);
    int size = 1024;
    require(setsockopt(server_fd.get(), SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0, "send buffer setup failed");
    nonblocking(server_fd.get()); nonblocking(client_fd.get());
    TlsStream server(context.get(), server_fd.get());
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> client_context(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    require(client_context != nullptr, "client context failed");
    require(SSL_CTX_set_min_proto_version(client_context.get(), version) == 1 &&
            SSL_CTX_set_max_proto_version(client_context.get(), version) == 1, "version setup failed");
    std::unique_ptr<SSL, decltype(&SSL_free)> client(SSL_new(client_context.get()), SSL_free);
    require(client && SSL_set_fd(client.get(), client_fd.get()) == 1, "client stream setup failed");
    SSL_set_connect_state(client.get());
    bool accepted = false, connected = false, handshake_read = false, handshake_write = false;
    auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while (!accepted || !connected) {
        require(std::chrono::steady_clock::now() < deadline, "handshake did not progress");
        if (!accepted) {
            auto value = server.handshake();
            accepted = value.status == TlsStatus::Done;
            require(accepted || value.status == TlsStatus::Want, "server handshake failed");
            handshake_read |= value.interest == POLLIN;
            handshake_write |= value.interest == POLLOUT;
        }
        if (!connected) {
            ERR_clear_error();
            int code = SSL_connect(client.get());
            connected = code == 1;
            if (!connected) retry(client.get(), code);
        }
    }
    require(handshake_read && handshake_write, "small socket buffers must exercise both handshake WANT directions");
    char received[16384];
    // An initial WANT_READ retains the read buffer; plaintext remaining inside SSL needs no new fd event.
    require(server.read(received, 1).status == TlsStatus::Want, "expected initial read WANT_READ");
    const std::string input = "buffered TLS plaintext";
    size_t sent = 0;
    ERR_clear_error();
    require(SSL_write_ex(client.get(), input.data(), input.size(), &sent) == 1 && sent == input.size(), "client write failed");
    auto first = server.read(received, sizeof(received));
    require(first.status == TlsStatus::Done && first.size == 1 && server.pending(), "buffered read not exposed");
    std::string observed(received, first.size);
    while (observed.size() < input.size()) {
        auto value = server.read(received, sizeof(received));
        require(value.status == TlsStatus::Done, "buffered plaintext read failed");
        observed.append(received, value.size);
    }
    require(observed == input, "client plaintext changed");
    std::string output(262144, 'x'), actual;
    size_t offset = 0;
    bool write_wait = false;
    while (offset < output.size() || actual.size() < output.size()) {
        require(std::chrono::steady_clock::now() < deadline, "backpressure did not progress");
        // Fill the tiny socket before reading to deterministically force SSL_write WANT_WRITE.
        while (offset < output.size()) {
            auto value = server.write(output.data()+offset, output.size()-offset);
            if (value.status == TlsStatus::Want) { write_wait = true; break; }
            require(value.status == TlsStatus::Done, "server write failed");
            offset += value.size;
        }
        ERR_clear_error();
        size_t count = 0;
        int code = SSL_read_ex(client.get(), received, sizeof(received), &count);
        if (code == 1) actual.append(received, count); else retry(client.get(), code);
    }
    require(write_wait && actual == output, "retry bytes changed under backpressure");
    auto closed = server.close_write();
    require(closed.status == TlsStatus::Done, "close_notify send failed");
    ERR_clear_error();
    size_t count = 0;
    int code = SSL_read_ex(client.get(), received, sizeof(received), &count);
    require(code == 0 && SSL_get_error(client.get(), code) == SSL_ERROR_ZERO_RETURN, "missing clean close_notify");
    ERR_clear_error();
    require(SSL_shutdown(client.get()) == 1, "client close_notify failed");
    require(server.read(received, sizeof(received)).status == TlsStatus::Eof, "peer close_notify not recognized");
}
}
int main(int argc, char** argv) {
    try {
        require(argc == 3, "expected chain and key paths");
        exercise(argv[1], argv[2], TLS1_2_VERSION);
        exercise(argv[1], argv[2], TLS1_3_VERSION);
        std::cout << "TLS 1.2/1.3 WANT_READ/WANT_WRITE, buffered plaintext, retry integrity, and close_notify checks passed.\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
