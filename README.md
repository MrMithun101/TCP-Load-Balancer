# TCP Load Balancer

A C++17 L4 TCP proxy with optional HTTP/1.1 mode and nonblocking OpenSSL TLS termination, round-robin and least-connections routing, backend health checks, bounded concurrency, Prometheus metrics, provisioned Grafana dashboards, and reproducible failure experiments. Runs on Linux (`epoll`) and macOS (`poll`).

The local implementation and Docker demo are tested. The [Phase 3 hosted CI run](https://github.com/MrMithun101/TCP-Load-Balancer/actions/runs/47619675468) passed native macOS/Linux, Linux sanitizers, containers/TLS monitoring, and Terraform validation. Terraform and deployment workflows target a **three-instance EC2 deployment**; live AWS remains unverified. See [validation status](docs/validation.md) for phase-specific evidence.

## Run the demo

Requires Docker with Compose v2 and Python 3.9+ for the experiment scripts.

```bash
docker compose up -d --build --wait --wait-timeout 180
curl http://127.0.0.1:8080/
curl http://127.0.0.1:9090/metrics
python3 tools/compose_smoke.py
```

The fault experiment stops one backend, checks routing to the survivors, starts it again, checks re-entry, and verifies Prometheus ingestion. It writes `benchmarks/container-fault.json`. It always attempts to restart the stopped backend. Prometheus is available at [localhost:9095](http://localhost:9095). The provisioned [Grafana L4 dashboard](http://localhost:3000/d/tcp-lb-l4) is available without login as a read-only local viewer. Grafana is bound to localhost; this anonymous configuration is for the local demo.

```bash
python3 tools/monitoring_smoke.py
docker compose exec -T prometheus promtool check metrics < out/phase1-metrics.prom
python3 tools/benchmark.py --requests 3000 --concurrency 16 --keep-alive \
  --output benchmarks/my-run.json
LB_STRATEGY=least-conn LB_WORKERS=32 docker compose up -d proxy
docker compose down
```

Compose starts three separately managed demo backends. Ports are bound to localhost. Monitoring data persists in the `tcp-lb_prometheus-data` and `tcp-lb_grafana-data` volumes; remove it explicitly with `docker compose down -v` when no longer needed.

## HTTP/1.1 mode (Phase 2)

L4 remains the default. HTTP mode adds bounded incremental parsing, Content-Length/chunked bodies and trailers, serial pipelining, Host/path routing, client keep-alive, an HTTP-only backend connection pool, forwarded peer/ID headers, request metrics, and deadline/error responses.

```bash
LB_MODE=http docker compose up -d --build --wait --wait-timeout 240
curl -H 'X-Request-ID: demo-1' http://127.0.0.1:8080/headers
curl --data-binary 'hello' http://127.0.0.1:8080/echo
python3 tools/monitoring_smoke.py --http
# Restore opaque TCP forwarding:
LB_MODE=l4 docker compose up -d proxy
```

Open the [HTTP dashboard](http://localhost:3000/d/tcp-lb-http) in HTTP mode. The [Phase 2 design and configuration](docs/phase2-http.md) explains route flags, body/header limits, timeouts, request metrics, pooling security, and deliberate protocol limitations. HTTP bodies are fully buffered within limits; streaming, CONNECT, protocol upgrades, and request replay are not implemented.

## TLS termination (Phase 3)

TLS can wrap either L4 or HTTP mode. Configure a matching PEM chain/key with `--tls-cert` and `--tls-key`; both are loaded at startup. TLS 1.2/1.3, bounded handshake deadlines, nonblocking readiness retries, close notifications, and separate handshake metrics are supported.

```bash
bash tools/generate_cert.sh
TLS_UID=$(id -u) TLS_GID=$(id -g) \
  docker compose -f compose.yaml -f compose.tls.yaml up -d --build --wait --wait-timeout 240
curl --cacert out/certs/server.crt https://localhost:8080/headers
python3 tools/monitoring_smoke.py --http --tls-ca out/certs/server.crt
# Restore plaintext HTTP using the base Compose file:
LB_MODE=http docker compose up -d proxy
```

The script creates a private mode-0600 key and seven-day self-signed localhost certificate without overwriting existing files. [Phase 3 design and configuration](docs/phase3-tls.md) covers native usage, certificate trust, limits, and `tls_lb_handshake_duration_seconds` plus bounded outcome counters. Backends and admin monitoring keep their existing protocols. HTTP and TCP metrics retain their separate meanings.

## Per-IP HTTP rate limiting (Phase 4)

HTTP admission can enforce a configurable request rate and burst for each actual socket peer. It shares quotas across workers/connections, rejects excess requests with `429` and `Retry-After`, and uses bounded sharded storage with safe idle eviction. Forwarding headers cannot change the quota key. Limits are disabled by default and apply to HTTP after optional TLS termination.

```bash
LB_MODE=http LB_RATE_RPS=5 LB_RATE_BURST=10 docker compose up -d --build --wait --wait-timeout 240
# TLS: add the same rate variables to the Phase 3 overlay command.
```

The [Phase 4 design and commands](docs/phase4-rate-limiting.md) explain header-time admission, storage limits, capacity rejections, retry estimates, and NAT/sharding trade-offs. The HTTP dashboard includes rejection reasons and bucket/eviction metrics. L4 forwarding keeps its existing behavior; a positive HTTP rate with `--mode l4` is rejected at startup.

## Build and test natively

Requires a C++17 compiler, Make, Python 3.9+, and OpenSSL 1.1.1+ development files/CLI. Install `libssl-dev openssl` on Debian/Ubuntu or `openssl@3` on macOS. Make discovers usual Homebrew OpenSSL locations; override with `OPENSSL_PREFIX=/custom/prefix`. CMake accepts `-DOPENSSL_ROOT_DIR=/custom/prefix`. Tests otherwise use the C++ and Python standard libraries.

```bash
make
make test
python3 tools/experiment.py --requests 1000 --output benchmarks/local.json
```

Or use CMake 3.16+:

```bash
cmake -S . -B out/cmake -DCMAKE_BUILD_TYPE=Release
cmake --build out/cmake -j2
ctest --test-dir out/cmake --output-on-failure

# The same core and exception-injection fixture under ASan + UBSan
cmake -S . -B out/sanitize -DCMAKE_BUILD_TYPE=Debug -DTCP_LB_ENABLE_SANITIZERS=ON
cmake --build out/sanitize -j2
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ctest --test-dir out/sanitize --output-on-failure
```

On macOS, use `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`; LeakSanitizer is unavailable there. The Linux sanitizer checks enable leak detection.

For a manual demo, start `python3 tools/backend.py --port 9091 --id backend-1` in one terminal, repeat for ports 9092 and 9093, then run `./out/proxy`. `./out/proxy --help` lists all options.

```bash
./out/proxy --strategy least-conn --workers 32 --max-queue 128 \
  --backends 127.0.0.1:9091,127.0.0.1:9092,127.0.0.1:9093 \
  --health-interval-ms 1000 --connect-timeout-ms 250 --idle-timeout-ms 30000
```

## Architecture

```mermaid
flowchart LR
    C[Clients] --> L[Listener: bounded task queue]
    L --> W[Fixed worker pool]
    W --> S[Healthy backend selection]
    S --> P[Nonblocking TCP forwarding]
    P --> B1[Backend 1]
    P --> B2[Backend 2]
    P --> B3[Backend 3: local demo]
    H[TCP health probes] --> S
    M[Nonblocking admin HTTP listener] --> PR[Prometheus]
    PR --> G[Provisioned Grafana L4 dashboard]
```

In L4 mode, each worker owns one client/backend pair and two bounded 64 KiB buffers. Both sockets remain nonblocking; writable readiness handles partial sends and backpressure. EOF triggers a write half-close on the opposite socket **after buffered data drains**. The opposite direction remains open. Every L4 client gets a fresh backend connection, which avoids carrying authentication state or unconsumed bytes into a different client's session. HTTP mode instead selects a backend per request and can reuse fully framed, validated idle HTTP connections; its buffering and pooling rules are documented in [Phase 2](docs/phase2-http.md).

Both strategies reserve and release backend counts under the same lock. Round-robin rotates over healthy backends. Least-connections picks the fewest reserved/established sessions and rotates ties. Selection happens when a worker starts a session. If a backend connect fails, it is marked down and another healthy backend is tried before any application bytes are forwarded. Connections already carrying data are never replayed onto another backend.

Health checks use TCP connect probes, run independently of forwarding, and re-enable recovered backends. `/healthz` checks the monitoring listener; `/readyz` requires at least one healthy backend. Initially backends are unavailable until probed. A probe checks transport reachability, not application correctness. The next sweep starts after the configured interval; sequential probe deadlines also contribute to detection time.

## Observability

The metrics endpoint follows the [Prometheus text format and metric conventions](https://prometheus.io/docs/instrumenting/writing_exporters/). Monitoring runs separately from the worker pool. The admin loop multiplexes up to 64 nonblocking clients with bounded headers and read/write deadlines, so a slow scraper does not monopolize the listener. Statistics use relaxed atomic counters; backend health/occupancy are copied under the routing mutex and formatted after releasing it. See [Phase 1 design and verification](docs/phase1-observability.md) for the consistency model and exception policy.

| Metric | Meaning |
| --- | --- |
| `tcp_lb_connections_total` | Accepted TCP connections |
| `tcp_lb_active_connections` / `tcp_lb_queued_connections` | Workers in use / clients waiting |
| `tcp_lb_rejected_connections_total` | Rejected because the waiting queue is full |
| `tcp_lb_no_backend_total` | Client sessions with no reachable eligible backend |
| `tcp_lb_proxy_errors_total` / `tcp_lb_idle_timeouts_total` | Forwarding errors / inactivity closures |
| `tcp_lb_backend_up{backend=...}` | TCP probe or last failed application connect state |
| `tcp_lb_backend_active_connections{backend=...}` | Reserved and established sessions |
| `tcp_lb_backend_connect_failures_total{backend=...}` | Failed application connect attempts |
| `tcp_lb_backend_connect_seconds` | Histogram of TCP connect attempts, including failures |
| `tcp_lb_sessions_total{backend,status}` | Finished L4 sessions; status is a transport outcome, not an HTTP code |
| `tcp_lb_session_duration_seconds` | Worker session lifetime histogram, excluding queue time; not HTTP latency |
| `tcp_lb_backend_health_check_failures_total{backend=...}` | Every failed active TCP probe |
| `tcp_lb_rate_limited_total` | Compatibility zero; L4 has no admission limiter. HTTP rejections use `http_lb_rate_limited_total{reason}` |
| `tcp_lb_bytes_upstream_total` / `tcp_lb_bytes_downstream_total` | Forwarded payload bytes, updated during live sessions |

Useful queries:

```promql
rate(tcp_lb_connections_total[1m])
tcp_lb_backend_up
rate(tcp_lb_proxy_errors_total[1m]) + rate(tcp_lb_no_backend_total[1m])
histogram_quantile(0.95, sum by (le) (rate(tcp_lb_backend_connect_seconds_bucket[5m])))
```

In default L4 mode, payloads remain opaque and no HTTP request metrics are inferred. In HTTP mode, `http_lb_requests_total{backend,status}` and `http_lb_request_duration_seconds` report separate parsed-request observations. Connection rate and TCP connect latency are separate from the HTTP throughput and end-to-end p95 reported by the benchmark client. `monitoring/alerts.yml` includes backend, scrape, and queue alerts; notification delivery requires a separately configured Alertmanager.

## Verification and measured results

The 16-test L4 socket regression suite includes injected connect/background exceptions, live byte accounting, slow admin clients, concurrent scrape invariants, and routing distribution, concurrent keep-alive/session isolation, least-connections reservations, multi-megabyte binary forwarding, half-closes, passive failover, active recovery, total outage, bounded queues, idle deadlines, abrupt disconnects, invalid settings, and shutdown. Phase 2 adds 22 HTTP integration tests plus deterministic parser cases and 10,000 seeded malformed-input trials. Phase 3 adds 12 TLS integration tests and a C++ fixture forcing readiness retries, buffered reads, backpressure, and clean TLS closure in TLS 1.2/1.3.

Phase 4 adds deterministic limiter tests and 15 socket tests for request admission, bounded storage, concurrency, early 429/Retry-After, forwarded-header spoof resistance, and HTTPS. The second-source-IP socket case runs on Linux; macOS skips it when 127.0.0.2 is unavailable, with independent-IP and capacity unit coverage retained.

```bash
docker build --target test -t tcp-lb-test .
docker build --target sanitize-test --output=type=cacheonly .
python3 tools/experiment.py --requests 1000
```

Raw results are in [benchmarks/local.json](benchmarks/local.json) and [benchmarks/container-fault.json](benchmarks/container-fault.json). See [benchmark methodology](docs/benchmarking.md) for limitations and how to repeat the experiments. The earlier README's ~9,600 requests/sec claim has no raw artifact in this repository and has not been revalidated; the new tests use a different workload and backend.

## Deploy on AWS

[The AWS runbook](docs/aws-deployment.md) covers packaging, Terraform, OIDC configuration, EC2 verification, metrics access, fault testing, and cleanup. It creates one proxy EC2 instance and two backend EC2 instances, a dedicated VPC, an encrypted private release bucket, CloudWatch log groups, and scoped IAM roles. Backends accept port 8081 only from the proxy security group. Client port 8080 accepts only your configured IPv4 `/32`. SSH and monitoring ports have no inbound security group rules.

GitHub Actions builds/tests on Linux and macOS and validates Terraform. The separate, manually dispatched deployment workflow tests the source, packages a SHA-256-verified release, obtains short-lived AWS credentials via OIDC, and deploys backends then proxy via Systems Manager. Deployments restart containers and can interrupt existing sessions; this is not a rolling, zero-downtime rollout.

## Scope and tradeoffs

- A worker handles one session for its lifetime. Concurrent forwarding sessions are limited by `--workers`; `epoll` is used per session, not as a shared event reactor. Long-lived keep-alive clients beyond that limit can wait or time out. A shared reactor is a future scalability improvement.
- Queue capacity bounds accepted waiting sockets; the kernel listen backlog is separate. Idle deadlines apply once forwarding begins. Both workers and queue limits are configurable.
- Backends support IPv4 or DNS names resolved once at startup. Restart the proxy after backend addresses change. Existing connections cannot migrate when a backend crashes.
- The AWS demo has one proxy and one availability zone; its deployment configuration does not enable TLS termination. It demonstrates routing and backend recovery, with no claim of proxy high availability, autoscaling, or production readiness. Without certificate flags, L4 can pass through end-to-end TLS and HTTP mode accepts cleartext HTTP/1.1. Certificate flags instead enable client TLS termination in either mode.
- Demo HTTP backends use Python's standard library and are intended for reproducible experiments. Use a production backend and a separate load generator to measure capacity.

## Main files

| Path | Responsibility |
| --- | --- |
| `main.cpp`, `config.h` | CLI validation and signal handling |
| `listener.cpp/h` | Routing, health probes, guarded service lifetime, connection accounting |
| `admin.cpp/h` | Bounded nonblocking admin listener |
| `metrics.cpp/h` | Relaxed atomic counters, histograms, Prometheus exposition |
| `scope_exit.h` | Exception-safe reservation and session cleanup |
| `http_parser.cpp/h` | Incremental HTTP framing, strict limits, and validation |
| `http_proxy.cpp/h`, `http_io.cpp/h` | HTTP request lifecycle, routing, serialization, deadlines, epoll/poll I/O |
| `http_pool.cpp/h`, `http_log.cpp/h` | Exclusive HTTP socket reuse and bounded asynchronous request logs |
| `rate_limiter.cpp/h` | Shared per-peer token buckets, safe lazy eviction, and bounded shard capacities |
| `proxy.cpp/h` | Nonblocking bidirectional forwarding and half-closes |
| `tls.cpp/h`, `tls_proxy.cpp`, `readiness.h` | OpenSSL context/worker streams, encrypted L4 relay, shared session readiness |
| `network.cpp/h` | RAII sockets, startup DNS, bounded connects |
| `thread_pool.cpp/h` | Fixed workers and bounded queue |
| `tests/integration.py` | Automated socket and fault tests |
| `tests/tls_integration.py`, `tests/tls_fixture.cpp` | Verified TLS clients, deadlines, half-closes, forced readiness retries |
| `tools/` | Demo backends, benchmarks, fault experiments, release/deployment tools |
| `infra/terraform/`, `deploy/` | AWS infrastructure and deployment scripts |
| `.github/workflows/` | CI and manually triggered EC2 deployment |
