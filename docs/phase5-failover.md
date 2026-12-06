# Phase 5 — Health, ejection, and bounded HTTP retry

HTTP mode now checks application health, ejects unhealthy upstreams, and permits one safe alternative attempt within the selected route. L4 retains TCP probes and opaque forwarding. Both modes share a generation-checked health state machine; no worker sleeps for an ejection backoff.

## Configuration

| Flag | Default | Meaning |
| --- | --- | --- |
| `--health-interval-ms` | `1000` | Delay between sequential probe sweeps |
| `--connect-timeout-ms` | `250` | Application/TCP-probe connect limit; also caps HTTP-probe connects |
| `--health-timeout-ms` | `1000` | Whole HTTP-probe connect/write/read budget, 1–60000 ms |
| `--http-health-path` | `/healthz` | HTTP GET origin path; starts with `/`, printable ASCII, no fragment |
| `--http-health-host` | backend `host:port` | Optional validated Host override for every HTTP probe |
| `--passive-failure-threshold` | `1` | Consecutive application failures before ejection, 1–1000 |
| `--eject-backoff-ms` | `250` | First ejection cooldown, 1–3600000 ms |
| `--eject-max-backoff-ms` | `30000` | Exponential cap, at least the initial cooldown, at most 3600000 ms |

```bash
make test
./out/proxy --mode http \
  --backends 127.0.0.1:9091,127.0.0.1:9092,127.0.0.1:9093 \
  --http-health-path /healthz --health-timeout-ms 1000 \
  --passive-failure-threshold 2 --eject-backoff-ms 250 --eject-max-backoff-ms 30000
# The failover socket suite alone:
python3 tests/failover_integration.py --binary out/proxy
```

For a local Docker demo, `LB_MODE=http docker compose up -d --build --wait --wait-timeout 240` uses the defaults above. Existing TLS and rate-limit Compose options still apply. Each demo backend provides a tiny `/healthz` reply. Application root responses retain the backend identity.

## Active and passive health

Backends start unavailable. In L4, a successful TCP connect establishes reachability. HTTP mode instead opens a fresh plaintext connection and issues `GET /healthz` with a Host header and `Connection: close`. Only a complete, valid 2xx response is healthy. Redirects, 5xx, malformed framing, truncated bodies, oversized replies, and timeouts fail. The health parser has independent 8192-byte header and 4096-byte decoded body limits, supports chunked and close-delimited replies, and accepts at most eight informational replies. Health connections bypass application pools, routing, rate admission, traffic counters, and HTTP request/attempt metrics.

In HTTP mode, failed application connects, backend read/write errors and deadlines, malformed upstream responses, and complete 5xx responses contribute passive failures. A complete response below 500 resets the streak and backoff. Client disconnects, client response-write failures, cancellation, and local setup exceptions do not count. In L4, failed connects and attributable backend-side forwarding errors count; a clean, nonempty completed relay resets the streak. Idle closures and client-side errors do not count. Concurrent application outcomes are ordered by completion under the routing mutex.

A failed active probe ejects immediately. Passive ejection occurs at the configured threshold. Each ejection or failed recovery probe sets an exponentially increasing cooldown, capped at the maximum. Probes are skipped during cooldown. Expiry alone does not restore routing: a successful probe must readmit the backend. A healthy probe while already up does not clear a passive streak. Readmission clears the streak but preserves increased backoff until a successful application exchange, preventing a healthy `/healthz` from repeatedly resetting a flapping application's cooldown.

The health thread performs sequential, deadline-bounded probes outside the routing mutex. Sweep interval and preceding probe durations add to detection/recovery time; the cooldown is a lower bound, not a recovery SLA. Shutdown cancels HTTP probe waits; a connect in progress remains bounded by its connect timeout.

Each reservation and probe carries the backend's generation. Ejection and readmission advance it. Results from old generations cannot overwrite current health. Ejection invalidates idle HTTP sockets; an old in-flight exchange cannot return its socket to a newer pool generation or revive the backend. Pool and routing mutexes are never nested. Detached idle sockets are closed after releasing the pool lock. State and metric labels are bounded by configured backends.

## One alternative attempt

Every logical HTTP request selects at most two distinct eligible backends, both inside its original Host/path route. The second selection follows the configured round-robin or least-connections strategy. There is no fallback into another route and no third attempt.

A failed fresh connection before writing request bytes may fall back once for any method, including POST: the failed connection received no application request. Once a write starts, only GET or HEAD with an empty decoded body and no trailers can be replayed, and only after a backend transport error or premature EOF. The request ID and serialized bytes remain stable. Responses, including upstream informational replies, are fully buffered until a valid final response is available; a partial first reply is discarded before the second attempt. No first-attempt response bytes reach the client.

POST and body-bearing GET/HEAD are never replayed after writing starts. Protocol errors, complete 5xx replies, exhausted read/write deadlines, cancellation, local setup errors, and client delivery errors do not trigger replay. A complete 5xx can eject its backend but is returned as the one client response. L4 never replays an established byte stream; its existing pre-forward connection fallback remains intact.

Both attempts share the absolute `--http-backend-timeout-ms` deadline. Connects use only the remaining budget; workers do not sleep between attempts. A connect timeout can use a second backend only if budget remains. A single route member, simultaneous faults, an already exhausted deadline, or a bad second backend can still produce 502/504. GET/HEAD replay assumes the application respects HTTP method semantics; it cannot guarantee exactly-once execution.

One client request consumes one rate token, contributes one status/duration observation, retains one ID, and produces one log record. Logs append `attempts=0|1|2`; local rejection can have zero attempts. A successful backend retry does not guarantee delivery if the client subsequently disconnects.

## Metrics and dashboard

Shared `tcp_lb_*` backend health metrics apply in both modes; they describe upstream routing state rather than HTTP request counts:

| Metric | Meaning |
| --- | --- |
| `tcp_lb_backend_up{backend}` | Currently available for routing |
| `tcp_lb_backend_ejections_total{backend,reason}` | Accepted active failures/failed recovery probes or passive threshold ejections |
| `tcp_lb_backend_consecutive_failures{backend}` | Current passive streak, retained while ejected until readmission |
| `tcp_lb_backend_backoff_seconds{backend}` | Remaining cooldown; zero does not imply availability |
| `tcp_lb_backend_health_check_failures_total{backend}` | Failed actual probes, including stale results; skipped cooldowns are excluded |
| `http_lb_backend_attempts_total{backend}` | Selected application attempts, including setup failures/cancellation, excluding probes |
| `http_lb_backend_failures_total{backend}` | Known backend transport/protocol/5xx failures, even when a later attempt succeeds |
| `http_lb_retries_total` | Second selections, at most one per client request; includes pre-write fallback |
| `http_lb_retry_successes_total` | Second attempts yielding a complete status below 500 before client delivery |

HTTP families are exported only in HTTP mode. TLS handshake metrics remain independent. The provisioned dashboards add backend ejection/cooldown panels; the HTTP dashboard adds second-attempt and failed-attempt panels. These distinguish a recovered backend fault from a client-visible HTTP error.

## Verification and limits

Four deterministic C++ scenarios cover threshold/reset behavior, stale generations, exponential/capped backoff, pool invalidation, and invalid settings. Eighteen new real-socket tests cover active HTTP status/framing/limits/timeouts, custom Host/path, passive streaks, stale in-flight outcomes, retry safety and route scope, one shared deadline, client errors, shutdown, and verified TLS plus single-token accounting. A controlled process test kills one backend with SIGKILL during 48 concurrent GET/HEAD requests and requires every response to be 200. This is a specific fault correctness test, not a capacity benchmark or a claim of universal zero-error failover.

The original L4, HTTP, TLS, and rate-limit suites remain enabled in Make, CMake, and CI. See [validation status](validation.md) for completed platform, sanitizer, and demo checks.

Deliberate limits remain: fully buffered HTTP bodies, worker-per-client concurrency, plaintext upstreams, a single proxy, no distributed breaker state, and no backoff jitter. Multiple proxies could synchronize probes. Active checks can disagree with actual application routes; passive checks reduce this gap but cannot eliminate it. Phase 6 benchmarking and profiling is separate work.
