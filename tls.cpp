#include "tls.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <openssl/err.h>
#include <stdexcept>

namespace {
[[noreturn]] void setup_error(const char* message) {
    unsigned long code = ERR_get_error();
    char detail[256]{};
    ERR_error_string_n(code, detail, sizeof(detail));
    throw std::runtime_error(std::string(message) + ": " + detail);
}
int select_http(SSL*, const unsigned char** output, unsigned char* output_size,
                const unsigned char* input, unsigned int input_size, void*) {
    // HTTP mode must never negotiate a protocol its parser does not implement.
    static const unsigned char protocol[] = {8, 'h','t','t','p','/','1','.','1'};
    unsigned char* selected = nullptr;
    if (SSL_select_next_proto(&selected, output_size, protocol, sizeof(protocol), input, input_size) != OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    *output = selected;
    return SSL_TLSEXT_ERR_OK;
}
int no_password(char*, int, int, void*) { return 0; }
}

TlsContext::TlsContext(const Config& config) {
    if (config.tls_cert.empty() != config.tls_key.empty()) throw std::runtime_error("TLS requires both --tls-cert and --tls-key");
    if (config.tls_cert.empty()) return;
    ERR_clear_error();
    context_.reset(SSL_CTX_new(TLS_server_method()));
    if (!context_) setup_error("cannot create TLS context");
    SSL_CTX_set_default_passwd_cb(context_.get(), no_password); // Startup must not prompt for an encrypted key.
    if (SSL_CTX_set_min_proto_version(context_.get(), TLS1_2_VERSION) != 1) setup_error("cannot set TLS minimum version");
    SSL_CTX_set_options(context_.get(), SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    SSL_CTX_set_mode(context_.get(), SSL_MODE_ENABLE_PARTIAL_WRITE);
    SSL_CTX_set_session_cache_mode(context_.get(), SSL_SESS_CACHE_OFF);
    if (SSL_CTX_set_num_tickets(context_.get(), 0) != 1) setup_error("cannot disable TLS tickets");
    if (SSL_CTX_use_certificate_chain_file(context_.get(), config.tls_cert.c_str()) != 1) setup_error("cannot load TLS certificate chain");
    if (SSL_CTX_use_PrivateKey_file(context_.get(), config.tls_key.c_str(), SSL_FILETYPE_PEM) != 1) setup_error("cannot load TLS private key");
    if (SSL_CTX_check_private_key(context_.get()) != 1) setup_error("TLS certificate/key mismatch");
    if (config.mode == "http") SSL_CTX_set_alpn_select_cb(context_.get(), select_http, nullptr);
}

TlsStream::TlsStream(SSL_CTX* context, int fd) : ssl_(SSL_new(context), SSL_free) {
    if (!ssl_ || SSL_set_fd(ssl_.get(), fd) != 1) setup_error("cannot create TLS stream");
    SSL_set_accept_state(ssl_.get());
}
TlsResult TlsStream::result(int code) {
    // SSL_get_error must immediately follow the operation on the same thread, with an empty prior error queue.
    int error = SSL_get_error(ssl_.get(), code);
    if (error == SSL_ERROR_WANT_READ) return {TlsStatus::Want, 0, POLLIN};
    if (error == SSL_ERROR_WANT_WRITE) return {TlsStatus::Want, 0, POLLOUT};
    if (error == SSL_ERROR_ZERO_RETURN) return {TlsStatus::Eof};
    failed_ = true; // Unexpected TCP EOF is a TLS truncation/error, never a clean close_notify.
    return {TlsStatus::Error};
}
TlsResult TlsStream::handshake() {
    ERR_clear_error(); errno = 0;
    int code = SSL_accept(ssl_.get());
    return code == 1 ? TlsResult{TlsStatus::Done} : result(code);
}
TlsResult TlsStream::read(char* data, size_t size) {
    if (failed_) return {TlsStatus::Error};
    if (!read_size_) read_size_ = std::min(size, read_buffer_.size());
    ERR_clear_error(); errno = 0;
    size_t count = 0;
    int code = SSL_read_ex(ssl_.get(), read_buffer_.data(), read_size_, &count);
    if (code == 1) {
        std::memcpy(data, read_buffer_.data(), count);
        read_size_ = 0; read_interest_ = POLLIN;
        return {TlsStatus::Done, count};
    }
    auto value = result(code);
    if (value.status == TlsStatus::Want) read_interest_ = value.interest;
    return value;
}
TlsResult TlsStream::write(const char* data, size_t size) {
    if (failed_) return {TlsStatus::Error};
    // Keep the exact bytes, address, and length unchanged across either WANT direction.
    if (!write_size_) {
        write_size_ = std::min(size, write_buffer_.size());
        std::memcpy(write_buffer_.data(), data, write_size_);
    }
    ERR_clear_error(); errno = 0;
    size_t count = 0;
    int code = SSL_write_ex(ssl_.get(), write_buffer_.data(), write_size_, &count);
    if (code == 1) {
        write_size_ = 0; write_interest_ = POLLOUT;
        return {TlsStatus::Done, count};
    }
    auto value = result(code);
    if (value.status == TlsStatus::Want) write_interest_ = value.interest;
    return value;
}
TlsResult TlsStream::close_write() {
    if (failed_ || writing() || read_interest_ == POLLOUT) return {TlsStatus::Error};
    ERR_clear_error(); errno = 0;
    int code = SSL_shutdown(ssl_.get());
    // Zero means our close_notify was sent; the other direction may still deliver application data.
    return code >= 0 ? TlsResult{TlsStatus::Done} : result(code);
}
