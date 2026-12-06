#include "http_parser.h"
#include <algorithm>
#include <cstdio>
#include <random>
#include <stdexcept>

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("check failed: " #condition); } while (false)

namespace {
HttpMessage parse(const std::string& wire, HttpParser::Kind kind = HttpParser::Kind::Request,
                  size_t header = 4096, size_t body = 4096, bool head = false) {
    HttpParser parser(kind, header, body, head);
    for (char c : wire) {
        CHECK(!parser.complete());
        CHECK(parser.feed(std::string_view(&c, 1)) == 1);
    }
    parser.eof();
    CHECK(parser.complete());
    return parser.take();
}
void bad(const std::string& wire, int status, size_t header = 4096, size_t body = 4096,
         HttpParser::Kind kind = HttpParser::Kind::Request) {
    try { parse(wire, kind, header, body); }
    catch (const HttpError& error) { CHECK(error.status == status); return; }
    throw std::runtime_error("malformed message accepted");
}
void deterministic() {
    auto message = parse("GET /a?b=c HTTP/1.1\r\nHost: EXAMPLE.test:8080\r\n\r\n");
    CHECK(message.method == "GET" && message.target == "/a?b=c" && message.keep_alive);
    CHECK(http_host(message.header("host")) == "example.test");
    CHECK(http_host("[::1]:8080") == "[::1]");
    CHECK(http_request_id_valid("existing-id_1:abc.2"));
    CHECK(!http_request_id_valid("invalid id"));
    std::string binary("a\0b", 3);
    message = parse("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\n" + binary);
    CHECK(message.body == binary);
    message = parse("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3;foo=\"a;b\"\r\nabc\r\n2\r\nde\r\n0\r\nX-Digest: test\r\n\r\n");
    CHECK(message.body == "abcde" && message.trailers.size() == 1);
    std::string first = "GET /1 HTTP/1.1\r\nHost: x\r\n\r\n";
    HttpParser pipelined(HttpParser::Kind::Request, 4096, 4096);
    CHECK(pipelined.feed(first + "GET /2 HTTP/1.1\r\nHost: x\r\n\r\n") == first.size());
    CHECK(pipelined.complete());
    const std::string prefix = "POST / HTTP/1.1\r\nHost: x\r\n";
    bad(prefix + "Content-Length: 1\r\nContent-Length: 1\r\n\r\nx", 400);
    bad(prefix + "Content-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n", 400);
    bad(prefix + "Content-Length: -1\r\n\r\n", 400);
    bad(prefix + "Content-Length: 18446744073709551616\r\n\r\n", 400);
    bad(prefix + "Content-Length: 5\r\n\r\n", 413, 4096, 4);
    bad(prefix + "Content-Length: 4\r\n\r\nx", 400);
    bad(prefix + "Transfer-Encoding: gzip, chunked\r\n\r\n", 400);
    bad(prefix + "Transfer-Encoding: chunked\r\n\r\n5\r\n", 413, 4096, 4);
    bad(prefix + "Transfer-Encoding: chunked\r\n\r\n1\r\naX\n", 400);
    bad(prefix + "Transfer-Encoding: chunked\r\n\r\n0\r\nHost: bad\r\n\r\n", 400);
    bad(prefix + "Transfer-Encoding: chunked\r\n\r\n1;foo=\"oops\r\na\r\n0\r\n\r\n", 400);
    bad(prefix + "Expect: something-else\r\n\r\n", 417);
    bad(prefix + "Connection: content-length\r\n\r\n", 400);
    bad(prefix + "Upgrade: websocket\r\n\r\n", 501);
    bad("CONNECT x:443 HTTP/1.1\r\nHost: x\r\n\r\n", 501);
    bad("GET / HTTP/1.0\r\nHost: x\r\n\r\n", 400);
    bad("GET / HTTP/1.1\r\n\r\n", 400);
    bad("GET / HTTP/1.1\r\nHost: x\r\nHost: y\r\n\r\n", 400);
    bad("GET / HTTP/1.1\r\nHost: x@evil\r\n\r\n", 400);
    bad("GET / HTTP/1.1\r\nHost : x\r\n\r\n", 400);
    bad("GET / HTTP/1.1\r\nHost: x\r\n folded\r\n\r\n", 400);
    bad("GET / HTTP/1.1\nHost: x\n\n", 400);
    bad("GET / HTTP/1.1\rX", 400);
    bad(prefix + "X: " + std::string(300, 'a') + "\r\n\r\n", 431, 128);
    using Response = HttpParser;
    auto response = parse("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabc", Response::Kind::Response);
    CHECK(response.body == "abc" && response.keep_alive);
    response = parse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nx\r\n0\r\n\r\n", Response::Kind::Response);
    CHECK(response.body == "x");
    response = parse("HTTP/1.1 200 OK\r\n\r\nclose framed", Response::Kind::Response);
    CHECK(response.close_delimited && !response.keep_alive && response.body == "close framed");
    response = parse("HTTP/1.1 200 OK\r\nContent-Length: 999999\r\n\r\n", Response::Kind::Response, 4096, 4, true);
    CHECK(response.body.empty() && response.header("content-length") == "999999");
    response = parse("HTTP/1.1 304 Not Modified\r\nContent-Length: 20\r\n\r\n", Response::Kind::Response);
    CHECK(response.body.empty());
    response = parse("HTTP/1.0 200 OK\r\nConnection: close, keep-alive\r\nContent-Length: 0\r\n\r\n", Response::Kind::Response);
    CHECK(!response.keep_alive);
    bad("HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n", 502, 4096, 4096, Response::Kind::Response);
    bad("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nx", 502, 4096, 4096, Response::Kind::Response);
    bad("HTTP/1.1 101 Switching\r\n\r\n", 502, 4096, 4096, Response::Kind::Response);
}
void fuzz() {
    std::mt19937 random(0x48545450);
    for (int trial = 0; trial < 10000; ++trial) {
        std::string bytes;
        if (trial % 3 == 0) bytes = "POST / HTTP/1.1\r\nHost: test\r\n";
        if (trial % 5 == 0) bytes += "Transfer-Encoding: chunked\r\n\r\n";
        size_t count = random() % 512;
        for (size_t i = 0; i < count; ++i) bytes += static_cast<char>(random() % 256);
        HttpParser parser(trial % 2 ? HttpParser::Kind::Request : HttpParser::Kind::Response, 256, 128, trial % 7 == 0);
        try {
            size_t offset = 0;
            while (offset < bytes.size() && !parser.complete()) {
                size_t size = std::min<size_t>(1 + random()%17, bytes.size()-offset);
                size_t used = parser.feed(std::string_view(bytes).substr(offset, size));
                CHECK(used > 0 && used <= size);
                offset += used;
                CHECK(parser.message().body.size() <= 128);
            }
            parser.eof();
            CHECK(parser.complete());
        } catch (const HttpError& error) {
            CHECK(error.status == 400 || error.status == 413 || error.status == 417 || error.status == 431 || error.status == 501 || error.status == 502);
        }
    }
}
}
int main() {
    try {
        deterministic(); fuzz();
        std::puts("HTTP parser deterministic cases and 10000 seeded malformed-input trials passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
