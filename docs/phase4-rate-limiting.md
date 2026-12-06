# Phase 4: bounded per-IP HTTP rate limiting

HTTP mode can enforce one token bucket per actual IPv4 socket peer, shared across requests, connections, workers, hosts, routes, and backends in this proxy process. It works before upstream selection in plaintext HTTP and after client TLS termination in HTTPS. It is disabled by default. L4 forwarding and the admin/health listeners do not acquire HTTP quotas; enabling a positive HTTP rate in L4 mode fails startup.

## Configure and try it

```bash
# With the local backends already running:
./out/proxy --mode http --http-rate-limit-rps 5 --http-rate-limit-burst 10 \
  --http-rate-limit-max-ips 4096 --http-rate-limit-idle-ms 60000

# Plaintext Compose demo:
LB_MODE=http LB_RATE_RPS=5 LB_RATE_BURST=10 docker compose up -d --build --wait --wait-timeout 240

# Existing certificate files from Phase 3, or: bash tools/generate_cert.sh
TLS_UID=$(id -u) TLS_GID=$(id -g) LB_RATE_RPS=5 LB_RATE_BURST=10 \
  docker compose -f compose.yaml -f compose.tls.yaml up -d --wait --wait-timeout 240 proxy
curl --cacert out/certs/server.crt -i https://localhost:8080/
```

Five requests per second and a burst of ten are example configuration, not measured capacity. Exceeding the available tokens returns `429 Too Many Requests`, an integer-seconds `Retry-After`, `Cache-Control: no-store`, the request ID, and `Connection: close`. HEAD errors have the representation's Content-Length and no response body. A rejection performs no backend connect, reservation, pool acquisition, or request write.

| CLI option | Compose variable | Default | Accepted values |
| --- | --- | --- | --- |
| `--http-rate-limit-rps` | `LB_RATE_RPS` | `0` | `0` disables; otherwise finite `0.001`–`1000000` requests/s |
| `--http-rate-limit-burst` | `LB_RATE_BURST` | `100` | `1`–`1000000` whole tokens |
| `--http-rate-limit-max-ips` | `LB_RATE_MAX_IPS` | `4096` | `1`–`1000000` stored peer buckets across all shards |
| `--http-rate-limit-idle-ms` | `LB_RATE_IDLE_MS` | `60000` | `1`–`3600000` ms idle floor; effective eviction age is at least full refill time |

Rates can be fractional. NaN, infinity, trailing junk, and out-of-range settings are rejected. Configuration is fixed at startup. To disable the demo limiter, recreate the proxy with `LB_RATE_RPS=0`; use `LB_MODE=l4 LB_RATE_RPS=0 docker compose up -d proxy` to restore plaintext L4.

## Admission and HTTP behavior

The request parser can pause at the end of validated headers. An enabled limiter checks the peer before consuming the message body, before `100 Continue`, and before any upstream work. It charges exactly one token for admitted headers, whether the body arrives in one buffer or many fragments. Normal HTTP header/framing errors and declared size limits still produce their existing 400/413/417/431/501 responses before rate admission.

An admitted request keeps its charge if its body later fails, times out, disconnects, misses a route, or encounters an upstream error. There are no refunds. This avoids earning free attempts by deliberately abandoning a body. Malformed headers are not rate-admitted; existing size/read deadlines still bound them. A client presenting no request bytes creates no bucket. Limits apply per request, including keep-alive and serial pipelining. When a pipeline reaches a rejected request, the closing 429 is its final response and later pipelined bytes are discarded. Large uploads already in flight can observe a transport close while the connection is being rejected; the proxy does not drain an unbounded rejected body.

The peer key comes from `getpeername`, not X-Forwarded-For, X-Real-IP, Host, a cookie, or a request ID. Forwarding headers cannot buy another quota. Failure to resolve a socket peer ends the session rather than admitting unmetered traffic. With NAT or an upstream proxy, multiple users can share the same visible peer and bucket. Trusted-forwarded-IP configuration, IPv6 listeners, distributed limits, per-route limits, and TLS/connection admission limits are outside this phase.

The response behavior follows [RFC 6585 section 4](https://www.rfc-editor.org/rfc/rfc6585.html#section-4) and [Retry-After delay-seconds](https://www.rfc-editor.org/rfc/rfc9110.html#section-10.2.3). Retry-After is advisory: competing requests can spend tokens before a client retries.

## Token and clock model

A new bucket starts with `burst` tokens. On each attempt:

```text
tokens = min(burst, tokens + elapsed_seconds * rate)
allow if tokens >= 1, then subtract 1
otherwise Retry-After = max(1, ceil((1 - tokens) / rate))
```

Time comes from `steady_clock`, so wall-clock changes do not affect quotas. Samples reaching a shard out of order are clamped to that shard's latest observed time. Fractional tokens use double precision with no positive admission epsilon. A long idle period cannot accumulate more than the configured burst. The C++ unit tests use explicit time points and do not sleep for refill or expiry.

## Bounded storage and synchronization

There are up to 16 shards, reduced to `max_ips` for very small configurations. Their capacities sum exactly to `max_ips`. A fixed integer mixer assigns peers to shards. Each shard owns an unordered index and a last-attempt-ordered list under one mutex; a check holds only that mutex. Map bucket arrays are reserved at startup. List and index nodes are allocated only for admitted new peers and their live counts are bounded by the shard capacity. Disabled limiting allocates no shards or per-IP nodes.

The critical section contains bookkeeping and relaxed counter updates, with no network I/O, logging, formatting, or sleeps. Lookups are average O(1), list touches are O(1), and each admission removes at most eight stale entries. Allocator and unordered-map overhead depend on the standard library; the configuration bounds entries and reserved index storage, not an exact RSS value. Insertion rolls back its list node if index allocation throws; the request aborts with existing exception/accounting cleanup and is never forwarded without admission.

The effective stale age is `max(configured idle age, burst / rate)`, rounded up to the steady clock's resolution. This ensures an evicted bucket could already have naturally refilled to its full burst. Rejected attempts also refresh last-attempt order. An active or insufficiently idle bucket is never replaced to make room for a new peer, avoiding eviction-based quota resets.

If a shard remains full, an unknown peer receives 429 with reason `capacity`. Retry-After estimates the oldest occupant's remaining safe idle age. It can increase if that occupant remains active. This policy fails closed and keeps memory bounded. A hot shard can reject a new peer while another shard has free space; capacity borrowing would require extra cross-shard coordination. Deliberately active occupants can keep a shard full. These are documented fairness trade-offs, not a claim of denial-of-service immunity.

Cleanup is lazy in the accessed shard. An idle shard can retain stale nodes until another admission reaches it, and cleanup of a large expired set can take multiple checks. There is no background full-map sweep or unbounded per-request cleanup. Buckets are process-local and reset on restart; limits are not coordinated across replicas.

## Metrics, logs, and Grafana

HTTP mode exports these families even when limiting is disabled, with zero buckets/rejections and an enabled gauge of zero. L4 mode exports none of them.

| Family | Meaning |
| --- | --- |
| `http_lb_rate_limit_enabled` | Startup rate is positive |
| `http_lb_rate_limited_total{reason="tokens"}` | This proxy rejected an exhausted peer bucket |
| `http_lb_rate_limited_total{reason="capacity"}` | This proxy rejected an unknown peer because its shard was full |
| `http_lb_rate_limit_buckets` | Stored buckets, including stale entries awaiting lazy cleanup; bounded by `max_ips` |
| `http_lb_rate_limit_evictions_total` | Safely idle buckets removed |

Reasons are a fixed two-value label. Peer addresses, routes, Host headers, and IDs never become metric labels. Rejections also use the existing request accounting/log path: selected status 429, backend `none`, request ID, processing duration, and delivery/abort result. Backend-generated 429 responses remain ordinary upstream status observations and do not increment proxy rejection counters. HTTP request timing includes admission and error delivery. TLS handshake and TCP session counts retain their own units.

The existing `tcp_lb_rate_limited_total` remains a compatibility zero because there is no L4 connection admission limiter. HTTP rejection totals use the HTTP family above. The [HTTP Grafana dashboard](http://localhost:3000/d/tcp-lb-http) adds rejection reasons, stored bucket count, safe evictions, and enabled state; the existing 5xx fraction does not classify 429 as a server error.

## Required checks and container evidence

```bash
make test
BUILDX_GIT_INFO=false docker build --target sanitize-test --output=type=cacheonly .
```

The CMake `TCP_LB_ENABLE_SANITIZERS=ON` option instruments the new limiter and unit test target along with the existing core/fixtures. Linux runs ASan/UBSan with leak detection; native macOS uses ASan/UBSan with `detect_leaks=0` because LeakSanitizer is unavailable there.

The original 50 L4/HTTP/TLS socket tests and parser cases/10,000 seeded malformed inputs are retained. Eight limiter unit scenarios cover disabled storage, burst/refill/clock ordering, fractional/extreme rates and retry rounding, safe expiry/capacity, 10,000-IP churn with bounded cleanup, concurrent shared/distinct peers, parser header pauses, and invalid configuration. Fifteen rate-limit socket tests cover rejection headers/HEAD/metrics/logging, refill, quota sharing and spoof resistance, pipelines and fragmented bodies, early Continue rejection, non-refunded body failures, existing parse errors, concurrent workers, and verified TLS 1.2/1.3. The distinct-source/capacity socket case requires 127.0.0.2; macOS hosts without that alias skip it, while Linux runs it. Independent-peer/capacity unit checks run on both platforms without an alias.

For deterministic local Compose checks, recreate a fresh proxy at the slow test rate and burst below, then run the corresponding checker before any other data requests:

```bash
LB_MODE=http LB_RATE_RPS=0.001 LB_RATE_BURST=3 docker compose up -d --build --wait --wait-timeout 240 proxy
python3 tools/rate_limit_smoke.py
docker compose exec -T prometheus promtool check metrics < out/phase4-http-metrics.prom

TLS_UID=$(id -u) TLS_GID=$(id -g) LB_RATE_RPS=0.001 LB_RATE_BURST=3 \
  docker compose -f compose.yaml -f compose.tls.yaml up -d --wait --wait-timeout 240 proxy
python3 tools/rate_limit_smoke.py --tls-ca out/certs/server.crt
docker compose exec -T prometheus promtool check metrics < out/phase4-tls-metrics.prom
```

These checks verify three admitted requests followed by a body-free rejected POST and a body-free HEAD 429, unchanged upstream traffic on rejection, bounded metrics, certificate trust, and the HTTP dashboard queries (15 at Phase 4; Phase 5 adds failover panels). The standard `monitoring_smoke.py --http` generates 80 requests and is intended for an unlimited demo; use the dedicated rate-limit checker when admission is enabled. Restore an interactive demo rate such as 5/s and burst 10 afterward. Test timing is not a throughput benchmark. Observed results are recorded in [validation status](validation.md); Phase 5 adds failover without reacquiring quota on retry; see [the current retry policy](phase5-failover.md).
