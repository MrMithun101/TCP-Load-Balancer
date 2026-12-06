#pragma once
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

struct HttpHeader { std::string name, value; };
struct HttpMessage {
    std::string method, target, version, reason, body;
    std::vector<HttpHeader> headers, trailers;
    int status = 0;
    bool keep_alive = true, close_delimited = false;
    std::string header(std::string_view name) const;
    bool has(std::string_view name) const;
};
struct HttpError : std::runtime_error {
    HttpError(int code, const std::string& message) : std::runtime_error(message), status(code) {}
    int status;
};
std::string http_lower(std::string_view input);
std::string http_host(std::string_view authority);
std::vector<std::string> http_tokens(std::string_view value);
bool http_request_id_valid(std::string_view value);
bool http_hop_header(std::string_view name);

// One bounded message at a time. feed() returns consumption so pipelined bytes stay with the caller.
class HttpParser {
public:
    enum class Kind { Request, Response };
    HttpParser(Kind kind, size_t max_header, size_t max_body, bool head_response = false);
    size_t feed(std::string_view bytes, bool stop_after_headers = false);
    void eof();
    bool complete() const;
    bool headers_complete() const { return headers_complete_; }
    const HttpMessage& message() const { return message_; }
    HttpMessage take();
private:
    enum class State { Start, Headers, Fixed, ChunkSize, ChunkData, ChunkEnd, Trailers, UntilEof, Done };
    void line(std::string text);
    void start_line(const std::string& text);
    void field(const std::string& text, bool trailer);
    void finish_headers();
    void chunk_size(const std::string& text);
    [[noreturn]] void fail(int status, const char* message) const;
    Kind kind_;
    State state_ = State::Start;
    size_t max_header_, max_body_, header_bytes_ = 0, metadata_bytes_ = 0;
    uint64_t remaining_ = 0;
    unsigned chunk_end_ = 0;
    bool head_response_, headers_complete_ = false;
    std::string line_;
    HttpMessage message_;
};
