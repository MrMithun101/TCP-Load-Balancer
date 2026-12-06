#include "http_parser.h"
#include <algorithm>
#include <arpa/inet.h>
#include <limits>
#include <utility>

namespace {
bool token(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
}
std::string trim(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    return std::string(value);
}
uint64_t integer(std::string_view value, unsigned base) {
    if (value.empty()) throw HttpError(400, "empty length");
    uint64_t result = 0;
    for (unsigned char c : value) {
        unsigned digit = c >= '0' && c <= '9' ? c-'0' : c >= 'a' && c <= 'f' ? c-'a'+10 :
                         c >= 'A' && c <= 'F' ? c-'A'+10 : 99;
        if (digit >= base || result > (std::numeric_limits<uint64_t>::max()-digit)/base)
            throw HttpError(400, "invalid or overflowing length");
        result = result*base + digit;
    }
    return result;
}
void extensions(std::string_view value) {
    size_t i = 0;
    auto whitespace = [&] { while (i < value.size() && (value[i] == ' ' || value[i] == '\t')) ++i; };
    auto name = [&] {
        size_t start = i;
        while (i < value.size() && token(static_cast<unsigned char>(value[i]))) ++i;
        if (i == start) throw HttpError(400, "invalid chunk extension");
    };
    while (i < value.size()) {
        whitespace();
        if (i == value.size()) return;
        if (value[i++] != ';') throw HttpError(400, "invalid chunk extension");
        whitespace(); name(); whitespace();
        if (i < value.size() && value[i] == '=') {
            ++i; whitespace();
            if (i < value.size() && value[i] == '"') {
                ++i;
                bool closed = false;
                while (i < value.size()) {
                    unsigned char c = static_cast<unsigned char>(value[i++]);
                    if (c == '"') { closed = true; break; }
                    if (c == '\\') {
                        if (i == value.size()) throw HttpError(400, "unterminated quoted extension");
                        c = static_cast<unsigned char>(value[i++]);
                    }
                    if ((c < 32 && c != '\t') || c == 127) throw HttpError(400, "control in extension");
                }
                if (!closed) throw HttpError(400, "unterminated quoted extension");
            } else name();
            whitespace();
        }
        if (i < value.size() && value[i] != ';') throw HttpError(400, "invalid chunk extension suffix");
    }
}
}

std::string http_lower(std::string_view input) {
    std::string out(input);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c-'A'+'a');
    return out;
}
std::string HttpMessage::header(std::string_view name) const {
    for (const auto& field : headers) if (field.name == name) return field.value;
    return {};
}
bool HttpMessage::has(std::string_view name) const {
    return std::any_of(headers.begin(), headers.end(), [&](const auto& field) { return field.name == name; });
}
std::vector<std::string> http_tokens(std::string_view value) {
    std::vector<std::string> result;
    while (true) {
        auto comma = value.find(',');
        auto part = trim(value.substr(0, comma));
        if (part.empty() || !std::all_of(part.begin(), part.end(), token)) throw HttpError(400, "invalid header token list");
        result.push_back(http_lower(part));
        if (comma == std::string_view::npos) break;
        value.remove_prefix(comma+1);
    }
    return result;
}
bool http_hop_header(std::string_view name) {
    return name == "connection" || name == "keep-alive" || name == "proxy-connection" ||
        name == "proxy-authenticate" || name == "proxy-authorization" || name == "te" ||
        name == "trailer" || name == "transfer-encoding" || name == "upgrade";
}
bool http_request_id_valid(std::string_view value) {
    return !value.empty() && value.size() <= 128 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == ':';
    });
}
std::string http_host(std::string_view authority) {
    if (authority.empty() || authority.size() > 255) throw HttpError(400, "invalid Host");
    std::string_view host, port;
    if (authority.front() == '[') {
        auto end = authority.find(']');
        if (end == std::string_view::npos) throw HttpError(400, "invalid IPv6 Host");
        auto literal = std::string(authority.substr(1, end-1));
        in6_addr address{};
        if (inet_pton(AF_INET6, literal.c_str(), &address) != 1) throw HttpError(400, "invalid IPv6 Host");
        host = authority.substr(0, end+1);
        if (end+1 < authority.size()) {
            if (authority[end+1] != ':') throw HttpError(400, "invalid Host suffix");
            port = authority.substr(end+2);
            if (port.empty()) throw HttpError(400, "empty Host port");
        }
    } else {
        auto colon = authority.find(':');
        host = authority.substr(0, colon);
        if (host.empty() || !std::all_of(host.begin(), host.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        })) throw HttpError(400, "invalid Host name");
        if (colon != std::string_view::npos) {
            port = authority.substr(colon+1);
            if (port.empty()) throw HttpError(400, "empty Host port");
        }
    }
    if (!port.empty()) {
        auto n = integer(port, 10);
        if (!n || n > 65535) throw HttpError(400, "invalid Host port");
    }
    return http_lower(host);
}

HttpParser::HttpParser(Kind kind, size_t max_header, size_t max_body, bool head_response)
    : kind_(kind), max_header_(max_header), max_body_(max_body), head_response_(head_response) {}
bool HttpParser::complete() const { return state_ == State::Done; }
[[noreturn]] void HttpParser::fail(int code, const char* text) const {
    throw HttpError(kind_ == Kind::Request ? code : 502, text);
}

void HttpParser::start_line(const std::string& text) {
    auto first = text.find(' '), second = first == std::string::npos ? first : text.find(' ', first+1);
    if (first == std::string::npos || second == std::string::npos) fail(400, "invalid start line");
    if (kind_ == Kind::Request) {
        message_.method = text.substr(0, first);
        message_.target = text.substr(first+1, second-first-1);
        message_.version = text.substr(second+1);
        if (message_.method.empty() || message_.method.size() > 32 ||
            !std::all_of(message_.method.begin(), message_.method.end(), token)) fail(400, "invalid method");
        if (message_.method == "CONNECT") fail(501, "CONNECT is unsupported");
        if (message_.version != "HTTP/1.1") fail(400, "only HTTP/1.1 client requests are supported");
        if (message_.target.empty() || message_.target.front() != '/' || message_.target.find('#') != std::string::npos ||
            !std::all_of(message_.target.begin(), message_.target.end(), [](unsigned char c) { return c >= 33 && c <= 126; }))
            fail(400, "expected origin-form request target");
    } else {
        message_.version = text.substr(0, first);
        auto status = text.substr(first+1, second-first-1);
        if ((message_.version != "HTTP/1.1" && message_.version != "HTTP/1.0") || status.size() != 3)
            fail(400, "invalid upstream status line");
        message_.status = static_cast<int>(integer(status, 10));
        if (message_.status < 100 || message_.status > 599 || message_.status == 101) fail(400, "unsupported upstream status");
        message_.reason = text.substr(second+1);
        if (!std::all_of(message_.reason.begin(), message_.reason.end(), [](unsigned char c) { return c >= 32 && c != 127; }))
            fail(400, "invalid reason phrase");
    }
    state_ = State::Headers;
}

void HttpParser::field(const std::string& text, bool trailer) {
    auto colon = text.find(':');
    if (!colon || colon == std::string::npos || !std::all_of(text.begin(), text.begin()+static_cast<std::ptrdiff_t>(colon), token))
        fail(400, "invalid header name or obsolete folding");
    auto name = http_lower(std::string_view(text).substr(0, colon));
    auto value = trim(std::string_view(text).substr(colon+1));
    if (!std::all_of(value.begin(), value.end(), [](unsigned char c) { return (c >= 32 && c != 127) || c == '\t'; }))
        fail(400, "control character in header");
    if (trailer) {
        // Trailer fields cannot alter framing, routing, authentication, or connection semantics.
        if (http_hop_header(name) || name == "content-length" || name == "host" || name == "authorization" ||
            name == "www-authenticate" || name == "content-encoding" || name == "content-type" ||
            name == "x-forwarded-for" || name == "x-request-id") fail(400, "forbidden trailer field");
        message_.trailers.push_back({std::move(name), std::move(value)});
    } else {
        if ((name == "host" || name == "content-length" || name == "transfer-encoding" || name == "x-request-id" || name == "expect") &&
            message_.has(name)) fail(400, "duplicate singleton header");
        message_.headers.push_back({std::move(name), std::move(value)});
    }
}

void HttpParser::finish_headers() {
    headers_complete_ = true;
    message_.keep_alive = message_.version == "HTTP/1.1";
    bool connection_close = false;
    for (const auto& field : message_.headers) if (field.name == "connection") {
        for (const auto& part : http_tokens(field.value)) {
            if (part == "content-length" || part == "transfer-encoding" || part == "host") fail(400, "Connection nominates framing/routing header");
            if (part == "close") connection_close = true;
            if (part == "keep-alive" && message_.version == "HTTP/1.0") message_.keep_alive = true;
            if (part == "upgrade") fail(501, "protocol upgrades are unsupported");
        }
    }
    if (connection_close) message_.keep_alive = false;
    if (message_.has("upgrade")) fail(501, "protocol upgrades are unsupported");
    if (kind_ == Kind::Request) {
        if (!message_.has("host")) fail(400, "Host is required");
        http_host(message_.header("host"));
        if (message_.has("x-request-id") && !http_request_id_valid(message_.header("x-request-id"))) fail(400, "invalid X-Request-ID");
        if (message_.has("expect") && http_lower(message_.header("expect")) != "100-continue") fail(417, "unsupported expectation");
    }
    bool length = message_.has("content-length"), transfer = message_.has("transfer-encoding");
    if (length && transfer) fail(400, "Content-Length and Transfer-Encoding conflict");
    if (transfer && http_lower(message_.header("transfer-encoding")) != "chunked") fail(400, "unsupported transfer coding");
    uint64_t body_size = length ? integer(message_.header("content-length"), 10) : 0;
    if (kind_ == Kind::Response && (head_response_ || message_.status < 200 || message_.status == 204 || message_.status == 304)) {
        if ((message_.status < 200 || message_.status == 204) && (length || transfer)) fail(400, "framing on bodyless status");
        state_ = State::Done;
    } else if (transfer) state_ = State::ChunkSize;
    else if (length) {
        if (body_size > max_body_) fail(413, "body exceeds configured limit");
        remaining_ = body_size;
        state_ = remaining_ ? State::Fixed : State::Done;
    } else if (kind_ == Kind::Request) state_ = State::Done;
    else { message_.close_delimited = true; message_.keep_alive = false; state_ = State::UntilEof; }
}

void HttpParser::chunk_size(const std::string& text) {
    auto end = text.find(';');
    auto digits = std::string_view(text).substr(0, end);
    // Optional whitespace is accepted only before an extension delimiter, never in the hex numeral.
    while (end != std::string::npos && !digits.empty() && (digits.back() == ' ' || digits.back() == '\t')) digits.remove_suffix(1);
    remaining_ = integer(digits, 16);
    if (end != std::string::npos) extensions(std::string_view(text).substr(end));
    if (remaining_ > max_body_ - message_.body.size()) fail(413, "chunked body exceeds configured limit");
    state_ = remaining_ ? State::ChunkData : State::Trailers;
}
void HttpParser::line(std::string text) {
    switch (state_) {
    case State::Start: start_line(text); break;
    case State::Headers: if (text.empty()) finish_headers(); else field(text, false); break;
    case State::ChunkSize: chunk_size(text); break;
    case State::Trailers: if (text.empty()) state_ = State::Done; else field(text, true); break;
    default: fail(400, "invalid parser state");
    }
}

size_t HttpParser::feed(std::string_view bytes, bool stop_after_headers) {
    size_t used = 0;
    try {
        while (used < bytes.size() && !complete() && !(stop_after_headers && headers_complete_)) {
            if (state_ == State::Fixed || state_ == State::ChunkData || state_ == State::UntilEof) {
                size_t count = bytes.size()-used;
                if (state_ != State::UntilEof) count = static_cast<size_t>(std::min<uint64_t>(remaining_, count));
                if (count > max_body_ - message_.body.size()) fail(413, "body exceeds configured limit");
                message_.body.append(bytes.data()+used, count);
                used += count;
                if (state_ != State::UntilEof) {
                    remaining_ -= count;
                    if (!remaining_) {
                        if (state_ == State::Fixed) state_ = State::Done;
                        else { state_ = State::ChunkEnd; chunk_end_ = 0; }
                    }
                }
            } else if (state_ == State::ChunkEnd) {
                if (bytes[used++] != (chunk_end_ == 0 ? '\r' : '\n')) fail(400, "missing chunk terminator");
                if (++chunk_end_ == 2) state_ = State::ChunkSize;
            } else {
                bool headers = state_ == State::Start || state_ == State::Headers;
                auto& count = headers ? header_bytes_ : metadata_bytes_;
                if (++count > max_header_) fail(headers ? 431 : 413, "header or chunk metadata limit exceeded");
                char c = bytes[used++];
                if (!line_.empty() && line_.back() == '\r' && c != '\n') fail(400, "bare carriage return");
                if (c == '\n') {
                    if (line_.empty() || line_.back() != '\r') fail(400, "bare line feed");
                    line_.pop_back();
                    auto text = std::move(line_); line_.clear(); line(std::move(text));
                } else line_ += c;
            }
        }
    } catch (const HttpError& error) {
        if (kind_ == Kind::Response && error.status != 502) throw HttpError(502, error.what());
        throw;
    }
    return used;
}
void HttpParser::eof() {
    if (state_ == State::UntilEof) state_ = State::Done;
    else if (!complete()) fail(400, "premature EOF");
}
HttpMessage HttpParser::take() {
    if (!complete()) fail(400, "message is incomplete");
    return std::move(message_);
}
