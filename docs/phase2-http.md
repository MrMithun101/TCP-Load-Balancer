# Phase 2: HTTP/1.1 reverse proxy

This page records the Phase 2 implementation. [Phase 5](phase5-failover.md) supersedes its health and retry policy with HTTP probes, passive ejection/backoff, and at most one alternative backend attempt. [Phase 6](phase6-performance.md) supersedes idle HTTP worker ownership with bounded readiness dispatch.

Phase 2 adds an explicit HTTP mode. Default L4 forwarding, its routing strategies, its admin port, and its TCP metrics remain available. No TLS, rate limiter, HTTP health probing, idempotent replay, Kubernetes, or throughput claims are added here.

## Configuration and demo

```bash
make test
# Start the three demo backends on 9091, 9092, and 9093 first.
./out/proxy --mode http --strategy round-robin \
  --backends 127.0.0.1:9091,127.0.0.1:9092,127.0.0.1:9093 \
  --route 'api.test,/api/,0,1' --route '*,/,2'
curl -H 'Host: api.test' -H 'X-Request-ID: example-1' http://127.0.0.1:8080/api/items
```

Routes are repeated CLI configuration entries `HOST,PREFIX,INDEX,...`. Indices are zero-based positions in `--backends`. Host matching is ASCII case-insensitive and ignores an optional port; the original Host header is forwarded. Among matching rules, an exact Host outranks `*`; within that Host, the longest literal path prefix wins. Query strings do not participate. Prefixes are not URL-decoded or segment-normalized: `/api` also matches `/apiary`, so use `/api/` where a slash boundary matters. There is no client-selected upstream address and no runtime DNS lookup per request. Without route entries, every configured backend is eligible. With entries, no matching rule returns 404.

```bash
# Existing local stack, default protocol:
LB_MODE=l4 docker compose up -d --build --wait --wait-timeout 240
# Switch only the proxy to HTTP mode:
LB_MODE=http docker compose up -d --wait proxy
curl -H 'X-Forwarded-For: spoofed' -H 'X-Request-ID: example-2' http://127.0.0.1:8080/headers
curl --data-binary 'hello' http://127.0.0.1:8080/echo
python3 tools/monitoring_smoke.py --http
docker compose exec -T prometheus promtool check metrics < out/phase2-http-metrics.prom
```

The demo `/headers` response exposes the actual forwarded peer IP and request ID; POST echoes the body. These are test backends, not production application servers. Open the [HTTP dashboard](http://localhost:3000/d/tcp-lb-http). The [L4 dashboard](http://localhost:3000/d/tcp-lb-l4) retains its transport interpretation. `LB_MODE=l4 docker compose up -d proxy` restores opaque forwarding.

| Option | Default | Meaning |
| --- | --- | --- |
| `--mode` | `l4` | `l4` or `http`, fixed at startup |
| `--http-header-timeout-ms` | 5000 | Absolute header-read deadline after first request bytes |
| `--http-request-timeout-ms` | 10000 | Absolute deadline for the complete request header/body read |
| `--http-backend-timeout-ms` | 5000 | Absolute deadline for connect, write, informational responses, and final response read |
| `--http-write-timeout-ms` | 5000 | Absolute final client write deadline |
| `--http-max-header-bytes` | 16384 | Start line + headers; separately, cumulative chunk metadata/trailers |
| `--http-max-body-bytes` | 1048576 | Transfer-decoded client body limit |
| `--http-max-response-bytes` | 4194304 | Transfer-decoded upstream body limit |
| `--http-pool-size` | 8 | Maximum cached idle sockets per backend; zero disables caching |
| `--http-pool-idle-ms` | 5000 | Maximum idle age eligible for reuse; checked on acquisition |

`--idle-timeout-ms` remains the between-request keep-alive timeout. It does not generate a fake HTTP request observation when no request bytes arrive. Size limits apply to transfer decoding, not application decompression: Content-Encoding payloads such as gzip remain opaque.

## Parsing and framing

`HttpParser` is a C++17 incremental state machine independent of sockets. It consumes at most one message and returns the consumed byte count. It processes start/header lines, fixed-length bodies, chunk sizes/data/terminators, trailers, and response bodies delimited by connection close. Fragmented reads do not rescan a growing header buffer; complete-message buffers are bounded by configuration. The caller retains at most one read-buffer suffix for the next pipelined request.

The parser follows the framing model in [RFC 9112](https://www.rfc-editor.org/rfc/rfc9112.html) and HTTP semantics in [RFC 9110](https://www.rfc-editor.org/rfc/rfc9110.html), with a deliberately strict supported subset:

- Client requests must use HTTP/1.1 and origin-form targets. Host is mandatory, unambiguous, and validated. CONNECT, Upgrade/WebSocket, absolute-form, and asterisk-form requests are not supported; tunnels/upgrades return 501 and other unsupported/malformed syntax returns 400.
- Content-Length and chunked bodies are accepted. Duplicate singleton framing fields, conflicting length/transfer coding, unsupported transfer codings, integer overflow, bare line endings, folded fields, and control characters are rejected. Request headers and bodies are validated before any upstream request bytes are sent.
- Chunk extensions are parsed and discarded; bounded allowed trailers are preserved by re-encoding a chunked message. Framing/routing/authentication trailer fields are rejected. Without trailers, transfer coding is normalized to a single Content-Length.
- `Expect: 100-continue` is answered locally once headers validate; the header is removed upstream. Other expectations return 417.
- Backend HTTP/1.0 and HTTP/1.1 framing are accepted. HEAD, 204, 304, chunked replies, close-delimited bodies, and up to eight informational responses are handled. Backend 100 responses are consumed because the proxy owns Continue handling; other supported informational replies precede the final reply. Status 101 and malformed, oversized, or truncated backend responses return 502.

Pipelining is supported **serially**: parse one request, complete its upstream exchange and client response, then process the next retained request. There is no concurrent pipelined dispatch or response reordering. Complete request/response buffering makes validation and error handling straightforward, but consumes memory proportional to worker count and the configured body limits, plus serialization copies. Streaming bodies are not implemented.

Hop-by-hop fields and fields nominated by Connection are stripped, and outgoing framing is generated once. The proxy adds the actual IPv4 peer as X-Forwarded-For, replacing an untrusted supplied chain. With Docker/NAT, that socket peer can be a gateway address rather than the original external client. It preserves one valid X-Request-ID (1–128 ASCII letters/digits or `._:-`) or generates an ID from a process prefix and relaxed atomic sequence. IDs are correlation identifiers, not cryptographic tokens, and are returned in final responses.

## I/O and lifecycle

HTTP data sockets remain nonblocking. `HttpIO` uses epoll readiness on Linux and poll on macOS, with absolute deadlines and cancellation checks. No blocking recv/send is used. The existing bounded connect helper runs before data exchange and now preserves its concrete failure errno, including ETIMEDOUT. HTTP status 504 covers connect/exchange deadline exhaustion; 502 covers connection, protocol, or incomplete-response failures. Client header/body deadlines return 408. Parser errors return 400/413/431 as appropriate, and error responses close the client connection.

The existing worker-per-client model is retained: one idle keep-alive client can still occupy a worker. This phase does not introduce a shared many-connection reactor or claim 10k-connection capacity. Admin/health services remain independent of data workers.

Backend selection reserves occupancy under the routing mutex, limited to the route's backend set. A scope guard releases each reservation through every return/exception. Before sending any request bytes, failed fresh connects can try remaining eligible backends. Once request writing begins, **there is no replay**, including GET/HEAD. Phase 5 owns retry policy and HTTP health checks. Existing active probes remain TCP probes, and fresh connect failures retain the existing passive down-state behavior.

## HTTP-only backend pooling

There was no reusable backend pool in the Phase 1 working tree. `HttpPool` adds one exclusively for HTTP; raw L4 clients continue to receive fresh backend sockets.

An idle socket has one owner. Workers move it out under a per-backend mutex, then check age and peek for EOF/unexpected bytes without holding the lock. Only fully framed, persistent, clean upstream responses can return a socket. Connection-close replies, close-delimited bodies, read/write failures, protocol errors, expired sockets, and unsolicited buffered bytes are discarded. Idle capacity is bounded; expired entries are discarded on acquisition rather than by a background eviction sweep. The active connection bound remains the worker count.

Credential-bearing Authorization/Proxy-Authorization requests use a fresh connection and do not return it to the shared pool. Responses with WWW-Authenticate are not pooled. Backends are still expected to obey stateless HTTP request semantics; connection-bound authentication or arbitrary application state tied to a socket is unsupported. A backend can also close between the final idle check and reuse; such an exchange can fail with 502 and is not retried after a write in this phase.

## Request metrics and logs

Only HTTP mode exports HTTP families. L4 mode exports no invented HTTP zeros or inferred request counts. Existing `tcp_lb_*` families retain transport units. In HTTP mode a client session can visit several backends, so its TCP session observation uses backend `none`; individual HTTP responses retain their selected backend.

| Family | Interpretation |
| --- | --- |
| `http_lb_started_requests_total` | Requests whose first bytes entered parsing, including malformed or later aborted input |
| `http_lb_active_requests` | Requests being parsed, exchanged, or delivered |
| `http_lb_requests_total{backend,status}` | Selected final HTTP response codes, including proxy-generated errors; this does not guarantee complete client delivery |
| `http_lb_request_duration_seconds` | Processing through final client write or abort, including request read and upstream exchange; excludes idle time and preceding pipelined work |
| `http_lb_aborted_requests_total` | Begun requests whose final response could not be completely written, including cancellation |
| `http_lb_backend_reuses_total{backend}` | Validated idle socket leases for another request |
| `http_lb_backend_idle_connections{backend}` | Cached idle descriptors, including entries awaiting an expiry check |
| `http_lb_log_dropped_total` | Request log records dropped under queue contention, backpressure, resource failure, or shutdown |

HTTP duration buckets start at 50 microseconds (then 100/250/500 microseconds) before the millisecond-to-300-second bounds. Existing TCP histograms retain their original 1ms first bound. Quantiles remain bucket estimates. Selected status counters increment once at request completion/abort. A cancellation before response selection has no synthetic HTTP status sample; it still has a duration and aborted observation. Common status series start at zero; other valid 100–599 status slots are emitted when observed. Labels are bounded to configured backends plus `none` and numeric status codes. Host, path, peer IP, and request IDs never become metric labels. Statistics retain Phase 1 relaxed-atomic and approximate-scrape consistency semantics.

Request log records include ID, selected backend/status, delivery completion, and duration. A bounded 128-record queue uses try-lock admission so data workers never wait for log I/O; a dedicated thread owns output writes. Pipe/terminal stdout is nonblocking in HTTP mode (dup shares those status flags) and its flags are restored when the logger is destroyed. The logger drops records instead of allowing backpressure to grow memory or stall requests; shutdown can discard queued records. Regular-file writes happen only on the logger thread. This is best-effort operational logging, not an audit trail. Log formatting/allocation failure cannot escape accounting cleanup.

## Verification

```bash
make test
docker build --target sanitize-test --output=type=cacheonly .
```

The native and CMake suites include the original 16 L4 socket regressions, 22 HTTP integration tests, deterministic parser cases, and 10,000 seeded malformed-input trials. HTTP tests cover fragmented/binary bodies, chunk extensions/trailers, serial pipelining with bodies, keep-alive across requests/clients, routing, forwarded headers and IDs, malformed framing, 400/408/413/417/431/501/502/504 handling, informational/HEAD/bodyless replies, stale/closed/expired pools, authentication isolation, injected connect errors/timeouts, concurrent client isolation, and unread log output.

CMake retains `-Wall -Wextra -Wpedantic -Werror` for all C++ targets. `TCP_LB_ENABLE_SANITIZERS=ON` instruments the core, proxy, connector fixture, and parser tests with ASan/UBSan. CI additionally checks both Docker modes and both provisioned dashboards with Prometheus's own metrics checker. No throughput measurements or performance improvement claims are made in Phase 2.
