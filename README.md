# TCP Load Balancer

**One entry point. Several backend servers. Traffic sent to a healthy destination.**

A C++17 project that explores how reverse proxies route traffic, handle failures,
and stay observable. It supports raw TCP and HTTP/1.1, with optional HTTPS.

[![Build and test](https://github.com/MrMithun101/TCP-Load-Balancer/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/MrMithun101/TCP-Load-Balancer/actions/workflows/ci.yml)
![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)
![Linux epoll](https://img.shields.io/badge/Linux-epoll-334155?logo=linux&logoColor=white)
![TLS OpenSSL](https://img.shields.io/badge/TLS-OpenSSL-0F766E)

[Quick start](#try-it-locally) · [How it works](#how-it-works) · [Benchmarks](#measured-results) · [Design](DESIGN.md) · [Limitations](#limits-to-know)

## The big picture

Instead of connecting to a backend directly, clients connect to the proxy. The
proxy picks a healthy backend and forwards the traffic; replies return through it.

```mermaid
flowchart LR
    client["Client"] --> proxy["TCP Load Balancer"]
    proxy --> first["Backend 1"]
    proxy --> second["Backend 2"]
    proxy --> third["Backend 3"]
    classDef entry fill:#dbeafe,stroke:#2563eb,color:#172554
    class proxy entry
```

**Proxy** means a server that forwards traffic. **Backend** means a server doing
the application work. **Load balancing** means distributing traffic among them.

## Two modes, one project

| TCP mode — L4 | HTTP mode — L7 |
| --- | --- |
| Forwards a stream of bytes | Understands HTTP requests |
| Picks a backend per connection | Picks a backend per request |
| Keeps a worker for the stream | Can release a worker while idle |
| Round-robin or least-connections | Also routes by Host and path |
| **Default mode** | Enable with `LB_MODE=http` |

TLS termination can wrap either mode. HTTP request metrics and per-IP request
limits apply only in HTTP mode.

## Try it locally

**You need:** Docker with Compose v2. Python 3.9+ is needed for experiment scripts.
All demo ports are bound to localhost.

**1. Start the proxy, three backends, Prometheus, and Grafana.**

```bash
docker compose up -d --build --wait --wait-timeout 180
```

**2. Send a few requests.** The default TCP proxy forwards these HTTP bytes
without parsing them. Each curl invocation opens a new connection.

```bash
curl http://127.0.0.1:8080/
curl http://127.0.0.1:8080/
curl http://127.0.0.1:8080/
```

Replies identify the selected backend, such as `backend-1`.

**3. Open the dashboards.**

| Open | What to look for |
| --- | --- |
| [Grafana — TCP dashboard](http://localhost:3000/d/tcp-lb-l4) | Connections, traffic, and backend health |
| [Prometheus](http://localhost:9095/) | Scraped metrics and queries |
| [Readiness](http://localhost:9090/readyz) | Whether any healthy backend is available |

To watch a failure and recovery, run `python3 tools/compose_smoke.py`. It stops one
backend, checks survivor routing, restarts it, and checks recovery. Stop the demo
with `docker compose down`; monitoring volumes persist unless removed with `-v`.
Grafana's anonymous viewer and the admin port are intended for this local demo.

## How it works

### Choosing a backend

| Strategy | Simple rule | Example with three healthy backends |
| --- | --- | --- |
| Round-robin | Take turns | Backend 1 → 2 → 3 → 1 |
| Least-connections | Pick the least busy | With 2, 0, and 1 active reservations, pick Backend 2 |

The proxy checks backend health independently. Failed backends leave the rotation;
a successful probe can bring them back after a growing, capped cooldown.

### Following one HTTP request

```mermaid
sequenceDiagram
    participant C as Client
    participant P as Proxy
    participant B as Healthy backend
    C->>P: Send HTTP request
    Note over P: Check request and rate limit
    P->>B: Forward to selected backend
    B-->>P: Send response
    P-->>C: Return response
    Note over P: Park the connection while idle
```

A **worker** is a thread that handles data work. In HTTP mode it handles a TLS
handshake or one request/response exchange, then hands the connection back.
Idle clients do not need to hold a worker. Linux uses **epoll** to learn which
connections have data ready; macOS uses a poll fallback.

This is still a bounded worker design: partial requests, TLS handshakes, slow
backends, and blocked writes can occupy workers. TCP mode keeps one worker for
the stream's lifetime. [Thread ownership and lifecycle details →](DESIGN.md#threading-and-ownership)

### What else is included?

| Capability | What it does | Read more |
| --- | --- | --- |
| HTTP routing | Choose backends by Host and path; support keep-alive | [HTTP guide](docs/phase2-http.md) |
| HTTPS | Terminate client TLS with nonblocking OpenSSL | [TLS guide](docs/phase3-tls.md) |
| Rate limiting | Per-peer token buckets; return 429 and Retry-After | [Limiter design](docs/phase4-rate-limiting.md) |
| Failure recovery | Active probes, passive ejection, and one carefully bounded HTTP retry | [Failover policy](docs/phase5-failover.md) |
| Observability | Separate TCP, HTTP, and TLS measurements | [Metrics and logs](DESIGN.md#metrics-and-logs) |
| Kubernetes | Health probes, TLS Secrets, and per-Pod Prometheus scraping | [kind guide](k8s/README.md) |

## Choose a demo mode

<details>
<summary><strong>HTTP — inspect requests and add per-IP limits</strong></summary>

```bash
LB_MODE=http LB_RATE_RPS=5 LB_RATE_BURST=10 \
  docker compose up -d --wait --wait-timeout 180 proxy
curl -H 'X-Request-ID: demo-1' http://127.0.0.1:8080/headers
curl --data-binary 'hello' http://127.0.0.1:8080/echo
```

Open the [HTTP dashboard](http://localhost:3000/d/tcp-lb-http). Limits are disabled
by default (`LB_RATE_RPS=0`). Quotas use the actual socket peer's IP and are shared
across workers in one process, not across replicas. Forwarding headers cannot
change the quota identity.

</details>

<details>
<summary><strong>HTTPS — use a local certificate</strong></summary>

Requires the host OpenSSL CLI. Generate the certificate once; skip generation if
these files already exist, or use a fresh directory and adjust the configuration.

```bash
bash tools/generate_cert.sh out/certs
TLS_UID=$(id -u) TLS_GID=$(id -g) LB_MODE=http \
  docker compose -f compose.yaml -f compose.tls.yaml up -d --wait --wait-timeout 180 proxy
curl --cacert out/certs/server.crt https://localhost:8080/headers
```

The generator refuses overwrites and creates a seven-day localhost certificate
with a mode-0600 key. It changes no trust store. The TLS overlay defaults to HTTP;
`LB_MODE=l4` wraps opaque TCP instead. Upstream/admin traffic stays plaintext;
certificate rotation requires a restart. [Full TLS setup →](docs/phase3-tls.md)

</details>

<details>
<summary><strong>Return to default TCP mode</strong></summary>

Omit the TLS overlay to restore plaintext forwarding:

```bash
LB_MODE=l4 LB_RATE_RPS=0 docker compose up -d --wait --wait-timeout 180 proxy
```

</details>

## Measured results

The main improvement was **letting idle HTTP clients release workers**. In a
separate held-idle experiment with 32 workers:

| Connected clients | Before: received a reply | After: received a reply |
| ---: | ---: | ---: |
| 10,000 | 32 | **10,000** |

This checks finite progress, not 10,000 simultaneous upstream operations.
Throughput has trade-offs too:

| Requested connections | Before RPS | After RPS | NGINX RPS |
| ---: | ---: | ---: | ---: |
| 100 | 121,101 | 144,040 | 136,457 |
| 1,000 | 112,719 | 133,045 | 95,612 |
| 10,000 | 96,705 | 81,083 | 55,331 |

RPS means completed responses per second with status below 400. Before/after are
the recorded Phase 5/6 implementations. At 10,000 clients the new design served
more clients but had lower aggregate RPS. The old design's latency samples omit
clients left waiting. These are local workload results, not a universal win over
NGINX or a production capacity claim.

<details>
<summary><strong>Measurement setup, caveats, latency, and reproduction</strong></summary>

Apple M1 host: 8 logical CPUs, 8 GiB RAM. Candidate, wrk, and origins shared four
pinned virtual CPUs, a four-CPU quota, and 1536 MiB in a Linux arm64 Docker VM.
The workload used plaintext HTTP/1.1 GETs with 64-byte replies, TLS/rate limits off,
three 30-second trials per cell, five-second warmup, and rotated candidate order.
NGINX used four workers and the same 24 total cached idle upstream slots. RPS is
the mean of the three trials.

| Requested connections | After p50 / p99 latency |
| ---: | ---: |
| 100 | 0.613 / 2.965 ms |
| 1,000 | 6.638 / 26.863 ms |
| 10,000 | 106.115 / 288.164 ms |

These are medians of per-run percentiles, not pooled percentiles. The fixed proxy
and NGINX 100-client cells each recorded 31 wrk timeout events across three runs.
A separate 32-client control exposed handoff overhead; a larger-cache NGINX
control reached 85,710 RPS at 10,000 clients. The cache budget matters.

Reproduce the harness with an unused label; new runs are not the historical ELF
or measurements. Record source/image hashes. Stop competing load first:

```bash
python3 bench/build.py --ref e6dafa06914110517c60fbd1055a6bb34cf08243 --tag tcp-lb-bench:before
python3 bench/build.py --tag tcp-lb-bench:after
docker compose stop
python3 bench/compare.py --label my-comparison --connections 100 1000 10000 --repeats 3 --duration 30 --warmup 5
python3 bench/summary.py bench/results/my-comparison --json bench/results/my-summary.json
```

[Full results, CPU/RSS, errors, and raw evidence →](bench/RESULTS.md)
[Profiling, controls, and demo restoration →](bench/README.md)

</details>

## Build, test, or deploy

| I want to… | Start here |
| --- | --- |
| Understand the internals | [DESIGN.md](DESIGN.md) — ownership, lifecycle, defaults and trade-offs |
| Run locally on Kubernetes | [k8s/README.md](k8s/README.md) — isolated 13-check kind experiment |
| Explore EC2 deployment | [AWS runbook](docs/aws-deployment.md) — billable; live deployment unverified |
| Check what was validated | [Validation history](docs/validation.md) — local results and hosted CI limits |

<details>
<summary><strong>Native build and test commands</strong></summary>

Requires a C++17 compiler, Make or CMake 3.16+, OpenSSL 1.1.1+ development files,
and Python 3.9+ for tests. Install `libssl-dev openssl` on Debian/Ubuntu or
`openssl@3` with Homebrew. Set `OPENSSL_PREFIX` for a nonstandard Make location,
or `OPENSSL_ROOT_DIR` for CMake.

```bash
make
make test
```

For a manual run, start `python3 tools/backend.py --port 9091 --id backend-1`
in a terminal; repeat for 9092/backend-2 and 9093/backend-3 in other terminals.
Then run `./out/proxy --mode http` in another. `./out/proxy --help` lists options.
[Routing/defaults →](DESIGN.md#configuration-and-resource-bounds)

```bash
cmake -S . -B out/cmake -DCMAKE_BUILD_TYPE=Release
cmake --build out/cmake -j2
ctest --test-dir out/cmake --output-on-failure

cmake -S . -B out/sanitize -DCMAKE_BUILD_TYPE=Debug -DTCP_LB_ENABLE_SANITIZERS=ON
cmake --build out/sanitize -j2
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ctest --test-dir out/sanitize --output-on-failure
```

Use `detect_leaks=0` on macOS, where LeakSanitizer is unavailable. Docker offers
`docker build --target sanitize-test --output=type=cacheonly .` for Linux checks.
Strict warnings apply to every C++ target. The suite schedules 90 socket cases
plus parser/limiter/health coverage and a TLS readiness fixture; macOS skips one
source-IP case when its loopback alias is unavailable.

</details>

## Limits to know

- **Worker capacity:** HTTP can park idle clients; active I/O is still worker
  bounded. TCP keeps a worker per stream. Default HTTP admission is 160 clients;
  the 10,000-client benchmark explicitly raises the limit.
- **Protocol scope:** HTTP messages are fully buffered; pipelining is serial.
  There is no HTTP/2, HTTP/3, WebSocket/101 upgrade, CONNECT, or streaming support.
- **Failure safety:** established TCP streams cannot migrate. HTTP permits one
  alternative attempt under a narrow GET/HEAD transport-retry policy; complete
  5xx and malformed responses are not retried. No exactly-once guarantee.
- **Deployment scope:** startup-only IPv4 DNS, per-process quotas, no automatic
  certificate reload or full connection draining. Single-node kind and the
  single-proxy AWS design do not demonstrate production HA.
- **Trust boundaries:** admin/upstream traffic is plaintext, logs are best-effort,
  and metric snapshots are approximate. TLS has one startup-loaded chain, without
  SNI certificate selection, mTLS or upstream TLS. Quotas may group clients behind
  NAT. Demo monitoring is not a public management service.

[Detailed constraints and design decisions →](DESIGN.md)
